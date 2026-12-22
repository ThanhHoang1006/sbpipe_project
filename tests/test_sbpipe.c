#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"

static int g_pass = 0;
static int g_fail = 0;
static size_t g_expected_cap = 4096;

#define CHECK_SYS(cond, msg) do { \
	if (!(cond)) { \
		int _err = errno; \
		fprintf(stderr, "  [FAIL] %s (line %d, errno=%d: %s)\n", \
			msg, __LINE__, _err, strerror(_err)); \
		goto out; \
	} \
} while (0)

#define CHECK_COND(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "  [FAIL] %s (line %d)\n", msg, __LINE__); \
		goto out; \
	} \
} while (0)

static void run_case(const char *name, int (*fn)(void))
{
	errno = 0;
	printf("[TEST] %s ...\n", name);
	if (fn() == 0) {
		printf("[PASS] %s\n", name);
		g_pass++;
	} else {
		printf("[FAIL] %s\n", name);
		g_fail++;
	}
}

static int join_with_timeout(pthread_t tid, void **retval, int timeout_sec)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += timeout_sec;
	return pthread_timedjoin_np(tid, retval, &ts);
}

static int __attribute__((noinline)) read_exact(int fd, unsigned char *dst, size_t len)
{
	size_t got = 0;

	while (got < len) {
		ssize_t rn = read(fd, dst + got, len - got);
		if (rn <= 0)
			return -1;
		got += (size_t)rn;
	}
	return 0;
}

static void drain_fd(int fd)
{
	char tmp[256];
	int flags = fcntl(fd, F_GETFL);

	if (flags < 0)
		return;
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	fcntl(fd, F_SETFL, flags);
}

static ssize_t fill_nonblock(int wfd, unsigned char fill_byte)
{
	unsigned char buf[128];
	size_t total = 0;

	memset(buf, fill_byte, sizeof(buf));
	for (;;) {
		errno = 0;
		ssize_t n = write(wfd, buf, sizeof(buf));
		if (n > 0) {
			total += (size_t)n;
			continue;
		}
		if (n == -1 && errno == EAGAIN)
			return (ssize_t)total;
		return -1;
	}
}

/* Standalone capacity check mode (--check-cap <N>) */
static int check_device_capacity(const char *path, size_t expected_cap)
{
	int rfd = -1, wfd = -1;
	int rc = -1;
	unsigned char rbuf[128];

	rfd = open(path, O_RDONLY | O_NONBLOCK);
	wfd = open(path, O_WRONLY | O_NONBLOCK);
	CHECK_SYS(rfd >= 0 && wfd >= 0, "open device for capacity check");

	ssize_t filled = fill_nonblock(wfd, 'C');
	CHECK_SYS(filled >= 0, "fill device until EAGAIN");
	CHECK_COND((size_t)filled == expected_cap, "filled bytes match module capacity");

	size_t drained = 0;
	for (;;) {
		errno = 0;
		ssize_t n = read(rfd, rbuf, sizeof(rbuf));
		if (n > 0) {
			drained += (size_t)n;
			continue;
		}
		CHECK_SYS(n == -1 && errno == EAGAIN, "drain until EAGAIN");
		break;
	}
	CHECK_COND(drained == expected_cap, "drained bytes match module capacity");

	rc = 0;
out:
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	if (wfd >= 0)
		close(wfd);
	return rc;
}

/* 1. FIFO ordering, partial read, and multiple ring-buffer wrap-arounds */
static int test_fifo_and_wrap(void)
{
	int rfd = -1, wfd = -1;
	int rc = -1;
	unsigned char wbuf[500], rbuf[500];

	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	CHECK_SYS(rfd >= 0 && wfd >= 0, "open dev0");

	/* Partial read returns at most requested bytes, oldest first, and removes them */
	CHECK_SYS(write(wfd, "ABCDEFGHIJ", 10) == 10, "write 10B");
	CHECK_SYS(read(rfd, rbuf, 4) == 4, "read first 4B");
	CHECK_COND(memcmp(rbuf, "ABCD", 4) == 0, "oldest 4B match");
	CHECK_SYS(read(rfd, rbuf, 10) == 6, "read remaining 6B");
	CHECK_COND(memcmp(rbuf, "EFGHIJ", 6) == 0, "remaining 6B match");

	/* 20 rounds of unaligned chunks (> 2x capacity) force repeated ring wrap-arounds */
	size_t chunk_sz = g_expected_cap >= 500 ? 500 : ((g_expected_cap * 3) / 5);
	if (chunk_sz < 40)
		chunk_sz = 40;
	if (chunk_sz > sizeof(rbuf))
		chunk_sz = sizeof(rbuf);
	for (int round = 0; round < 20; round++) {
		for (size_t i = 0; i < chunk_sz; i++)
			wbuf[i] = (unsigned char)((round * 37 + i) & 0xFF);

		ssize_t wn = write(wfd, wbuf, chunk_sz);
		CHECK_SYS(wn == (ssize_t)chunk_sz, "write wrap chunk");
		CHECK_SYS(read_exact(rfd, rbuf, chunk_sz) == 0, "read chunk");
		CHECK_COND(memcmp(wbuf, rbuf, chunk_sz) == 0, "FIFO data match");
	}

	rc = 0;
out:
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	if (wfd >= 0)
		close(wfd);
	return rc;
}

