#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
	if(!(cond)) { \
		fprintf(stderr, " [FAIL] %s (line %d, errno=%d: %s)\n", \
				msg, __LINE__, errno, strerror(errno));\
		return -1; \
	} \
} while(0)

static void run_case(const char *name, int(*fn)(void)) {
	printf("[TEST] %s ...\n", name);
	if(fn() == 0) {
		printf("[PASS] %s\n", name);
		g_pass++;
	} else {
		printf("[FAIL] %s\n", name);
		g_fail++;
	}
}

static void drain_fd(int fd) {
	char tmp[256];
	int flags = fcntl(fd, F_GETFL);

	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	while(read(fd, tmp, sizeof(tmp)) > 0)
		;
	fcntl(fd, F_SETFL, flags);
}

/*1. FIFO ordering + multiple ring-buffer wrap-arounds */
static int test_fifo_and_wrap(void) {
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	unsigned char wbuf[500], rbuf[500];

	CHECK(rfd >= 0 && wfd >= 0, "open dev0");

	for(int round = 0; round < 20; round++) {
		for(size_t i = 0; i < sizeof(wbuf); i++)
			wbuf[i] = (unsigned char) ((round * 37 + i) & 0xFF);

		ssize_t wn = write(wfd, wbuf, sizeof(wbuf));
		CHECK(wn == (ssize_t)sizeof(wbuf), "write 500B");

		size_t got = 0;
		while(got < sizeof(rbuf)) {
			ssize_t rn = read(rfd, rbuf + got, sizeof(rbuf) - got);
			CHECK(rn > 0, "read chunk");
			got += (size_t)rn;
		}
		CHECK(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0, "FIFO data match");
	}

	close(wfd);
	close(rfd);
	return 0;
}

/*2. lseek() must fail with -ESPIPE */
static int test_lseek_espipe(void) {
	int fd = open(DEV0, O_RDONLY);
	CHECK(fd >= 0, "open dev0");

	errno = 0;
	off_t off = lseek(fd, 0, SEEK_SET);
	CHECK(off == (off_t)-1 && errno == ESPIPE, "lseek returns ESPIPE");

	close(fd);
	return 0;
}

/*3. EOF when buffer is empty and all writers closed*/
static int test_eof_no_writers(void) {
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	const char *msg = "EOF_CHECK";
	char buf[32];

	CHECK(rfd >= 0 && wfd >= 0, "open dev0");
	CHECK(write(wfd, msg, strlen(msg)) == (ssize_t)strlen(msg), "write msg");
	close(wfd);

	ssize_t n = read(rfd, buf, sizeof(buf));
	CHECK(n == (ssize_t)strlen(msg) && memcmp(buf, msg, strlen(msg)) == 0, "read remaining bytes before EOF");

	n = read(rfd, buf, sizeof(buf));
	CHECK( n == 0, "read returns 0 (EOF) when empty & no writes");

	close(rfd);
	return 0;
}

/*4. Blocking read wakes up on write and wakes up on last writer close (EOF) */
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
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	pthread_t tid;
	struct block_read_arg arg = { .fd = rfd, .done = 0 };

	CHECK(rfd >= 0 && wfd >= 0, "open dev0");

	/* Part A: wake up on write */
	CHECK(pthread_create(&tid, NULL, block_reader_thread, &arg) == 0, "spawn reader");
	usleep(100000);
	CHECK(atomic_load(&arg.done) == 0, "reader is blocked on empty pipe");

	CHECK(write(wfd, "WAKE", 4) == 4, "write WAKE");
	pthread_join(tid, NULL);
	CHECK(arg.ret == 4 && memcmp(arg.buf, "WAKE", 4) == 0, "reader unblocked with WAKE");

	/* Part B: wake up with EOF when last writer closes */
	atomic_store(&arg.done, 0);
	CHECK(pthread_create(&tid, NULL, block_reader_thread, &arg) == 0, "spawn reader 2");
	usleep(100000);
	CHECK(atomic_load(&arg.done) == 0, "reader 2 is blocked");

	close(wfd);
	pthread_join(tid, NULL);
	CHECK(arg.ret == 0, "reader 2 unblocked with EOF (0)");

	close(rfd);
	return 0;
}

