#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NUM_WRITERS 4
#define NUM_READERS 4
#define PKT_MAGIC   0x53425050U
#define PKT_SIZE    64

struct sb_packet {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t crc;
};

_Static_assert(sizeof(struct sb_packet) == PKT_SIZE, "sb_packet must be 64 bytes");

static const char *g_dev_path = "/dev/sbpipe0";
static atomic_int g_stop = 0;
static atomic_uint_fast64_t g_errors = 0;
static pthread_barrier_t g_writer_open_barrier;

struct writer_stats {
	uint32_t id;
	uint64_t tx_count;
	uint64_t tx_sum_seq;
	uint64_t tx_xor_seq;
};

struct reader_stats {
	uint32_t id;
	uint64_t rx_total;
	uint64_t rx_count[NUM_WRITERS];
	uint64_t rx_sum_seq[NUM_WRITERS];
	uint64_t rx_xor_seq[NUM_WRITERS];
};

static uint32_t fnv1a_32(const void *data, size_t len) {
	const uint8_t *p = data;
	uint32_t h = 2166136261U;

	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 16777619U;
	}
	return h;
}

static void fill_packet(struct sb_packet *pkt, uint32_t wid, uint64_t seq) {
	pkt->magic = PKT_MAGIC;
	pkt->writer_id = wid;
	pkt->seq = seq;
	for (size_t i = 0; i < sizeof(pkt->payload); i++)
		pkt->payload[i] = (uint8_t)((wid * 53U + seq * 13U + i) & 0xFFU);
	pkt->crc = fnv1a_32(pkt, offsetof(struct sb_packet, crc));
}

static int verify_packet(const struct sb_packet *pkt) {
	if (pkt->magic != PKT_MAGIC)
		return -1;
	if (pkt->writer_id >= NUM_WRITERS)
		return -2;
	if (fnv1a_32(pkt, offsetof(struct sb_packet, crc)) != pkt->crc)
		return -3;
	for (size_t i = 0; i < sizeof(pkt->payload); i++) {
		uint8_t exp = (uint8_t)((pkt->writer_id * 53U + pkt->seq * 13U + i) & 0xFFU);
		if (pkt->payload[i] != exp)
			return -4;
	}
	return 0;
}

static void record_error(const char *msg, uint32_t tid, ssize_t n, int err) {
	uint64_t cnt = atomic_fetch_add(&g_errors, 1);
	if (cnt < 10) {
		fprintf(stderr, "  [ERR #%" PRIu64 "] thread=%u: %s (ret=%zd, errno=%d)\n",
			cnt + 1, tid, msg, n, err);
	}
}

static void *writer_thread(void *arg) {
	struct writer_stats *st = arg;
	struct sb_packet pkt;
	int fd = open(g_dev_path, O_WRONLY);

	/* Ensure all writers have opened the pipe before main drops hold_wfd */
	pthread_barrier_wait(&g_writer_open_barrier);

	if (fd < 0) {
		record_error("writer open failed", st->id, fd, errno);
		return NULL;
	}

	uint64_t seq = 0;
	while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
		fill_packet(&pkt, st->id, seq);
		ssize_t n = write(fd, &pkt, sizeof(pkt));
		if (n != (ssize_t)sizeof(pkt)) {
			record_error("writer short/failed write", st->id, n, errno);
			break;
		}
		st->tx_count++;
		st->tx_sum_seq += seq;
		st->tx_xor_seq ^= seq;
		seq++;
	}

	close(fd);
	return NULL;
}

static void *reader_thread(void *arg) {
	struct reader_stats *st = arg;
	struct sb_packet pkt;
	int fd = open(g_dev_path, O_RDONLY);

	if (fd < 0) {
		record_error("reader open failed", st->id, fd, errno);
		return NULL;
	}

	while (1) {
		ssize_t n = read(fd, &pkt, sizeof(pkt));
		if (n == 0)
			break; /* EOF after all writers closed */
		if (n != (ssize_t)sizeof(pkt)) {
			record_error("reader short/failed read", st->id, n, errno);
			break;
		}
		int v = verify_packet(&pkt);
		if (v != 0) {
			record_error("corrupted/interleaved packet detected", st->id, v, 0);
			continue;
		}
		uint32_t w = pkt.writer_id;
		st->rx_total++;
		st->rx_count[w]++;
		st->rx_sum_seq[w] += pkt.seq;
		st->rx_xor_seq[w] ^= pkt.seq;
	}

	close(fd);
	return NULL;
}