/* 2. lseek() must fail with -ESPIPE */
static int test_lseek_espipe(void)
{
	int fd = -1;
	int rc = -1;

	fd = open(DEV0, O_RDONLY);
	CHECK_SYS(fd >= 0, "open dev0");

	errno = 0;
	off_t off = lseek(fd, 0, SEEK_SET);
	CHECK_SYS(off == (off_t)-1 && errno == ESPIPE, "lseek returns ESPIPE");

	rc = 0;
out:
	if (fd >= 0)
		close(fd);
	return rc;
}

/* 3. EOF when buffer is empty and all writers closed */
static int test_eof_no_writers(void)
{
	int rfd = -1, wfd = -1;
	int rc = -1;
	const char *msg = "EOF_CHECK";
	char buf[32];

	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	CHECK_SYS(rfd >= 0 && wfd >= 0, "open dev0");
	CHECK_SYS(write(wfd, msg, strlen(msg)) == (ssize_t)strlen(msg), "write msg");
	close(wfd);
	wfd = -1;

	ssize_t n = read(rfd, buf, sizeof(buf));
	CHECK_SYS(n == (ssize_t)strlen(msg), "read remaining bytes before EOF");
	CHECK_COND(memcmp(buf, msg, strlen(msg)) == 0, "remaining bytes content match");

	n = read(rfd, buf, sizeof(buf));
	CHECK_COND(n == 0, "read returns 0 (EOF) when empty & no writers");

	rc = 0;
out:
	if (wfd >= 0)
		close(wfd);
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	return rc;
}

/* 4. Blocking read wakes up on write and wakes up on last writer close (EOF) */
struct block_read_arg {
	int fd;
	char buf[32];
	ssize_t ret;
	int err;
	atomic_int done;
};

static void *block_reader_thread(void *arg)
{
	struct block_read_arg *a = arg;

	errno = 0;
	a->ret = read(a->fd, a->buf, sizeof(a->buf));
	a->err = errno;
	atomic_store(&a->done, 1);
	return NULL;
}

static int test_blocking_read(void)
{
	int rfd = -1, wfd = -1;
	int rc = -1;
	pthread_t tid;
	int spawned = 0;
	struct block_read_arg arg = { .done = 0 };

	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	CHECK_SYS(rfd >= 0 && wfd >= 0, "open dev0");
	arg.fd = rfd;

	/* Part A: wake up on write */
	CHECK_COND(pthread_create(&tid, NULL, block_reader_thread, &arg) == 0, "spawn reader");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&arg.done) == 0, "reader is blocked on empty pipe");

	CHECK_SYS(write(wfd, "WAKE", 4) == 4, "write WAKE");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "reader join timeout");
	spawned = 0;
	CHECK_COND(arg.ret == 4 && memcmp(arg.buf, "WAKE", 4) == 0, "reader unblocked with WAKE");

	/* Part B: wake up with EOF when last writer closes */
	atomic_store(&arg.done, 0);
	CHECK_COND(pthread_create(&tid, NULL, block_reader_thread, &arg) == 0, "spawn reader 2");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&arg.done) == 0, "reader 2 is blocked");

	close(wfd);
	wfd = -1;
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "reader 2 join timeout");
	spawned = 0;
	CHECK_COND(arg.ret == 0, "reader 2 unblocked with EOF (0)");

	rc = 0;
out:
	if (wfd >= 0)
		close(wfd);
	if (spawned)
		join_with_timeout(tid, NULL, 2);
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	return rc;
}

/* 5. Blocking write sleeps on full/insufficient space (atomic <=64B and non-atomic >64B) */
struct block_write_arg {
	int fd;
	unsigned char buf[512];
	size_t len;
	ssize_t ret;
	int err;
	atomic_int done;
};

static void *block_writer_thread(void *arg)
{
	struct block_write_arg *a = arg;

	errno = 0;
	a->ret = write(a->fd, a->buf, a->len);
	a->err = errno;
	atomic_store(&a->done, 1);
	return NULL;
}