/*5. Blocking write sleeps when full and wakes up after reader consumes */
struct block_write_arg {
	int fd;
	char buf[64];
	ssize_t ret;
	int err;
	atomic_int done;
};

static void *block_writer_thread(void *arg) {
	struct block_write_arg *a = arg;

	errno = 0;
	a->ret = write(a->fd, a->buf, sizeof(a->buf));
	a->err = errno;
	atomic_store(&a->done, 1);
	return NULL;
}

static int test_blocking_write(void) {
	int rfd = open(DEV0, O_RDONLY);
	int wfd_nb = open(DEV0, O_WRONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY);
	char fill[256];
	pthread_t tid;
	struct block_write_arg arg = { .fd = wfd, .done = 0 };

	CHECK(rfd >= 0 && wfd_nb >= 0 && wfd >= 0, "open dev0");
	memset(fill, 'F', sizeof(fill));
	memset(arg.buf, 'W', sizeof(arg.buf));

	/*Fill buffer completely */
	while(write(wfd_nb, fill, sizeof(fill)) > 0)
		;
	CHECK(errno == EAGAIN, "pipe filled until EAGAIN");

	/*Blocking writer must sleep */
	CHECK(pthread_create(&tid, NULL, block_writer_thread, &arg) == 0, "spawn writer");
	usleep(100000);
	CHECK(atomic_load(&arg.done) == 0, "writer is blocked on full pipe");

	/*Free 128 bytes -> writer must unblock */
	char tmp[128];
	CHECK(read(rfd, tmp, sizeof(tmp)) == (ssize_t)sizeof(tmp), "read 128B to free space");
	pthread_join(tid, NULL);
	CHECK(arg.ret == 64, "writer unblocked and wrote 64B");

	drain_fd(rfd);
	close(wfd);
	close(wfd_nb);
	close(rfd);
	return 0;
}

/*6. O_NONBLOCK returns -EAGAIN on empty read, full write, and atomic 64B shortfall */
static int test_nonblock_eagain(void) {
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	char buf[256];

	CHECK(rfd >= 0 && wfd >= 0, "open dev0 O_NONBLOCK");
	memset(buf, 'N', sizeof(buf));

	errno = 0;
	CHECK(read(rfd, buf, 16) == -1 && errno == EAGAIN, "nonblock read empty -> EAGAIN");

	while(write(wfd, buf, sizeof(buf)) >0)
		;
	CHECK(errno == EAGAIN, "nonblock write full -> EAGAIN");

	/* Free only 32 bytes; atomic 64B write must return EAGAIN */
	CHECK(read(rfd, buf, 32) == 32, "read 32B");
	errno = 0;
	CHECK(write(wfd, buf, 64) == -1 && errno == EAGAIN, "nonblock atomic 64B write with 32B free -> EAGAIN");

	drain_fd(rfd);
	close(wfd);
	close(rfd);
	return 0;
}

/*7. Signal interrupts sleeping read() and write() with EINTR (-ERESTARTSYS) */
static void sigusr1_handler(int sig) {
	(void)sig;
}

