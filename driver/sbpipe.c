#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/poll.h>

#define DRIVER_NAME "sbpipe"
#define CLASS_NAME  "sbpipe_class"
#define SBPIPE_NUM_DEVS 2
#define SBPIPE_ATOMIC_MAX 64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default:4096, min: 64)");

struct sbpipe_dev {
	struct cdev cdev;
	struct device *device;
	u8 *buf;
	size_t cap;
	size_t head;
	size_t tail;
	size_t len;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
};

static dev_t sbpipe_dev_num;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NUM_DEVS];
static struct class *sbpipe_class;

static inline size_t sbpipe_free_space(const struct sbpipe_dev *dev) {
	return dev->cap - READ_ONCE(dev->len);
}

static void sbpipe_ring_push(struct sbpipe_dev *dev, const u8 *src, size_t n) {
	size_t first = min(n, dev->cap - dev->tail);

	memcpy(dev->buf + dev->tail, src, first);
	if(n > first)
		memcpy(dev->buf, src + first, n - first);

	dev->tail = (dev->tail + n) % dev->cap;
	WRITE_ONCE(dev->len, dev->len + n);
}

static void sbpipe_ring_consume(struct sbpipe_dev *dev, size_t n) {
	dev->head = (dev->head + n) % dev->cap;
	WRITE_ONCE(dev->len, dev->len - n);
}

/* FAULT INJECTION A: Disable mutex locking to trigger data races */
#undef mutex_lock
#undef mutex_unlock
#undef mutex_lock_interruptible
static inline void fi_nop_lock(struct mutex *m) { (void)m; }
static inline int fi_nop_lock_intr(struct mutex *m) { (void)m; return 0; }
#define mutex_lock(m)               fi_nop_lock(m)
#define mutex_unlock(m)             fi_nop_lock(m)
#define mutex_lock_interruptible(m) fi_nop_lock_intr(m)

static int sbpipe_open(struct inode *inode, struct file *filp) {
	struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	int ret;

	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	filp->private_data = dev;

	if (filp->f_mode & FMODE_WRITE) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		WRITE_ONCE(dev->writers, dev->writers + 1);
		mutex_unlock(&dev->lock);
	}
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp) {
	struct sbpipe_dev *dev = filp->private_data;
	bool no_writers = false;

	(void)inode;

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		if (dev->writers > 0)
			WRITE_ONCE(dev->writers, dev->writers - 1);
		no_writers = (dev->writers == 0);
		mutex_unlock(&dev->lock);

		if (no_writers)
			wake_up_interruptible(&dev->read_wq);
	}
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf, size_t count, loff_t *ppos) {
	struct sbpipe_dev *dev = filp->private_data;
	size_t to_read, first;

	(void)ppos;

	if (count == 0)
		return 0;
	if (!access_ok(ubuf, count))
		return -EFAULT;
	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->len == 0) {
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0;
		}
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->read_wq,
				READ_ONCE(dev->len) > 0 || READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	to_read = min(count, dev->len);
	first = min(to_read, dev->cap - dev->head);
	if (copy_to_user(ubuf, dev->buf + dev->head, first) ||
	    (to_read > first && copy_to_user(ubuf + first, dev->buf, to_read - first))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	sbpipe_ring_consume(dev, to_read);
	mutex_unlock(&dev->lock);

	wake_up_interruptible(&dev->write_wq);
	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf, size_t count, loff_t *ppos) {
	struct sbpipe_dev *dev = filp->private_data;
	u8 stage[SBPIPE_ATOMIC_MAX];
	size_t space, to_write, first;

	(void)ppos;

	if (count == 0)
		return 0;
	if (!access_ok(ubuf, count))
		return -EFAULT;

	if (count <= SBPIPE_ATOMIC_MAX) {
		if (copy_from_user(stage, ubuf, count))
			return -EFAULT;
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		while (sbpipe_free_space(dev) < count) {
			if (filp->f_flags & O_NONBLOCK) {
				mutex_unlock(&dev->lock);
				return -EAGAIN;
			}
			mutex_unlock(&dev->lock);

			if (wait_event_interruptible(dev->write_wq,
					sbpipe_free_space(dev) >= count))
				return -ERESTARTSYS;
			if (mutex_lock_interruptible(&dev->lock))
				return -ERESTARTSYS;
		}
		sbpipe_ring_push(dev, stage, count);
		mutex_unlock(&dev->lock);

		wake_up_interruptible(&dev->read_wq);
		return (ssize_t)count;
	}

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;
	while (sbpipe_free_space(dev) == 0) {
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->write_wq, sbpipe_free_space(dev) > 0))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	space = sbpipe_free_space(dev);
	to_write = min(count, space);
	first = min(to_write, dev->cap - dev->tail);
	if (copy_from_user(dev->buf + dev->tail, ubuf, first) ||
	    (to_write > first && copy_from_user(dev->buf, ubuf + first, to_write - first))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->tail = (dev->tail + to_write) % dev->cap;
	WRITE_ONCE(dev->len, dev->len + to_write);
	mutex_unlock(&dev->lock);

	wake_up_interruptible(&dev->read_wq);
	return (ssize_t)to_write;
}
	