static int test_blocking_write(void)
{
	int rfd = -1, wfd_nb = -1, wfd = -1;
	int rc = -1;
	pthread_t tid;
	int spawned = 0;
	struct block_write_arg arg = { .done = 0 };
	unsigned char tmp[512];

	rfd = open(DEV0, O_RDONLY);
	wfd_nb = open(DEV0, O_WRONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	CHECK_SYS(rfd >= 0 && wfd_nb >= 0 && wfd >= 0, "open dev0");

	/* Part A: atomic 64B write must sleep even when 32B is free, and wake at >=64B free */
	CHECK_SYS(fill_nonblock(wfd_nb, 'F') == (ssize_t)g_expected_cap, "fill pipe to capacity");
	CHECK_SYS(read(rfd, tmp, 32) == 32, "free 32B (insufficient for 64B atomic)");

	arg.fd = wfd;
	arg.len = 64;
	memset(arg.buf, 'A', 64);
	atomic_store(&arg.done, 0);
	CHECK_COND(pthread_create(&tid, NULL, block_writer_thread, &arg) == 0, "spawn atomic writer");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&arg.done) == 0, "atomic 64B writer still blocked with only 32B free");

	CHECK_SYS(read(rfd, tmp, 32) == 32, "free another 32B (total 64B free)");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "atomic writer join timeout");
	spawned = 0;
	CHECK_COND(arg.ret == 64, "atomic writer unblocked and wrote 64B");

	/*
	 * Part B: non-atomic >64B write sleeps ONLY when buffer is full; once space > 0,
	 * it stores as many bytes as fit and returns immediately with the stored byte count.
	 */
	size_t big_len = g_expected_cap >= 512 ? 512 : g_expected_cap;
	if (big_len > sizeof(tmp))
		big_len = sizeof(tmp);
	size_t first_free = big_len >= 512 ? 200 : (big_len / 2);
	size_t second_free = big_len >= 512 ? 120 : (big_len / 4);
	size_t rem_len = big_len - first_free - second_free;

	drain_fd(rfd);
	CHECK_SYS(fill_nonblock(wfd_nb, 'F') == (ssize_t)g_expected_cap, "refill pipe for >64B test");

	arg.fd = wfd;
	arg.len = big_len;
	for (size_t i = 0; i < big_len; i++)
		arg.buf[i] = (unsigned char)(i & 0xFF);
	atomic_store(&arg.done, 0);
	CHECK_COND(pthread_create(&tid, NULL, block_writer_thread, &arg) == 0, "spawn >64B writer");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&arg.done) == 0, ">64B writer blocked on full pipe");

	/* Free first_free bytes -> writer wakes up, stores first_free bytes, and returns immediately */
	CHECK_SYS(read(rfd, tmp, first_free) == (ssize_t)first_free, "read first_free bytes");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, ">64B writer join timeout after partial space");
	spawned = 0;
	CHECK_COND(arg.ret == (ssize_t)first_free, ">64B writer stored available space and returned immediately");

	/* When buffer already has partial space (second_free < remaining), blocking >64B write returns second_free immediately */
	CHECK_SYS(read(rfd, tmp, second_free) == (ssize_t)second_free, "free second_free bytes");
	ssize_t wn2 = write(wfd, arg.buf + first_free, big_len - first_free);
	CHECK_SYS(wn2 == (ssize_t)second_free, "blocking >64B write with partial space returns available space immediately");

	/* Free enough space for the rest and write remaining bytes */
	CHECK_SYS(read(rfd, tmp, rem_len) == (ssize_t)rem_len, "free space for remaining bytes");
	ssize_t wn3 = write(wfd, arg.buf + first_free + second_free, rem_len);
	CHECK_SYS(wn3 == (ssize_t)rem_len, "write remaining payload bytes");

	/* Drain remaining old 'F' filler bytes, then verify all big_len payload bytes match 100% */
	size_t skip = g_expected_cap - big_len;
	while (skip > 0) {
		size_t chunk = skip < sizeof(tmp) ? skip : sizeof(tmp);
		ssize_t rn = read(rfd, tmp, chunk);
		CHECK_SYS(rn > 0, "skip filler bytes");
		skip -= (size_t)rn;
	}
	CHECK_SYS(read_exact(rfd, tmp, big_len) == 0, "read back >64B payload");
	CHECK_COND(memcmp(tmp, arg.buf, big_len) == 0, ">64B payload integrity match");

	rc = 0;
out:
	if (spawned) {
		if (rfd >= 0)
			drain_fd(rfd);
		join_with_timeout(tid, NULL, 2);
	}
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	if (wfd >= 0)
		close(wfd);
	if (wfd_nb >= 0)
		close(wfd_nb);
	return rc;
}