static int test_signal_interrupt(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0, "install SIGUSR1 handler");

	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	int wfd_nb = open(DEV0, O_WRONLY | O_NONBLOCK);
	pthread_t tid;

	CHECK(rfd >= 0 && wfd >= 0 && wfd_nb >= 0, "open dev0");

	/*Interrupt blocked read */
	struct block_read_arg rarg = { .fd = rfd, .done = 0 };
	CHECK(pthread_create(&tid, NULL, block_reader_thread, &rarg) == 0, "spwan reader");
	usleep(100000);
	CHECK(pthread_kill(tid, SIGUSR1) == 0, "send SIGUSR1 to readr");
	pthread_join(tid, NULL);
	CHECK(rarg.ret == -1 && rarg.err == EINTR, "blocked read interrupted with EINTR");

	/*Fill pipe and interrupt blocked write*/
	char fill[256];
	memset(fill, 'S', sizeof(fill));
	while(write(wfd_nb, fill, sizeof(fill)) > 0)
		;
	struct block_write_arg warg = { .fd = wfd, .done = 0 };
	memset(warg.buf, 'X', sizeof(warg.buf));
	CHECK(pthread_create(&tid, NULL, block_writer_thread, &warg) == 0, "spawn writer");
	usleep(100000);
	CHECK(pthread_kill(tid, SIGUSR1) == 0, "send SIGUSR1 to writer");
	pthread_join(tid, NULL);
	CHECK(warg.ret == -1 && warg.err == EINTR, "blocked write interrupted with EINTR");

	drain_fd(rfd);
	close(wfd_nb);
	close(wfd);
	close(rfd);
	return 0;
}

/*8. Invalid user pointer returns -EFAULT without losing buffered data */
static int test_efault_no_data_loss(void) {
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	const char *safe = "KEEPME12";
	char buf[16];
	void *volatile bad_ptr = (void *)(uintptr_t)0x10;

	CHECK(rfd >= 0 && wfd >= 0, "open dev0");
	CHECK(write(wfd, safe, 8) == 8, "write KEEPME12");

	errno = 0;
	CHECK(write(wfd, bad_ptr, 16) == -1 && errno == EFAULT, "bad write ptr -> EFAULT");

	errno = 0;
	CHECK(read(rfd, bad_ptr, 8) == -1 && errno == EFAULT, "bad read ptr -> EFAULT");

	/*Data must still be intact in the ring buffer */
	ssize_t n = read(rfd, buf, 8);
	CHECK(n == 8 && memcmp(buf, safe, 8) == 0, "no data lost after read EFAULT");

	close(wfd);
	close(rfd);
	return 0;
}

/*9. poll() readiness: POLLOUT, POLLIN, full, and POLLHUP */
static int test_poll_behavior(void) {
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	struct pollfd pfd;
	char buf[256];

	CHECK(rfd >= 0 && wfd >= 0, "open dev0");
	memset(buf, 'P', sizeof(buf));

	/*Empty with writer open: not readable, writable */
	pfd.fd = rfd; pfd.events = POLLIN;
	CHECK(poll(&pfd, 1, 0) == 0, "empty pipe not readable");

	pfd.fd = wfd; pfd.events = POLLOUT;
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLOUT), "empty pipe writable");

	/*Write 16 bytes -> readable */
	CHECK(write(wfd, buf, 16) == 16, "write 16B");
	pfd.fd = rfd; pfd.events = POLLIN;
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN), "empty pipe readable");

	/*Fill completely -> not writable */
	while( write(wfd, buf, sizeof(buf)) > 0)
		;
	pfd.fd = wfd; pfd.events = POLLOUT;
	CHECK(poll(&pfd, 1, 0) == 0, "full pipe not writable");

	/*Drain and close writer -> POLLHUP */
	drain_fd(rfd);
	close(wfd);
	pfd.fd = rfd; pfd.events = POLLIN;
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP), "no writers -> POLLHUP");

	close(rfd);
	return 0;
}

/*10. /dev/sbpipe0 and /dev/sbpipe1 are completely isolated */
static int test_two_devices_isolated(void) {
	int r0 = open(DEV0, O_RDONLY | O_NONBLOCK);
	int w0 = open(DEV0, O_WRONLY | O_NONBLOCK);
	int r1 = open(DEV1, O_RDONLY | O_NONBLOCK);
	int w1 = open(DEV1, O_WRONLY | O_NONBLOCK);
	char fill[256], out[322];

	CHECK(r0 >= 0 && w0 >= 0 && r1 >= 0 && w1 >= 0, "open dev0 & dev1");
	memset(fill, '0', sizeof(fill));

	/*Fill dev0 completely */
	while(write(w0, fill, sizeof(fill)) > 0)
		;
	CHECK(errno == EAGAIN, "dev0 fill");

	/*dev1 must still accept writes and keep data separate */
	CHECK(write(w1, "DEV1_DATA", 9) == 9, "write to dev1 while dev0 is full");
	CHECK(read(r1, out, sizeof(out)) == 9 && memcmp(out, "DEV1_DATA", 9) == 0, "read, exact, data from dev1");

	/*Verify dev0 contains only '0' bytes */
	ssize_t n;
	while ((n = read(r0, fill, sizeof(fill))) > 0) {
		for(ssize_t i = 0; i < n; i ++)
			CHECK(fill[i] == '0', "dev0 not polutted by dev1");
	}

	close(w1); close(r1);
	close(w0); close(r0);
	return 0;
}