static __poll_t sbpipe_poll(struct file *filp, poll_table *wait) {
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	mutex_lock(&dev->lock);
	if(dev->len > 0) 
		mask |= EPOLLIN | EPOLLRDNORM;
	if(dev->len == 0 && dev->writers == 0)
		mask |= EPOLLHUP;
	if(sbpipe_free_space(dev) > 0)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner = THIS_MODULE,
	.open = sbpipe_open,
	.release = sbpipe_release,
	.read = sbpipe_read,
	.write = sbpipe_write,
	.poll = sbpipe_poll,
};

static int __init sbpipe_init(void) {
	int ret, i;

	if(capacity < SBPIPE_ATOMIC_MAX) {
		pr_err("sbpipe: capacity (%u) must be >= %d\n", capacity, SBPIPE_ATOMIC_MAX);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_dev_num, 0, SBPIPE_NUM_DEVS, DRIVER_NAME);
	if(ret < 0) return ret;

	sbpipe_class = class_create(THIS_MODULE, CLASS_NAME);
	if(IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		goto err_unregister;
	}

	for(i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_dev *dev = &sbpipe_devs[i];
		dev_t devt = MKDEV(MAJOR(sbpipe_dev_num), i);
		
		dev->buf = kmalloc(capacity, GFP_KERNEL);
		if(!dev->buf) {
			ret = -ENOMEM;
			goto err_cleanup_devs;
		}
		dev->cap = capacity;
		dev->head = 0;
		dev->tail = 0;
		dev->len = 0;
		dev->writers = 0;
		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_wq);
		init_waitqueue_head(&dev->write_wq);

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, devt, 1);
		if(ret < 0) {
			mutex_destroy(&dev->lock);
			kfree(dev->buf);
			goto err_cleanup_devs;
		}

		dev->device = device_create(sbpipe_class, NULL, devt, NULL, "sbpipe%d", i);
		
		if(IS_ERR(dev->device)) {
			ret = PTR_ERR(dev->device);
			cdev_del(&dev->cdev);
			mutex_destroy(&dev->lock);
			kfree(dev->buf);
			goto err_cleanup_devs;
		}
	}
	pr_info("sbpipe: loaded %d devices (/dev/sbpipe0..%d), capacity=%u bytes\n", SBPIPE_NUM_DEVS, SBPIPE_NUM_DEVS - 1, capacity);
	return 0;

err_cleanup_devs:
	while (--i >= 0) {
		dev_t devt = MKDEV(MAJOR(sbpipe_dev_num), i);

		device_destroy(sbpipe_class, devt);
		cdev_del(&sbpipe_devs[i].cdev);
		mutex_destroy(&sbpipe_devs[i].lock);
		kfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
err_unregister:
	unregister_chrdev_region(sbpipe_dev_num, SBPIPE_NUM_DEVS);
	return ret;
}

	
static void __exit sbpipe_exit(void) {
	int i;
	for(i = 0; i < SBPIPE_NUM_DEVS; i++) {
		dev_t devt = MKDEV(MAJOR(sbpipe_dev_num), i);

		device_destroy(sbpipe_class, devt);
		cdev_del(&sbpipe_devs[i].cdev);
		mutex_destroy(&sbpipe_devs[i].lock);
		kfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_dev_num, SBPIPE_NUM_DEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("LE THANH HOANG");
MODULE_DESCRIPTION("Synchronized Blocking Pipe Character Device Driver");