/* 6. O_NONBLOCK returns -EAGAIN and supports partial write for >64B */
static int test_nonblock_eagain(void)
{
	int rfd = -1, wfd = -1;
	int rc = -1;
	char buf[256];

	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	CHECK_SYS(rfd >= 0 && wfd >= 0, "open dev0 O_NONBLOCK");
	memset(buf, 'N', sizeof(buf));

	errno = 0;
	CHECK_SYS(read(rfd, buf, 16) == -1 && errno == EAGAIN, "nonblock read empty -> EAGAIN");

	ssize_t filled = fill_nonblock(wfd, 'N');
	CHECK_SYS(filled == (ssize_t)g_expected_cap, "nonblock fill reaches exact capacity");

	errno = 0;
	CHECK_SYS(write(wfd, buf, 16) == -1 && errno == EAGAIN, "nonblock write full -> EAGAIN");

	/* Free only 32 bytes; atomic 64B write must return EAGAIN */
	CHECK_SYS(read(rfd, buf, 32) == 32, "read 32B");
	errno = 0;
	CHECK_SYS(write(wfd, buf, 64) == -1 && errno == EAGAIN,
		  "nonblock atomic 64B write with 32B free -> EAGAIN");

	/* Non-atomic >64B write with 32B free must store as many bytes as fit (32B) */
	errno = 0;
	CHECK_SYS(write(wfd, buf, 100) == 32,
		  "nonblock >64B partial write stores exact 32B free space");

	/* Buffer is full again -> next write must return EAGAIN */
	errno = 0;
	CHECK_SYS(write(wfd, buf, 100) == -1 && errno == EAGAIN,
		  "nonblock write after partial fill -> EAGAIN");

	rc = 0;
out:
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	if (wfd >= 0)
		close(wfd);
	return rc;
}

/* 7. Signal interrupts sleeping read(), atomic 64B write(), and >64B write() with EINTR (-ERESTARTSYS) */
static void sigusr1_handler(int sig)
{
	(void)sig;
}

static int test_signal_interrupt(void)
{
	struct sigaction sa, old_sa;
	int sig_installed = 0;
	int rfd = -1, wfd = -1, wfd_nb = -1;
	int rc = -1;
	pthread_t tid;
	int spawned = 0;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0;
	CHECK_SYS(sigaction(SIGUSR1, &sa, &old_sa) == 0, "install SIGUSR1 handler");
	sig_installed = 1;

	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	wfd_nb = open(DEV0, O_WRONLY | O_NONBLOCK);
	CHECK_SYS(rfd >= 0 && wfd >= 0 && wfd_nb >= 0, "open dev0");

	/* Part A: Interrupt blocked read */
	struct block_read_arg rarg = { .fd = rfd, .done = 0 };
	CHECK_COND(pthread_create(&tid, NULL, block_reader_thread, &rarg) == 0, "spawn reader");
	spawned = 1;
	usleep(100000);
	CHECK_COND(pthread_kill(tid, SIGUSR1) == 0, "send SIGUSR1 to reader");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "reader signal join timeout");
	spawned = 0;
	CHECK_COND(rarg.ret == -1 && rarg.err == EINTR, "blocked read interrupted with EINTR");

	/* Fill pipe completely */
	CHECK_SYS(fill_nonblock(wfd_nb, 'S') == (ssize_t)g_expected_cap, "fill pipe for signal test");

	/* Part B: Interrupt blocked atomic 64B write */
	struct block_write_arg warg = { .fd = wfd, .len = 64, .done = 0 };
	memset(warg.buf, 'X', sizeof(warg.buf));
	CHECK_COND(pthread_create(&tid, NULL, block_writer_thread, &warg) == 0, "spawn 64B writer");
	spawned = 1;
	usleep(100000);
	CHECK_COND(pthread_kill(tid, SIGUSR1) == 0, "send SIGUSR1 to 64B writer");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "64B writer signal join timeout");
	spawned = 0;
	CHECK_COND(warg.ret == -1 && warg.err == EINTR, "blocked 64B write interrupted with EINTR");

	/* Part C: Interrupt blocked non-atomic (>64B) write */
	warg.len = g_expected_cap >= 512 ? 512 : 128;
	if (warg.len > g_expected_cap)
		warg.len = g_expected_cap;
	atomic_store(&warg.done, 0);
	CHECK_COND(pthread_create(&tid, NULL, block_writer_thread, &warg) == 0, "spawn >64B writer");
	spawned = 1;
	usleep(100000);
	CHECK_COND(pthread_kill(tid, SIGUSR1) == 0, "send SIGUSR1 to >64B writer");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, ">64B writer signal join timeout");
	spawned = 0;
	CHECK_COND(warg.ret == -1 && warg.err == EINTR, "blocked >64B write interrupted with EINTR");

	rc = 0;