/* 11. Atomic writes <= 64 bytes never interleave across concurrent writers */
#define ATOMIC_WRITERS 4
#define ATOMIC_MSGS 1000

static void *atomic_writer_fn(void *arg) {
	int id = *(int *)arg;
	int fd = open(DEV0, O_WRONLY);
	char msg[64];

	if(fd < 0)
		return (void *)-1;
	memset(msg, 'A' + id, sizeof(msg));
	for(int i = 0; i < ATOMIC_MSGS; i++) {
		if(write(fd, msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
			close(fd);
			return (void *)-1;
		}
	}
	close(fd);
	return NULL;
}

static int test_atomic_64b_no_interleave(void) {
	int rfd = open(DEV0, O_RDONLY);
	pthread_t tids[ATOMIC_WRITERS];
	int ids[ATOMIC_WRITERS];
	int counts[ATOMIC_WRITERS] = {0};

	CHECK(rfd >= 0, "open dev0 reader");

	for(int i = 0; i < ATOMIC_WRITERS; i++) {
		ids[i] = i;
		CHECK(pthread_create(&tids[i], NULL, atomic_writer_fn, &ids[i]) == 0, "spawn atomic writer");
	}

	char buf[64];
	int total = 0;
	while (1) {
		ssize_t n = read(rfd, buf, sizeof(buf));
		if(n == 0) 
			break;
		CHECK(n == 64, "read full 64BB atomic message");

		char c = buf[0];
		int id = c - 'A';
		CHECK(id >= 0 && id < ATOMIC_WRITERS, "valid writer tag");
		for(int i = 1; i < 64; i++)
			CHECK(buf[i] == c, "no byte interleaving inside 64B frame");

		counts[id]++;
		total++;
	}

	for(int i = 0; i < ATOMIC_WRITERS; i++) {
		void *res = NULL;
		pthread_join(tids[i], &res);
		CHECK(res == NULL, "atomic writer exited cleanly");
		CHECK(counts[i] == ATOMIC_MSGS, "exact message count per writer");
	}
	CHECK(total == ATOMIC_WRITERS * ATOMIC_MSGS, "exact total atomic message");

	close(rfd);
	return 0;
}

int main(void) {
	printf(" sbpipe Functional & Edge_case test suite\n");

	run_case("1. FIFO ordering & ring wrap-around", test_fifo_and_wrap);
	run_case("2. lseek() returns -ESPIPE", test_lseek_espipe);
	run_case("3. EOF when empty & no writers", test_eof_no_writers);
	run_case("4. Blocking read wakeup & EOF wakeup", test_blocking_read);
	run_case("5. Blocking write on full buffer", test_blocking_write);
	run_case("6. O_NONBLOCK returns -EAGAIN", test_nonblock_eagain);
	run_case("7. Signal interruption (-ERESTARTSYS -> EINTR)", test_signal_interrupt);
	run_case("8. Invalid user pointer (-EFAULT) without data loss", test_efault_no_data_loss);
	run_case("9. poll() readiness (POLLIN/POLLOUT/POLLHUP)", test_poll_behavior);
	run_case("10. Two independent devices (/dev/sbpipe0 & 1)", test_two_devices_isolated);
	run_case("11. Atomic <=64B concurrent writes (no interleaving)", test_atomic_64b_no_interleave);

	printf("=== Summary: %d PASSED, %d FAILED ===\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