int main(int argc, char **argv) {
	int duration_sec = 60;

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc >= 2)
		g_dev_path = argv[1];
	if (argc >= 3)
		duration_sec = atoi(argv[2]);
	if (duration_sec < 1)
		duration_sec = 60;

	printf("=== sbpipe Stress Test: %d Writers + %d Readers on %s for %ds ===\n",
	       NUM_WRITERS, NUM_READERS, g_dev_path, duration_sec);

	pthread_t w_tids[NUM_WRITERS], r_tids[NUM_READERS];
	static struct writer_stats w_st[NUM_WRITERS];
	static struct reader_stats r_st[NUM_READERS];
	struct timespec t0, t1;

	memset(w_st, 0, sizeof(w_st));
	memset(r_st, 0, sizeof(r_st));

	/* Hold a temporary writer fd so readers do not hit premature EOF at startup */
	int hold_wfd = open(g_dev_path, O_WRONLY);
	if (hold_wfd < 0) {
		perror("open hold_wfd");
		return 1;
	}

	if (pthread_barrier_init(&g_writer_open_barrier, NULL, NUM_WRITERS + 1) != 0) {
		perror("pthread_barrier_init");
		close(hold_wfd);
		return 1;
	}

	clock_gettime(CLOCK_MONOTONIC, &t0);

	for (uint32_t i = 0; i < NUM_READERS; i++) {
		r_st[i].id = i;
		if (pthread_create(&r_tids[i], NULL, reader_thread, &r_st[i]) != 0) {
			perror("pthread_create reader");
			return 1;
		}
	}

	for (uint32_t i = 0; i < NUM_WRITERS; i++) {
		w_st[i].id = i;
		if (pthread_create(&w_tids[i], NULL, writer_thread, &w_st[i]) != 0) {
			perror("pthread_create writer");
			return 1;
		}
	}

	/* All writers now hold their own fds; release startup barrier deterministically */
	pthread_barrier_wait(&g_writer_open_barrier);
	close(hold_wfd);

	for (int s = 1; s <= duration_sec; s++) {
		sleep(1);
		if (s % 10 == 0 || s == duration_sec)
			printf("  ... elapsed %d / %d s (errors so far: %" PRIu64 ")\n",
			       s, duration_sec, atomic_load(&g_errors));
	}

	atomic_store(&g_stop, 1);

	struct timespec join_deadline;
	clock_gettime(CLOCK_REALTIME, &join_deadline);
	join_deadline.tv_sec += 3;

	int hung = 0;
	for (int i = 0; i < NUM_WRITERS; i++) {
		int jret = pthread_timedjoin_np(w_tids[i], NULL, &join_deadline);
		if (jret != 0) {
			fprintf(stderr, "  [ERR] writer %d hung on shutdown (driver deadlock/lost wakeup, err=%d)\n",
				i, jret);
			atomic_fetch_add(&g_errors, 1);
			hung = 1;
		}
	}
	for (int i = 0; i < NUM_READERS; i++) {
		int jret = pthread_timedjoin_np(r_tids[i], NULL, &join_deadline);
		if (jret != 0) {
			fprintf(stderr, "  [ERR] reader %d hung on shutdown (driver deadlock/lost EOF, err=%d)\n",
				i, jret);
			atomic_fetch_add(&g_errors, 1);
			hung = 1;
		}
	}
	if (!hung)
		pthread_barrier_destroy(&g_writer_open_barrier);

	clock_gettime(CLOCK_MONOTONIC, &t1);
	double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;

	uint64_t total_tx = 0, total_rx = 0;
	int mismatch = 0;

	for (int w = 0; w < NUM_WRITERS; w++) {
		uint64_t rx_c = 0, rx_sum = 0, rx_xor = 0;
		for (int r = 0; r < NUM_READERS; r++) {
			rx_c += r_st[r].rx_count[w];
			rx_sum += r_st[r].rx_sum_seq[w];
			rx_xor ^= r_st[r].rx_xor_seq[w];
		}
		total_tx += w_st[w].tx_count;
		total_rx += rx_c;

		printf("  Writer %d: TX=%" PRIu64 ", RX=%" PRIu64 ", sum_ok=%s, xor_ok=%s\n",
		       w, w_st[w].tx_count, rx_c,
		       (w_st[w].tx_sum_seq == rx_sum) ? "YES" : "NO",
		       (w_st[w].tx_xor_seq == rx_xor) ? "YES" : "NO");

		if (w_st[w].tx_count != rx_c ||
		    w_st[w].tx_sum_seq != rx_sum ||
		    w_st[w].tx_xor_seq != rx_xor) {
			mismatch = 1;
		}
	}

	uint64_t errs = atomic_load(&g_errors);
	double mb = (double)(total_rx * PKT_SIZE) / (1024.0 * 1024.0);

	printf("=== Result: elapsed=%.2fs, total_pkts=%" PRIu64 " (%.2f MB, %.2f MB/s), errors=%" PRIu64 " ===\n",
	       elapsed, total_rx, mb, mb / elapsed, errs);

	if (errs == 0 && !mismatch && total_tx > 0 && total_tx == total_rx) {
		printf("[PASS] Stress test succeeded with 100%% data integrity.\n");
		return 0;
	}

	printf("[FAIL] Stress test detected integrity errors or packet mismatch!\n");
	return 1;
}