out:
	if (spawned) {
		pthread_kill(tid, SIGUSR1);
		join_with_timeout(tid, NULL, 2);
	}
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	if (wfd_nb >= 0)
		close(wfd_nb);
	if (wfd >= 0)
		close(wfd);
	if (sig_installed)
		sigaction(SIGUSR1, &old_sa, NULL);
	return rc;
}

/* 8. Invalid user pointer returns -EFAULT without modifying buffer */
static int test_efault_no_data_loss(void)
{
	int rfd = -1, wfd = -1, rfd_nb = -1;
	int rc = -1;
	const char *safe = "KEEPME12";
	char buf[512];
	void *volatile bad_ptr = (void *)(uintptr_t)0x10;
	long page_sz = sysconf(_SC_PAGESIZE);
	unsigned char *map = MAP_FAILED;

	rfd = open(DEV0, O_RDONLY);
	rfd_nb = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY);
	CHECK_SYS(rfd >= 0 && rfd_nb >= 0 && wfd >= 0, "open dev0");
	CHECK_SYS(write(wfd, safe, 8) == 8, "write KEEPME12");

	/* Invalid write pointer: both <=64B (atomic) and >64B paths */
	errno = 0;
	CHECK_SYS(write(wfd, bad_ptr, 16) == -1 && errno == EFAULT, "bad write ptr (16B) -> EFAULT");

	errno = 0;
	CHECK_SYS(write(wfd, bad_ptr, 128) == -1 && errno == EFAULT, "bad write ptr (128B) -> EFAULT");

	/* Invalid read pointer */
	errno = 0;
	CHECK_SYS(read(rfd, bad_ptr, 8) == -1 && errno == EFAULT, "bad read ptr -> EFAULT");

	/* Two-page guard boundary test: valid bytes followed by unmapped page (>256B when cap>=512) */
	if (page_sz > 0) {
		size_t valid_part = g_expected_cap >= 512 ? 300 : 40;
		size_t fault_part = g_expected_cap >= 512 ? 100 : 32;
		size_t cross_len = valid_part + fault_part;

		map = mmap(NULL, (size_t)page_sz * 2, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK_SYS(map != MAP_FAILED, "mmap 2 pages");
		CHECK_SYS(mprotect(map + page_sz, (size_t)page_sz, PROT_NONE) == 0,
			  "mprotect guard page");
		memset(map + page_sz - valid_part, 'Z', valid_part);

		/* Write crossing into unmapped guard page must return EFAULT and add 0 bytes */
		errno = 0;
		CHECK_SYS(write(wfd, map + page_sz - valid_part, cross_len) == -1 && errno == EFAULT,
			  "partially valid >256B write crossing guard page -> EFAULT");

		/* Read crossing into unmapped guard page (4B valid + 4B unmapped) must return EFAULT */
		errno = 0;
		CHECK_SYS(read(rfd, map + page_sz - 4, 8) == -1 && errno == EFAULT,
			  "partially valid read crossing guard page -> EFAULT");
	}

	/* Buffered data must still be completely intact */
	ssize_t n = read(rfd, buf, 8);
	CHECK_SYS(n == 8, "read KEEPME12 after EFAULT");
	CHECK_COND(memcmp(buf, safe, 8) == 0, "no data lost after read EFAULT");

	/* Buffer must now be empty (all failed writes added 0 bytes) */
	errno = 0;
	CHECK_SYS(read(rfd_nb, buf, 1) == -1 && errno == EAGAIN,
		  "buffer empty after reading KEEPME12 (bad writes left buffer unchanged)");

	rc = 0;
out:
	if (map != MAP_FAILED && page_sz > 0)
		munmap(map, (size_t)page_sz * 2);
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	if (rfd_nb >= 0)
		close(rfd_nb);
	if (wfd >= 0)
		close(wfd);
	return rc;
}

/* 9. poll() readiness (non-blocking) AND blocking wakeup via poll_wait (POLLIN/POLLOUT/POLLHUP) */
struct poll_wait_arg {
	int fd;
	short events;
	int timeout_ms;
	int ret;
	short revents;
	int err;
	atomic_int done;
};

static void *poll_wait_thread(void *arg)
{
	struct poll_wait_arg *a = arg;
	struct pollfd pfd = { .fd = a->fd, .events = a->events, .revents = 0 };

	errno = 0;
	a->ret = poll(&pfd, 1, a->timeout_ms);
	a->revents = pfd.revents;
	a->err = errno;
	atomic_store(&a->done, 1);
	return NULL;
}

static int test_poll_behavior(void)
{
	int rfd = -1, wfd = -1;
	int rc = -1;
	struct pollfd pfd;
	pthread_t tid;
	int spawned = 0;
	char buf[256];

	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	CHECK_SYS(rfd >= 0 && wfd >= 0, "open dev0");
	memset(buf, 'P', sizeof(buf));

	/* Non-blocking poll checks: empty with writer open -> not readable, writable */
	pfd.fd = rfd;
	pfd.events = POLLIN;
	CHECK_SYS(poll(&pfd, 1, 0) == 0, "empty pipe not readable");

	pfd.fd = wfd;
	pfd.events = POLLOUT;
	CHECK_SYS(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLOUT), "empty pipe writable");

	/* Write 16 bytes -> readable */
	CHECK_SYS(write(wfd, buf, 16) == 16, "write 16B");
	pfd.fd = rfd;
	pfd.events = POLLIN;
	CHECK_SYS(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN), "non-empty pipe readable");

	/* Fill completely -> not writable */
	CHECK_SYS(fill_nonblock(wfd, 'P') >= 0, "fill pipe for poll");
	pfd.fd = wfd;
	pfd.events = POLLOUT;
	CHECK_SYS(poll(&pfd, 1, 0) == 0, "full pipe not writable");

	/* Edge case: 32B free (<64B) reports POLLOUT, atomic 64B returns EAGAIN, <=32B write succeeds */
	CHECK_SYS(read(rfd, buf, 32) == 32, "free 32B (<64B)");
	pfd.fd = wfd;
	pfd.events = POLLOUT;
	CHECK_SYS(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLOUT), "32B free reports POLLOUT");
	errno = 0;
	CHECK_SYS(write(wfd, buf, 64) == -1 && errno == EAGAIN, "atomic 64B write with 32B free -> EAGAIN");
	CHECK_SYS(write(wfd, buf, 32) == 32, "32B write succeeds when 32B free");
	CHECK_SYS(poll(&pfd, 1, 0) == 0, "pipe full again -> not writable");

	/* Blocking poll Part A: sleep waiting for POLLOUT, wake up when reader frees space */
	struct poll_wait_arg parg = {
		.fd = wfd, .events = POLLOUT, .timeout_ms = 3000, .done = 0
	};
	CHECK_COND(pthread_create(&tid, NULL, poll_wait_thread, &parg) == 0, "spawn POLLOUT poller");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&parg.done) == 0, "poll(POLLOUT) is sleeping on full pipe");
	CHECK_SYS(read(rfd, buf, 64) == 64, "read 64B to wake poll(POLLOUT)");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "POLLOUT poller join timeout");
	spawned = 0;
	CHECK_COND(parg.ret == 1 && (parg.revents & POLLOUT), "poll(POLLOUT) woke up with POLLOUT");

	/* Drain completely */
	drain_fd(rfd);

	/* Blocking poll Part B: sleep waiting for POLLIN, wake up when writer writes */
	parg.fd = rfd;
	parg.events = POLLIN;
	parg.timeout_ms = 3000;
	atomic_store(&parg.done, 0);
	CHECK_COND(pthread_create(&tid, NULL, poll_wait_thread, &parg) == 0, "spawn POLLIN poller");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&parg.done) == 0, "poll(POLLIN) is sleeping on empty pipe");
	CHECK_SYS(write(wfd, "POLLWAKE", 8) == 8, "write 8B to wake poll(POLLIN)");
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "POLLIN poller join timeout");
	spawned = 0;
	CHECK_COND(parg.ret == 1 && (parg.revents & POLLIN), "poll(POLLIN) woke up with POLLIN");

	/* Drain and verify blocking poll Part C: wake up with POLLHUP when last writer closes */
	drain_fd(rfd);
	parg.fd = rfd;
	parg.events = POLLIN;
	parg.timeout_ms = 3000;
	atomic_store(&parg.done, 0);
	CHECK_COND(pthread_create(&tid, NULL, poll_wait_thread, &parg) == 0, "spawn POLLHUP poller");
	spawned = 1;
	usleep(100000);
	CHECK_COND(atomic_load(&parg.done) == 0, "poll(POLLIN) sleeping before last writer closes");
	close(wfd);
	wfd = -1;
	CHECK_COND(join_with_timeout(tid, NULL, 3) == 0, "POLLHUP poller join timeout");
	spawned = 0;
	CHECK_COND(parg.ret == 1 && (parg.revents & POLLHUP), "poll woke up with POLLHUP on EOF");

	/* Immediate non-blocking poll also reports POLLHUP */
	pfd.fd = rfd;
	pfd.events = POLLIN;
	CHECK_SYS(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP), "no writers -> POLLHUP");

	rc = 0;
out:
	if (spawned) {
		if (wfd >= 0) {
			close(wfd);
			wfd = -1;
		}
		if (rfd >= 0)
			drain_fd(rfd);
		join_with_timeout(tid, NULL, 2);
	}
	if (wfd >= 0)
		close(wfd);
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	return rc;
}

/* 10. /dev/sbpipe0 and /dev/sbpipe1 are completely isolated */
static int test_two_devices_isolated(void)
{
	int r0 = -1, w0 = -1, r1 = -1, w1 = -1;
	int rc = -1;
	char fill[256], out[32];

	r0 = open(DEV0, O_RDONLY | O_NONBLOCK);
	w0 = open(DEV0, O_WRONLY | O_NONBLOCK);
	r1 = open(DEV1, O_RDONLY | O_NONBLOCK);
	w1 = open(DEV1, O_WRONLY | O_NONBLOCK);
	CHECK_SYS(r0 >= 0 && w0 >= 0 && r1 >= 0 && w1 >= 0, "open dev0 & dev1");

	/* Fill dev0 completely */
	CHECK_SYS(fill_nonblock(w0, '0') == (ssize_t)g_expected_cap, "dev0 filled to capacity");

	/* dev1 must still accept writes and keep data separate */
	CHECK_SYS(write(w1, "DEV1_DATA", 9) == 9, "write to dev1 while dev0 is full");
	CHECK_SYS(read(r1, out, sizeof(out)) == 9, "read from dev1");
	CHECK_COND(memcmp(out, "DEV1_DATA", 9) == 0, "read exact data from dev1");

	/* Verify dev0 contains only '0' bytes */
	ssize_t n;
	size_t total0 = 0;
	while ((n = read(r0, fill, sizeof(fill))) > 0) {
		for (ssize_t i = 0; i < n; i++)
			CHECK_COND(fill[i] == '0', "dev0 not polluted by dev1");
		total0 += (size_t)n;
	}
	CHECK_COND(total0 == g_expected_cap, "dev0 byte count intact");

	rc = 0;
out:
	if (r1 >= 0) {
		drain_fd(r1);
		close(r1);
	}
	if (w1 >= 0)
		close(w1);
	if (r0 >= 0) {
		drain_fd(r0);
		close(r0);
	}
	if (w0 >= 0)
		close(w0);
	return rc;
}

/* 11. Atomic writes <= 64 bytes never interleave across concurrent writers */
#define ATOMIC_WRITERS 4
#define ATOMIC_MSGS 1000

struct atomic_writer_arg {
	int id;
	pthread_barrier_t *open_barrier;
	atomic_int *stop;
	atomic_int *active_writers;
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_writer_arg *wa = arg;
	int fd = open(DEV0, O_WRONLY);
	char msg[64];
	void *ret = NULL;

	/* Sync with main thread before main drops hold_wfd, preventing premature EOF */
	pthread_barrier_wait(wa->open_barrier);

	if (fd < 0) {
		ret = (void *)-1;
		goto done;
	}
	memset(msg, 'A' + wa->id, sizeof(msg));
	for (int i = 0; i < ATOMIC_MSGS; i++) {
		if (atomic_load_explicit(wa->stop, memory_order_relaxed))
			break;
		if (write(fd, msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
			ret = (void *)-1;
			break;
		}
	}
	close(fd);
done:
	atomic_fetch_sub(wa->active_writers, 1);
	return ret;
}

static int test_atomic_64b_no_interleave(void)
{
	int rfd = -1, hold_wfd = -1;
	int rc = -1;
	pthread_t tids[ATOMIC_WRITERS];
	struct atomic_writer_arg wargs[ATOMIC_WRITERS];
	pthread_barrier_t open_barrier;
	atomic_int stop = 0;
	atomic_int active_writers = 0;
	int barrier_init = 0;
	int spawned = 0;
	int counts[ATOMIC_WRITERS] = { 0 };

	rfd = open(DEV0, O_RDONLY);
	hold_wfd = open(DEV0, O_WRONLY);
	CHECK_SYS(rfd >= 0 && hold_wfd >= 0, "open dev0 reader & hold_wfd");

	CHECK_COND(pthread_barrier_init(&open_barrier, NULL, ATOMIC_WRITERS + 1) == 0,
		   "init open_barrier");
	barrier_init = 1;

	for (int i = 0; i < ATOMIC_WRITERS; i++) {
		wargs[i].id = i;
		wargs[i].open_barrier = &open_barrier;
		wargs[i].stop = &stop;
		wargs[i].active_writers = &active_writers;
		atomic_fetch_add(&active_writers, 1);
		if (pthread_create(&tids[i], NULL, atomic_writer_fn, &wargs[i]) != 0) {
			atomic_fetch_sub(&active_writers, 1);
			CHECK_COND(0, "spawn atomic writer");
		}
		spawned++;
	}

	/* Wait until all writers have opened DEV0, then release temporary hold_wfd */
	pthread_barrier_wait(&open_barrier);
	close(hold_wfd);
	hold_wfd = -1;

	char buf[64];
	int total = 0;
	while (1) {
		ssize_t n = read(rfd, buf, sizeof(buf));
		if (n == 0)
			break;
		CHECK_SYS(n == 64, "read full 64B atomic message");

		char c = buf[0];
		int id = c - 'A';
		CHECK_COND(id >= 0 && id < ATOMIC_WRITERS, "valid writer tag");
		for (int i = 1; i < 64; i++)
			CHECK_COND(buf[i] == c, "no byte interleaving inside 64B frame");

		counts[id]++;
		total++;
	}

	for (int i = 0; i < ATOMIC_WRITERS; i++) {
		void *res = NULL;
		CHECK_COND(join_with_timeout(tids[i], &res, 3) == 0, "atomic writer join timeout");
		CHECK_COND(res == NULL, "atomic writer exited cleanly");
		CHECK_COND(counts[i] == ATOMIC_MSGS, "exact message count per writer");
	}
	spawned = 0;
	CHECK_COND(total == ATOMIC_WRITERS * ATOMIC_MSGS, "exact total atomic messages");

	rc = 0;
out:
	atomic_store(&stop, 1);
	if (hold_wfd >= 0) {
		if (barrier_init && spawned == ATOMIC_WRITERS)
			pthread_barrier_wait(&open_barrier);
		close(hold_wfd);
	}
	if (spawned > 0) {
		/* Keep draining pipe (up to 3s) until blocked writers wake, see stop=1, and exit */
		int loops = 0;
		while (atomic_load(&active_writers) > 0 && loops++ < 3000) {
			if (rfd >= 0)
				drain_fd(rfd);
			usleep(1000);
		}
		for (int i = 0; i < spawned; i++)
			join_with_timeout(tids[i], NULL, 1);
	}
	if (barrier_init)
		pthread_barrier_destroy(&open_barrier);
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
	return rc;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc == 3 && strcmp(argv[1], "--check-cap") == 0) {
		long cap = strtol(argv[2], NULL, 10);
		if (cap < 64) {
			fprintf(stderr, "Invalid expected capacity: %s\n", argv[2]);
			return 1;
		}
		printf("[TEST] Capacity check (%ld bytes on %s & %s) ...\n", cap, DEV0, DEV1);
		if (check_device_capacity(DEV0, (size_t)cap) == 0 &&
		    check_device_capacity(DEV1, (size_t)cap) == 0) {
			printf("[PASS] Capacity check (%ld bytes)\n", cap);
			return 0;
		}
		printf("[FAIL] Capacity check (%ld bytes)\n", cap);
		return 1;
	}

	if (argc >= 2) {
		long cap = strtol(argv[1], NULL, 10);
		if (cap >= 64)
			g_expected_cap = (size_t)cap;
	}

	printf("=== sbpipe Functional & Edge-Case Test Suite (capacity=%zu) ===\n", g_expected_cap);

	run_case("1. FIFO ordering, partial read & ring wrap-around", test_fifo_and_wrap);
	run_case("2. lseek() returns -ESPIPE", test_lseek_espipe);
	run_case("3. EOF when empty & no writers", test_eof_no_writers);
	run_case("4. Blocking read wakeup & EOF wakeup", test_blocking_read);
	run_case("5. Blocking write (atomic <=64B & non-atomic >64B)", test_blocking_write);
	run_case("6. O_NONBLOCK (-EAGAIN & >64B partial write)", test_nonblock_eagain);
	run_case("7. Signal interruption (-ERESTARTSYS -> EINTR)", test_signal_interrupt);
	run_case("8. Invalid user pointer (-EFAULT) leaves buffer unchanged", test_efault_no_data_loss);
	run_case("9. poll() readiness & blocking wakeup (POLLIN/POLLOUT/POLLHUP)", test_poll_behavior);
	run_case("10. Two independent devices (/dev/sbpipe0 & 1)", test_two_devices_isolated);
	run_case("11. Atomic <=64B concurrent writes (no interleaving)", test_atomic_64b_no_interleave);

	printf("=== Summary: %d PASSED, %d FAILED ===\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
