/*
 * test_sbpipe.c - Comprehensive functional, edge-case, and multi-threaded
 *                 stress test suite for the sbpipe Linux kernel driver.
 *
 * Usage:
 *   ./test_sbpipe <test_name> [args...]
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define PKT_MAGIC 0x53425050U /* "SBPP" */
#define PKT_SIZE  64U
#define STRESS_WRITERS 4
#define STRESS_READERS 4

struct __attribute__((packed)) stress_pkt {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t crc32;
};

_Static_assert(sizeof(struct stress_pkt) == PKT_SIZE, "stress_pkt must be 64 bytes");

/* ---------- Utilities ---------- */

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000,
		.tv_nsec = (long)(ms % 1000) * 1000000L,
	};
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
}

static uint32_t crc32_table[256];
static bool crc32_ready = false;

static void crc32_init(void)
{
	if (crc32_ready)
		return;
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int j = 0; j < 8; j++)
			c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
		crc32_table[i] = c;
	}
	crc32_ready = true;
}

static uint32_t crc32_calc(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t c = 0xFFFFFFFFU;
	for (size_t i = 0; i < len; i++)
		c = crc32_table[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
	return c ^ 0xFFFFFFFFU;
}

static void fill_packet(struct stress_pkt *pkt, uint32_t wid, uint64_t seq)
{
	pkt->magic = PKT_MAGIC;
	pkt->writer_id = wid;
	pkt->seq = seq;
	uint8_t base = (uint8_t)((wid * 37U + (seq & 0xFFU)) & 0xFFU);
	for (size_t i = 0; i < sizeof(pkt->payload); i++)
		pkt->payload[i] = (uint8_t)(base ^ (uint8_t)(i * 13U + wid));
	pkt->crc32 = crc32_calc(pkt, sizeof(*pkt) - sizeof(pkt->crc32));
}

static int verify_packet(const struct stress_pkt *pkt, uint32_t max_writers)
{
	if (pkt->magic != PKT_MAGIC)
		return 1; /* bad magic */
	if (pkt->writer_id >= max_writers)
		return 2; /* bad writer_id */
	uint32_t expected_crc = crc32_calc(pkt, sizeof(*pkt) - sizeof(pkt->crc32));
	if (pkt->crc32 != expected_crc)
		return 3; /* bad crc */
	uint8_t base = (uint8_t)((pkt->writer_id * 37U + (pkt->seq & 0xFFU)) & 0xFFU);
	for (size_t i = 0; i < sizeof(pkt->payload); i++) {
		uint8_t exp = (uint8_t)(base ^ (uint8_t)(i * 13U + pkt->writer_id));
		if (pkt->payload[i] != exp)
			return 4; /* bad payload */
	}
	return 0;
}

static int drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return -1;
	uint8_t tmp[512];
	for (;;) {
		ssize_t n = read(fd, tmp, sizeof(tmp));
		if (n <= 0)
			break;
	}
	close(fd);
	return 0;
}

/* ---------- TC02: Independence & Capacity ---------- */

static int test_tc02_isolation(void)
{
	drain_device(DEV0);
	drain_device(DEV1);

	int fd0 = open(DEV0, O_RDWR | O_NONBLOCK);
	int fd1 = open(DEV1, O_RDWR | O_NONBLOCK);
	if (fd0 < 0 || fd1 < 0) {
		perror("open sbpipe0/1");
		return 1;
	}

	const char *msg0 = "DEVICE_ZERO_ONLY_DATA";
	const char *msg1 = "DEVICE_ONE_SEPARATE_STREAM";
	char buf[64];

	if (write(fd0, msg0, strlen(msg0)) != (ssize_t)strlen(msg0)) {
		fprintf(stderr, "FAIL: write to sbpipe0 failed\n");
		goto fail;
	}

	/* sbpipe1 must still be empty */
	errno = 0;
	if (read(fd1, buf, sizeof(buf)) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: sbpipe1 not empty after writing to sbpipe0 (errno=%d)\n", errno);
		goto fail;
	}

	if (write(fd1, msg1, strlen(msg1)) != (ssize_t)strlen(msg1)) {
		fprintf(stderr, "FAIL: write to sbpipe1 failed\n");
		goto fail;
	}

	memset(buf, 0, sizeof(buf));
	ssize_t n0 = read(fd0, buf, sizeof(buf));
	if (n0 != (ssize_t)strlen(msg0) || memcmp(buf, msg0, strlen(msg0)) != 0) {
		fprintf(stderr, "FAIL: sbpipe0 read mismatch\n");
		goto fail;
	}

	memset(buf, 0, sizeof(buf));
	ssize_t n1 = read(fd1, buf, sizeof(buf));
	if (n1 != (ssize_t)strlen(msg1) || memcmp(buf, msg1, strlen(msg1)) != 0) {
		fprintf(stderr, "FAIL: sbpipe1 read mismatch\n");
		goto fail;
	}

	close(fd0);
	close(fd1);
	printf("PASS: sbpipe0 and sbpipe1 maintain independent ring buffers and states\n");
	return 0;

fail:
	close(fd0);
	close(fd1);
	return 1;
}

static int test_tc02_capacity(size_t expected_cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	uint8_t *wbuf = malloc(expected_cap + 128);
	uint8_t *rbuf = malloc(expected_cap + 128);
	if (!wbuf || !rbuf) {
		perror("malloc");
		close(fd);
		free(wbuf);
		free(rbuf);
		return 1;
	}

	for (size_t i = 0; i < expected_cap + 128; i++)
		wbuf[i] = (uint8_t)((i * 73U + 19U) & 0xFFU);

	size_t total_written = 0;
	while (total_written < expected_cap + 128) {
		ssize_t n = write(fd, wbuf + total_written, 64);
		if (n > 0) {
			total_written += (size_t)n;
		} else if (n < 0 && errno == EAGAIN) {
			break;
		} else {
			fprintf(stderr, "FAIL: unexpected write return %zd errno=%d\n", n, errno);
			goto fail;
		}
	}

	/* Try single-byte write to ensure exact full capacity */
	while (total_written < expected_cap + 128) {
		ssize_t n = write(fd, wbuf + total_written, 1);
		if (n > 0) {
			total_written += (size_t)n;
		} else if (n < 0 && errno == EAGAIN) {
			break;
		} else {
			fprintf(stderr, "FAIL: unexpected 1-byte write return %zd errno=%d\n", n, errno);
			goto fail;
		}
	}

	if (total_written != expected_cap) {
		fprintf(stderr, "FAIL: expected capacity %zu, actually stored %zu bytes\n",
			expected_cap, total_written);
		goto fail;
	}

	size_t total_read = 0;
	while (total_read < expected_cap) {
		ssize_t n = read(fd, rbuf + total_read, expected_cap - total_read);
		if (n <= 0) {
			fprintf(stderr, "FAIL: read failed at %zu/%zu (n=%zd, errno=%d)\n",
				total_read, expected_cap, n, errno);
			goto fail;
		}
		total_read += (size_t)n;
	}

	if (memcmp(wbuf, rbuf, expected_cap) != 0) {
		fprintf(stderr, "FAIL: data mismatch when draining capacity=%zu\n", expected_cap);
		goto fail;
	}

	close(fd);
	free(wbuf);
	free(rbuf);
	printf("PASS: verified exact device capacity = %zu bytes\n", expected_cap);
	return 0;

fail:
	close(fd);
	free(wbuf);
	free(rbuf);
	return 1;
}

/* ---------- TC03: lseek returns -ESPIPE ---------- */

static int test_tc03_lseek(void)
{
	int fd = open(DEV0, O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	int whences[3] = { SEEK_SET, SEEK_CUR, SEEK_END };
	for (int i = 0; i < 3; i++) {
		errno = 0;
		off_t pos = lseek(fd, 0, whences[i]);
		if (pos != (off_t)-1 || errno != ESPIPE) {
			fprintf(stderr, "FAIL: lseek(whence=%d) returned %lld errno=%d (expected -1, ESPIPE=%d)\n",
				whences[i], (long long)pos, errno, ESPIPE);
			close(fd);
			return 1;
		}
	}

	close(fd);
	printf("PASS: lseek() returns -1 with ESPIPE for SEEK_SET/SEEK_CUR/SEEK_END\n");
	return 0;
}

/* ---------- TC04: FIFO read & ring-buffer wrap-around ---------- */

static int test_tc04_fifo_wrap(size_t cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	size_t total_target = cap * 5 + 333;
	uint8_t *expected = malloc(total_target);
	uint8_t *actual = malloc(total_target);
	if (!expected || !actual) {
		perror("malloc");
		close(fd);
		free(expected);
		free(actual);
		return 1;
	}

	for (size_t i = 0; i < total_target; i++)
		expected[i] = (uint8_t)((i * 131U + 7U) & 0xFFU);

	const size_t wchunks[] = { 37, 113, 251, 509, 64, 19 };
	const size_t rchunks[] = { 29, 97, 199, 401, 53 };
	size_t wpos = 0, rpos = 0, wi = 0, ri = 0;

	while (rpos < total_target) {
		if (wpos < total_target) {
			size_t want = wchunks[wi++ % 6];
			if (want > total_target - wpos)
				want = total_target - wpos;
			ssize_t n = write(fd, expected + wpos, want);
			if (n > 0)
				wpos += (size_t)n;
			else if (n < 0 && errno != EAGAIN) {
				fprintf(stderr, "FAIL: write error %d\n", errno);
				goto fail;
			}
		}

		size_t want_r = rchunks[ri++ % 5];
		if (want_r > total_target - rpos)
			want_r = total_target - rpos;
		ssize_t nr = read(fd, actual + rpos, want_r);
		if (nr > 0)
			rpos += (size_t)nr;
		else if (nr < 0 && errno != EAGAIN) {
			fprintf(stderr, "FAIL: read error %d\n", errno);
			goto fail;
		}
	}

	if (memcmp(expected, actual, total_target) != 0) {
		fprintf(stderr, "FAIL: FIFO wrap-around data corruption\n");
		goto fail;
	}

	/* Buffer must now be empty (removed on read) */
	uint8_t dummy;
	errno = 0;
	if (read(fd, &dummy, 1) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: expected empty buffer (EAGAIN) after reading all data\n");
		goto fail;
	}

	close(fd);
	free(expected);
	free(actual);
	printf("PASS: FIFO ordering, removal-on-read, and wrap-around verified across %zu bytes\n",
	       total_target);
	return 0;

fail:
	close(fd);
	free(expected);
	free(actual);
	return 1;
}

/* ---------- TC05: Blocking read sleeps until data arrives ---------- */

struct read_thread_arg {
	int fd;
	char buf[128];
	size_t len;
	ssize_t ret;
	int err;
	atomic_int done;
	uint64_t elapsed_ms;
};

static void *blocking_reader_fn(void *arg)
{
	struct read_thread_arg *a = (struct read_thread_arg *)arg;
	uint64_t t0 = now_ms();
	errno = 0;
	a->ret = read(a->fd, a->buf, a->len);
	a->err = errno;
	a->elapsed_ms = now_ms() - t0;
	atomic_store(&a->done, 1);
	return NULL;
}

static int test_tc05_read_blocks(void)
{
	drain_device(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		perror("open");
		return 1;
	}

	struct read_thread_arg arg = { .fd = rfd, .len = sizeof(arg.buf) };
	atomic_init(&arg.done, 0);

	pthread_t th;
	if (pthread_create(&th, NULL, blocking_reader_fn, &arg) != 0) {
		perror("pthread_create");
		close(wfd);
		close(rfd);
		return 1;
	}

	sleep_ms(160);
	if (atomic_load(&arg.done) != 0) {
		fprintf(stderr, "FAIL: reader did not block on empty buffer with active writer\n");
		pthread_join(th, NULL);
		close(wfd);
		close(rfd);
		return 1;
	}

	const char *msg = "WAKEUP_DATA_FROM_WRITER";
	if (write(wfd, msg, strlen(msg)) != (ssize_t)strlen(msg)) {
		fprintf(stderr, "FAIL: writer failed to wake reader\n");
		close(wfd);
		pthread_join(th, NULL);
		close(rfd);
		return 1;
	}

	pthread_join(th, NULL);
	close(wfd);
	close(rfd);

	if (arg.ret != (ssize_t)strlen(msg) || memcmp(arg.buf, msg, strlen(msg)) != 0 ||
	    arg.elapsed_ms < 120) {
		fprintf(stderr, "FAIL: reader ret=%zd elapsed=%" PRIu64 "ms\n",
			arg.ret, arg.elapsed_ms);
		return 1;
	}

	printf("PASS: blocking read() slept %" PRIu64 " ms and received %zd bytes upon write\n",
	       arg.elapsed_ms, arg.ret);
	return 0;
}

/* ---------- TC06: EOF when buffer empty and no writers open ---------- */

static int test_tc06_read_eof(void)
{
	drain_device(DEV0);

	/* Part A: immediate EOF when no writers are open */
	int rfd = open(DEV0, O_RDONLY);
	if (rfd < 0) {
		perror("open rfd");
		return 1;
	}
	char buf[32];
	ssize_t n = read(rfd, buf, sizeof(buf));
	close(rfd);
	if (n != 0) {
		fprintf(stderr, "FAIL: expected immediate EOF (0), got %zd (errno=%d)\n", n, errno);
		return 1;
	}

	/* Part B: blocked reader wakes and receives EOF when last writer closes */
	int wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		perror("open");
		return 1;
	}

	struct read_thread_arg arg = { .fd = rfd, .len = sizeof(arg.buf) };
	atomic_init(&arg.done, 0);

	pthread_t th;
	pthread_create(&th, NULL, blocking_reader_fn, &arg);

	sleep_ms(140);
	if (atomic_load(&arg.done) != 0) {
		fprintf(stderr, "FAIL: reader returned early before writer closed\n");
		close(wfd);
		pthread_join(th, NULL);
		close(rfd);
		return 1;
	}

	close(wfd); /* Closing last writer must wake reader with EOF */
	pthread_join(th, NULL);
	close(rfd);

	if (arg.ret != 0 || arg.elapsed_ms < 100) {
		fprintf(stderr, "FAIL: expected EOF (0) after writer close, got ret=%zd elapsed=%" PRIu64 "ms\n",
			arg.ret, arg.elapsed_ms);
		return 1;
	}

	printf("PASS: read() returns 0 (EOF) immediately with no writers and upon last writer close (%" PRIu64 " ms)\n",
	       arg.elapsed_ms);
	return 0;
}

/* ---------- TC07: Partial write when free space < len (len > 64) ---------- */

static int test_tc07_write_partial(size_t cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	size_t prefill = cap - 200;
	uint8_t *p1 = malloc(prefill);
	uint8_t p2[500];
	uint8_t *rbuf = malloc(cap);
	if (!p1 || !rbuf) {
		perror("malloc");
		close(fd);
		free(p1);
		free(rbuf);
		return 1;
	}

	memset(p1, 0xAA, prefill);
	memset(p2, 0x55, sizeof(p2));

	if (write(fd, p1, prefill) != (ssize_t)prefill) {
		fprintf(stderr, "FAIL: prefill write failed\n");
		goto fail;
	}

	ssize_t nw = write(fd, p2, sizeof(p2));
	if (nw != 200) {
		fprintf(stderr, "FAIL: expected partial write of 200 bytes, got %zd (errno=%d)\n",
			nw, errno);
		goto fail;
	}

	size_t got = 0;
	while (got < cap) {
		ssize_t nr = read(fd, rbuf + got, cap - got);
		if (nr <= 0) {
			fprintf(stderr, "FAIL: read back failed\n");
			goto fail;
		}
		got += (size_t)nr;
	}

	if (memcmp(rbuf, p1, prefill) != 0 || memcmp(rbuf + prefill, p2, 200) != 0) {
		fprintf(stderr, "FAIL: data mismatch after partial write\n");
		goto fail;
	}

	close(fd);
	free(p1);
	free(rbuf);
	printf("PASS: write(500) with 200 bytes free stored exactly 200 bytes\n");
	return 0;

fail:
	close(fd);
	free(p1);
	free(rbuf);
	return 1;
}

/* ---------- TC08: Blocking write sleeps when full until reader frees space ---------- */

struct write_thread_arg {
	int fd;
	const uint8_t *buf;
	size_t len;
	ssize_t ret;
	int err;
	atomic_int done;
	uint64_t elapsed_ms;
};

static void *blocking_writer_fn(void *arg)
{
	struct write_thread_arg *a = (struct write_thread_arg *)arg;
	uint64_t t0 = now_ms();
	errno = 0;
	a->ret = write(a->fd, a->buf, a->len);
	a->err = errno;
	a->elapsed_ms = now_ms() - t0;
	atomic_store(&a->done, 1);
	return NULL;
}

static int test_tc08_write_blocks(size_t cap)
{
	drain_device(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		perror("open");
		return 1;
	}

	uint8_t *fill = malloc(cap);
	uint8_t extra[128];
	uint8_t drain[256];
	memset(fill, 0x33, cap);
	memset(extra, 0x77, sizeof(extra));

	if (write(wfd, fill, cap) != (ssize_t)cap) {
		fprintf(stderr, "FAIL: could not fill buffer\n");
		goto fail;
	}

	struct write_thread_arg warg = {
		.fd = wfd,
		.buf = extra,
		.len = sizeof(extra),
	};
	atomic_init(&warg.done, 0);

	pthread_t th;
	pthread_create(&th, NULL, blocking_writer_fn, &warg);

	sleep_ms(160);
	if (atomic_load(&warg.done) != 0) {
		fprintf(stderr, "FAIL: writer did not sleep on full buffer\n");
		pthread_join(th, NULL);
		goto fail;
	}

	/* Free 256 bytes */
	if (read(rfd, drain, sizeof(drain)) != (ssize_t)sizeof(drain)) {
		fprintf(stderr, "FAIL: reader failed to free space\n");
		pthread_join(th, NULL);
		goto fail;
	}

	pthread_join(th, NULL);
	if (warg.ret != (ssize_t)sizeof(extra) || warg.elapsed_ms < 120) {
		fprintf(stderr, "FAIL: blocked writer returned %zd elapsed=%" PRIu64 "ms\n",
			warg.ret, warg.elapsed_ms);
		goto fail;
	}

	close(wfd);
	/* Verify remaining cap - 256 + 128 bytes match */
	size_t rem = cap - sizeof(drain);
	uint8_t *check = malloc(rem + sizeof(extra));
	size_t got = 0;
	while (got < rem + sizeof(extra)) {
		ssize_t nr = read(rfd, check + got, rem + sizeof(extra) - got);
		if (nr <= 0)
			break;
		got += (size_t)nr;
	}
	close(rfd);

	bool ok = (got == rem + sizeof(extra)) &&
		  (memcmp(check, fill + sizeof(drain), rem) == 0) &&
		  (memcmp(check + rem, extra, sizeof(extra)) == 0);
	free(check);
	free(fill);

	if (!ok) {
		fprintf(stderr, "FAIL: data integrity mismatch after blocked write\n");
		return 1;
	}

	printf("PASS: blocking write() slept %" PRIu64 " ms on full buffer and completed upon read\n",
	       warg.elapsed_ms);
	return 0;

fail:
	close(wfd);
	close(rfd);
	free(fill);
	return 1;
}

/* ---------- TC09: Atomic write <= 64 bytes (space boundary + concurrent writers) ---------- */

#define ATOMIC_WRITERS 4
#define ATOMIC_PKTS_PER_WRITER 4000

struct atomic_writer_arg {
	uint32_t wid;
	int failed;
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_writer_arg *a = (struct atomic_writer_arg *)arg;
	int fd = open(DEV0, O_WRONLY);
	if (fd < 0) {
		a->failed = 1;
		return NULL;
	}

	struct stress_pkt pkt;
	for (uint64_t seq = 0; seq < ATOMIC_PKTS_PER_WRITER; seq++) {
		fill_packet(&pkt, a->wid, seq);
		ssize_t n = write(fd, &pkt, sizeof(pkt));
		if (n != (ssize_t)sizeof(pkt)) {
			fprintf(stderr, "FAIL: atomic 64B write returned %zd (errno=%d)\n", n, errno);
			a->failed = 1;
			break;
		}
	}

	close(fd);
	return NULL;
}

struct atomic_reader_arg {
	int rfd;
	uint64_t total_read;
	uint64_t bad_pkts;
	uint64_t bad_order;
	uint64_t partial_reads;
	uint64_t expected_seq[ATOMIC_WRITERS];
};

static void *atomic_reader_fn(void *arg)
{
	struct atomic_reader_arg *a = (struct atomic_reader_arg *)arg;
	struct stress_pkt pkt;

	for (;;) {
		ssize_t n = read(a->rfd, &pkt, sizeof(pkt));
		if (n == 0)
			break; /* EOF */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "FAIL: reader error errno=%d\n", errno);
			a->bad_pkts++;
			break;
		}
		if (n != (ssize_t)sizeof(pkt)) {
			a->partial_reads++;
			if (a->partial_reads <= 5)
				fprintf(stderr, "FAIL: partial read of %zd bytes during 64B atomic write test\n", n);
			continue;
		}
		int v = verify_packet(&pkt, ATOMIC_WRITERS);
		if (v != 0) {
			a->bad_pkts++;
			if (a->bad_pkts <= 5)
				fprintf(stderr, "FAIL: corrupted/interleaved 64B packet (code=%d magic=0x%x wid=%u)\n",
					v, pkt.magic, pkt.writer_id);
		} else {
			if (pkt.seq != a->expected_seq[pkt.writer_id])
				a->bad_order++;
			a->expected_seq[pkt.writer_id]++;
		}
		a->total_read++;
	}
	return NULL;
}

static int test_tc09_atomic_write64(size_t cap)
{
	crc32_init();
	drain_device(DEV0);

	/* Part A: when free space < 64B (32B free), write(64) must not split */
	int wfd = open(DEV0, O_WRONLY);
	int wnbfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	int rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || wnbfd < 0 || rfd < 0) {
		perror("open");
		return 1;
	}

	uint8_t *fill = malloc(cap);
	uint8_t blk64[64];
	uint8_t tmp[64];
	memset(fill, 0x11, cap);
	memset(blk64, 0x99, sizeof(blk64));

	size_t prefill = cap - 32;
	if (write(wfd, fill, prefill) != (ssize_t)prefill) {
		fprintf(stderr, "FAIL: prefill failed\n");
		free(fill);
		close(wfd);
		close(wnbfd);
		close(rfd);
		return 1;
	}

	errno = 0;
	if (write(wnbfd, blk64, 64) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: nonblock write(64) with 32B free did not return EAGAIN (errno=%d)\n",
			errno);
		free(fill);
		close(wfd);
		close(wnbfd);
		close(rfd);
		return 1;
	}

	struct write_thread_arg warg = { .fd = wfd, .buf = blk64, .len = 64 };
	atomic_init(&warg.done, 0);
	pthread_t wth;
	pthread_create(&wth, NULL, blocking_writer_fn, &warg);

	sleep_ms(120);
	if (atomic_load(&warg.done) != 0) {
		fprintf(stderr, "FAIL: blocking write(64) proceeded with only 32B free\n");
		goto part_a_fail;
	}

	/* Free 16B -> total free = 48B (still < 64B, must still sleep) */
	if (read(rfd, tmp, 16) != 16)
		goto part_a_fail;
	sleep_ms(100);
	if (atomic_load(&warg.done) != 0) {
		fprintf(stderr, "FAIL: blocking write(64) proceeded with only 48B free\n");
		goto part_a_fail;
	}

	/* Free 16B -> total free = 64B (must wake and write all 64B at once) */
	if (read(rfd, tmp, 16) != 16)
		goto part_a_fail;

	pthread_join(wth, NULL);
	close(wfd);
	close(wnbfd);
	close(rfd);
	free(fill);
	drain_device(DEV0);

	if (warg.ret != 64) {
		fprintf(stderr, "FAIL: blocking atomic write(64) returned %zd\n", warg.ret);
		return 1;
	}

	/* Part B: 4 concurrent writers writing 64B packets, 1 reader verifying zero interleaving */
	int sentinel_wfd = open(DEV0, O_WRONLY);
	rfd = open(DEV0, O_RDONLY);
	if (sentinel_wfd < 0 || rfd < 0) {
		perror("open sentinel/rfd");
		if (sentinel_wfd >= 0)
			close(sentinel_wfd);
		if (rfd >= 0)
			close(rfd);
		return 1;
	}

	struct atomic_reader_arg rarg;
	memset(&rarg, 0, sizeof(rarg));
	rarg.rfd = rfd;

	pthread_t rth;
	pthread_create(&rth, NULL, atomic_reader_fn, &rarg);

	pthread_t writers[ATOMIC_WRITERS];
	struct atomic_writer_arg wargs[ATOMIC_WRITERS];
	for (uint32_t i = 0; i < ATOMIC_WRITERS; i++) {
		wargs[i].wid = i;
		wargs[i].failed = 0;
		pthread_create(&writers[i], NULL, atomic_writer_fn, &wargs[i]);
	}

	for (uint32_t i = 0; i < ATOMIC_WRITERS; i++)
		pthread_join(writers[i], NULL);

	/* All writers closed; close sentinel so reader drains and hits EOF */
	close(sentinel_wfd);
	pthread_join(rth, NULL);
	close(rfd);

	uint64_t total_expected = (uint64_t)ATOMIC_WRITERS * ATOMIC_PKTS_PER_WRITER;
	int wfail = 0;
	for (uint32_t i = 0; i < ATOMIC_WRITERS; i++)
		wfail += wargs[i].failed;

	if (wfail || rarg.partial_reads || rarg.bad_pkts || rarg.bad_order ||
	    rarg.total_read != total_expected) {
		fprintf(stderr,
			"FAIL: atomic64 concurrent test failed: read=%" PRIu64 "/%" PRIu64
			" bad_pkts=%" PRIu64 " bad_order=%" PRIu64 " partial=%" PRIu64 " wfail=%d\n",
			rarg.total_read, total_expected, rarg.bad_pkts, rarg.bad_order,
			rarg.partial_reads, wfail);
		return 1;
	}

	printf("PASS: 64-byte atomic write boundary + %" PRIu64 " concurrent 64B packets verified with 0 interleaving\n",
	       rarg.total_read);
	return 0;

part_a_fail:
	close(wfd);
	close(wnbfd);
	close(rfd);
	free(fill);
	return 1;
}

/* ---------- TC10: O_NONBLOCK returns -EAGAIN ---------- */

static int test_tc10_nonblock(size_t cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	char buf[64];
	errno = 0;
	if (read(fd, buf, sizeof(buf)) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: nonblock read on empty pipe returned errno=%d (expected EAGAIN)\n", errno);
		close(fd);
		return 1;
	}

	uint8_t *fill = malloc(cap);
	memset(fill, 0x42, cap);
	if (write(fd, fill, cap) != (ssize_t)cap) {
		fprintf(stderr, "FAIL: could not fill pipe\n");
		free(fill);
		close(fd);
		return 1;
	}

	errno = 0;
	if (write(fd, buf, 1) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: nonblock write(1) on full pipe returned errno=%d (expected EAGAIN)\n", errno);
		free(fill);
		close(fd);
		return 1;
	}

	errno = 0;
	if (write(fd, buf, 64) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: nonblock write(64) on full pipe returned errno=%d (expected EAGAIN)\n", errno);
		free(fill);
		close(fd);
		return 1;
	}

	free(fill);
	close(fd);
	drain_device(DEV0);
	printf("PASS: O_NONBLOCK read() on empty and write() on full both return -1 with EAGAIN\n");
	return 0;
}

/* ---------- TC11: Signal interrupts sleeping read()/write() (-ERESTARTSYS -> EINTR) ---------- */

static atomic_int sigusr1_hits = 0;

static void sigusr1_handler(int signo)
{
	(void)signo;
	atomic_fetch_add(&sigusr1_hits, 1);
}

static int test_tc11_signal_eintr(size_t cap)
{
	drain_device(DEV0);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0; /* Explicitly NO SA_RESTART so -ERESTARTSYS surfaces as EINTR */
	if (sigaction(SIGUSR1, &sa, NULL) < 0) {
		perror("sigaction");
		return 1;
	}

	/* Part A: interrupt sleeping read() */
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		perror("open");
		return 1;
	}

	struct read_thread_arg rarg = { .fd = rfd, .len = sizeof(rarg.buf) };
	atomic_init(&rarg.done, 0);
	pthread_t rth;
	pthread_create(&rth, NULL, blocking_reader_fn, &rarg);

	sleep_ms(120);
	pthread_kill(rth, SIGUSR1);
	pthread_join(rth, NULL);

	if (rarg.ret != -1 || rarg.err != EINTR) {
		fprintf(stderr, "FAIL: interrupted read() returned %zd errno=%d (expected -1, EINTR=%d)\n",
			rarg.ret, rarg.err, EINTR);
		close(wfd);
		close(rfd);
		return 1;
	}

	/* Part B: interrupt sleeping write() on full buffer */
	uint8_t *fill = malloc(cap);
	memset(fill, 0x22, cap);
	if (write(wfd, fill, cap) != (ssize_t)cap) {
		fprintf(stderr, "FAIL: fill failed\n");
		free(fill);
		close(wfd);
		close(rfd);
		return 1;
	}

	uint8_t extra[32] = { 0 };
	struct write_thread_arg warg = { .fd = wfd, .buf = extra, .len = sizeof(extra) };
	atomic_init(&warg.done, 0);
	pthread_t wth;
	pthread_create(&wth, NULL, blocking_writer_fn, &warg);

	sleep_ms(120);
	pthread_kill(wth, SIGUSR1);
	pthread_join(wth, NULL);

	free(fill);
	close(wfd);
	close(rfd);
	drain_device(DEV0);

	if (warg.ret != -1 || warg.err != EINTR) {
		fprintf(stderr, "FAIL: interrupted write() returned %zd errno=%d (expected -1, EINTR=%d)\n",
			warg.ret, warg.err, EINTR);
		return 1;
	}

	printf("PASS: signal interrupts sleeping read() and write() (-ERESTARTSYS -> EINTR, hits=%d)\n",
	       atomic_load(&sigusr1_hits));
	return 0;
}

/* ---------- TC12: Invalid user pointers return -EFAULT without mutating buffer ---------- */

static int test_tc12_efault(size_t cap)
{
	drain_device(DEV0);
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	long pg = sysconf(_SC_PAGESIZE);
	uint8_t *region = mmap(NULL, (size_t)pg * 2, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (region == MAP_FAILED) {
		perror("mmap");
		close(fd);
		return 1;
	}
	if (mprotect(region + pg, (size_t)pg, PROT_NONE) != 0) {
		perror("mprotect");
		munmap(region, (size_t)pg * 2);
		close(fd);
		return 1;
	}

	uint8_t *unmapped_ptr = region + pg;
	uint8_t *straddle_ptr = region + pg - 8; /* 8 valid bytes + 8 faulting bytes */
	memset(straddle_ptr, 0xEE, 8);

	/* Advance head/tail near end of ring buffer to also exercise wrap-around EFAULT */
	uint8_t *pad = malloc(cap - 8);
	memset(pad, 0x10, cap - 8);
	if (write(fd, pad, cap - 8) != (ssize_t)(cap - 8) ||
	    read(fd, pad, cap - 8) != (ssize_t)(cap - 8)) {
		fprintf(stderr, "FAIL: could not position ring buffer near wrap boundary\n");
		free(pad);
		munmap(region, (size_t)pg * 2);
		close(fd);
		return 1;
	}
	free(pad);

	const char *safe = "SAFE_DATA_123456"; /* 16 bytes -> wraps across end of ring buffer */
	if (write(fd, safe, 16) != 16) {
		fprintf(stderr, "FAIL: write safe data failed\n");
		goto fail;
	}

	/* Test invalid read pointers */
	void *bad_ptrs[3] = { NULL, unmapped_ptr, straddle_ptr };
	for (int i = 0; i < 3; i++) {
		errno = 0;
		ssize_t nr = read(fd, bad_ptrs[i], 16);
		if (nr != -1 || errno != EFAULT) {
			fprintf(stderr, "FAIL: read(bad_ptr[%d]) returned %zd errno=%d (expected EFAULT)\n",
				i, nr, errno);
			goto fail;
		}
	}

	/* Test invalid write pointers */
	for (int i = 0; i < 3; i++) {
		errno = 0;
		ssize_t nw = write(fd, bad_ptrs[i], 16);
		if (nw != -1 || errno != EFAULT) {
			fprintf(stderr, "FAIL: write(bad_ptr[%d]) returned %zd errno=%d (expected EFAULT)\n",
				i, nw, errno);
			goto fail;
		}
	}

	/* Confirm buffer contents are 100% intact and untouched */
	char verify[32];
	memset(verify, 0, sizeof(verify));
	ssize_t n = read(fd, verify, sizeof(verify));
	if (n != 16 || memcmp(verify, safe, 16) != 0) {
		fprintf(stderr, "FAIL: buffer was modified after EFAULT (n=%zd, got='%.*s')\n",
			n, (int)(n > 0 ? n : 0), verify);
		goto fail;
	}

	/* Buffer must now be empty */
	errno = 0;
	if (read(fd, verify, 1) != -1 || errno != EAGAIN) {
		fprintf(stderr, "FAIL: unexpected extra bytes remained after EFAULT\n");
		goto fail;
	}

	munmap(region, (size_t)pg * 2);
	close(fd);
	printf("PASS: invalid user pointers (NULL, PROT_NONE, page-straddling) return EFAULT with buffer intact\n");
	return 0;

fail:
	munmap(region, (size_t)pg * 2);
	close(fd);
	return 1;
}

/* ---------- TC13: poll() readability, writability, wakeup, and HUP ---------- */

struct poll_thread_arg {
	int fd;
	short events;
	int ret;
	short revents;
	uint64_t elapsed_ms;
};

static void *poll_waiter_fn(void *arg)
{
	struct poll_thread_arg *a = (struct poll_thread_arg *)arg;
	struct pollfd pfd = { .fd = a->fd, .events = a->events, .revents = 0 };
	uint64_t t0 = now_ms();
	a->ret = poll(&pfd, 1, 2000);
	a->elapsed_ms = now_ms() - t0;
	a->revents = pfd.revents;
	return NULL;
}

static int test_tc13_poll(size_t cap)
{
	drain_device(DEV0);
	int wfd = open(DEV0, O_WRONLY);
	int rfd = open(DEV0, O_RDONLY);
	if (wfd < 0 || rfd < 0) {
		perror("open");
		return 1;
	}

	struct pollfd pfd;

	/* 1. Empty + writer open: writable, NOT readable */
	pfd.fd = rfd;
	pfd.events = POLLIN | POLLOUT;
	if (poll(&pfd, 1, 50) != 1 || (pfd.revents & POLLIN) || !(pfd.revents & POLLOUT)) {
		fprintf(stderr, "FAIL: empty state poll revents=0x%x\n", pfd.revents);
		goto fail;
	}

	/* 2. Blocking poll(POLLIN) wakes up when writer writes */
	struct poll_thread_arg pa = { .fd = rfd, .events = POLLIN };
	pthread_t th;
	pthread_create(&th, NULL, poll_waiter_fn, &pa);
	sleep_ms(120);
	if (write(wfd, "POLLDATA", 8) != 8)
		goto fail;
	pthread_join(th, NULL);
	if (pa.ret != 1 || !(pa.revents & POLLIN) || pa.elapsed_ms < 80) {
		fprintf(stderr, "FAIL: blocking poll(POLLIN) ret=%d revents=0x%x elapsed=%" PRIu64 "ms\n",
			pa.ret, pa.revents, pa.elapsed_ms);
		goto fail;
	}

	/* 3. Partial data: BOTH POLLIN and POLLOUT */
	pfd.fd = rfd;
	pfd.events = POLLIN | POLLOUT;
	if (poll(&pfd, 1, 50) != 1 || !(pfd.revents & POLLIN) || !(pfd.revents & POLLOUT)) {
		fprintf(stderr, "FAIL: partial state poll revents=0x%x\n", pfd.revents);
		goto fail;
	}

	/* 4. Full buffer: POLLIN only, NOT POLLOUT */
	uint8_t *fill = malloc(cap - 8);
	memset(fill, 0x5A, cap - 8);
	if (write(wfd, fill, cap - 8) != (ssize_t)(cap - 8)) {
		free(fill);
		goto fail;
	}
	free(fill);

	pfd.fd = wfd;
	pfd.events = POLLIN | POLLOUT;
	if (poll(&pfd, 1, 50) != 1 || !(pfd.revents & POLLIN) || (pfd.revents & POLLOUT)) {
		fprintf(stderr, "FAIL: full state poll revents=0x%x\n", pfd.revents);
		goto fail;
	}

	/* 5. Blocking poll(POLLOUT) wakes up when reader reads */
	struct poll_thread_arg pb = { .fd = wfd, .events = POLLOUT };
	pthread_create(&th, NULL, poll_waiter_fn, &pb);
	sleep_ms(120);
	char tmp[32];
	if (read(rfd, tmp, 32) != 32)
		goto fail;
	pthread_join(th, NULL);
	if (pb.ret != 1 || !(pb.revents & POLLOUT) || pb.elapsed_ms < 80) {
		fprintf(stderr, "FAIL: blocking poll(POLLOUT) ret=%d revents=0x%x elapsed=%" PRIu64 "ms\n",
			pb.ret, pb.revents, pb.elapsed_ms);
		goto fail;
	}

	/* 6. Empty + no writers: POLLHUP */
	close(wfd);
	wfd = -1;
	drain_device(DEV0);
	pfd.fd = rfd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 100) != 1 || !(pfd.revents & POLLHUP)) {
		fprintf(stderr, "FAIL: closed-writers empty poll revents=0x%x (expected POLLHUP)\n",
			pfd.revents);
		goto fail;
	}

	close(rfd);
	printf("PASS: poll() reports POLLIN/POLLOUT/POLLHUP accurately and wakes blocked waiters\n");
	return 0;

fail:
	if (wfd >= 0)
		close(wfd);
	close(rfd);
	return 1;
}

/* ---------- TC15: Multi-threaded Stress Test (4W + 4R, >= 60s) ---------- */

struct seq_tracker {
	pthread_mutex_t lock;
	uint64_t *bits;
	size_t cap_words;
	uint64_t unique_seen;
	uint64_t max_seen;
	uint64_t duplicates;
};

static struct seq_tracker trackers[STRESS_WRITERS];
static uint64_t writer_sent[STRESS_WRITERS];
static atomic_uint_fast64_t stat_total_read = 0;
static atomic_uint_fast64_t stat_partial_read = 0;
static atomic_uint_fast64_t stat_bad_magic = 0;
static atomic_uint_fast64_t stat_bad_wid = 0;
static atomic_uint_fast64_t stat_bad_crc = 0;
static atomic_uint_fast64_t stat_bad_payload = 0;
static atomic_int stress_write_err = 0;
static atomic_int stress_read_err = 0;
static uint64_t stress_end_ms = 0;

static void tracker_init(struct seq_tracker *t)
{
	pthread_mutex_init(&t->lock, NULL);
	t->cap_words = 16384; /* 1,048,576 bits initially */
	t->bits = calloc(t->cap_words, sizeof(uint64_t));
	t->unique_seen = 0;
	t->max_seen = 0;
	t->duplicates = 0;
}

static void tracker_destroy(struct seq_tracker *t)
{
	free(t->bits);
	pthread_mutex_destroy(&t->lock);
}

static void tracker_mark(struct seq_tracker *t, uint64_t seq)
{
	pthread_mutex_lock(&t->lock);
	size_t word = (size_t)(seq >> 6);
	uint64_t mask = 1ULL << (seq & 63U);

	if (word >= t->cap_words) {
		size_t new_cap = t->cap_words;
		while (word >= new_cap)
			new_cap *= 2;
		uint64_t *nb = realloc(t->bits, new_cap * sizeof(uint64_t));
		if (nb) {
			memset(nb + t->cap_words, 0,
			       (new_cap - t->cap_words) * sizeof(uint64_t));
			t->bits = nb;
			t->cap_words = new_cap;
		}
	}

	if (word < t->cap_words) {
		if (t->bits[word] & mask) {
			t->duplicates++;
		} else {
			t->bits[word] |= mask;
			t->unique_seen++;
			if (seq > t->max_seen)
				t->max_seen = seq;
		}
	}
	pthread_mutex_unlock(&t->lock);
}

static void *stress_writer_fn(void *arg)
{
	uint32_t wid = (uint32_t)(uintptr_t)arg;
	int fd = open(DEV0, O_WRONLY);
	if (fd < 0) {
		perror("stress writer open");
		atomic_store(&stress_write_err, 1);
		return NULL;
	}

	struct stress_pkt pkt;
	uint64_t seq = 0;
	while (now_ms() < stress_end_ms) {
		fill_packet(&pkt, wid, seq);
		ssize_t n = write(fd, &pkt, sizeof(pkt));
		if (n == (ssize_t)sizeof(pkt)) {
			seq++;
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			fprintf(stderr, "stress writer %u: unexpected write=%zd errno=%d\n",
				wid, n, errno);
			atomic_store(&stress_write_err, 1);
			break;
		}
	}

	writer_sent[wid] = seq;
	close(fd);
	return NULL;
}

static void *stress_reader_fn(void *arg)
{
	(void)arg;
	int fd = open(DEV0, O_RDONLY);
	if (fd < 0) {
		perror("stress reader open");
		atomic_store(&stress_read_err, 1);
		return NULL;
	}

	struct stress_pkt pkt;
	for (;;) {
		ssize_t n = read(fd, &pkt, sizeof(pkt));
		if (n == 0)
			break; /* EOF */
		if (n < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "stress reader: unexpected read errno=%d\n", errno);
			atomic_store(&stress_read_err, 1);
			break;
		}
		if (n != (ssize_t)sizeof(pkt)) {
			atomic_fetch_add(&stat_partial_read, 1);
			continue;
		}

		atomic_fetch_add(&stat_total_read, 1);
		int v = verify_packet(&pkt, STRESS_WRITERS);
		if (v == 1) {
			atomic_fetch_add(&stat_bad_magic, 1);
		} else if (v == 2) {
			atomic_fetch_add(&stat_bad_wid, 1);
		} else if (v == 3) {
			atomic_fetch_add(&stat_bad_crc, 1);
		} else if (v == 4) {
			atomic_fetch_add(&stat_bad_payload, 1);
		} else {
			tracker_mark(&trackers[pkt.writer_id], pkt.seq);
		}
	}

	close(fd);
	return NULL;
}

static int test_tc15_stress(unsigned int duration_sec)
{
	crc32_init();
	drain_device(DEV0);

	for (int i = 0; i < STRESS_WRITERS; i++) {
		tracker_init(&trackers[i]);
		writer_sent[i] = 0;
	}
	atomic_store(&stat_total_read, 0);
	atomic_store(&stat_partial_read, 0);
	atomic_store(&stat_bad_magic, 0);
	atomic_store(&stat_bad_wid, 0);
	atomic_store(&stat_bad_crc, 0);
	atomic_store(&stat_bad_payload, 0);
	atomic_store(&stress_write_err, 0);
	atomic_store(&stress_read_err, 0);

	/* Keep a sentinel writer open while threads spawn so readers never hit premature EOF */
	int sentinel_wfd = open(DEV0, O_WRONLY);
	if (sentinel_wfd < 0) {
		perror("open sentinel");
		return 1;
	}

	uint64_t t_start = now_ms();
	stress_end_ms = t_start + (uint64_t)duration_sec * 1000ULL;

	pthread_t wthreads[STRESS_WRITERS];
	pthread_t rthreads[STRESS_READERS];

	for (int i = 0; i < STRESS_WRITERS; i++)
		pthread_create(&wthreads[i], NULL, stress_writer_fn, (void *)(uintptr_t)i);
	for (int i = 0; i < STRESS_READERS; i++)
		pthread_create(&rthreads[i], NULL, stress_reader_fn, (void *)(uintptr_t)i);

	for (int i = 0; i < STRESS_WRITERS; i++)
		pthread_join(wthreads[i], NULL);

	/* All writers finished and closed their fds; now close sentinel so readers see EOF */
	close(sentinel_wfd);

	for (int i = 0; i < STRESS_READERS; i++)
		pthread_join(rthreads[i], NULL);

	uint64_t elapsed_ms = now_ms() - t_start;

	uint64_t total_written = 0;
	uint64_t total_duplicates = 0;
	uint64_t total_missing = 0;
	uint64_t total_out_of_range = 0;

	for (int w = 0; w < STRESS_WRITERS; w++) {
		total_written += writer_sent[w];
		total_duplicates += trackers[w].duplicates;

		uint64_t missing_w = 0;
		for (uint64_t s = 0; s < writer_sent[w]; s++) {
			size_t word = (size_t)(s >> 6);
			uint64_t mask = 1ULL << (s & 63U);
			if (word >= trackers[w].cap_words || !(trackers[w].bits[word] & mask))
				missing_w++;
		}
		total_missing += missing_w;

		if (trackers[w].unique_seen > 0 && trackers[w].max_seen >= writer_sent[w])
			total_out_of_range++;

		printf("  Writer %d: sent=%" PRIu64 " unique_read=%" PRIu64
		       " dup=%" PRIu64 " missing=%" PRIu64 "\n",
		       w, writer_sent[w], trackers[w].unique_seen,
		       trackers[w].duplicates, missing_w);
	}

	uint64_t total_read = atomic_load(&stat_total_read);
	uint64_t partial = atomic_load(&stat_partial_read);
	uint64_t bad_magic = atomic_load(&stat_bad_magic);
	uint64_t bad_wid = atomic_load(&stat_bad_wid);
	uint64_t bad_crc = atomic_load(&stat_bad_crc);
	uint64_t bad_payload = atomic_load(&stat_bad_payload);
	double secs = (double)elapsed_ms / 1000.0;
	double mb = (double)(total_read * PKT_SIZE) / (1024.0 * 1024.0);

	printf("  Summary (%.2fs, %dW/%dR): written=%" PRIu64 " pkts, read=%" PRIu64
	       " pkts (%.2f MB, %.2f MB/s)\n",
	       secs, STRESS_WRITERS, STRESS_READERS, total_written, total_read,
	       mb, secs > 0 ? mb / secs : 0.0);
	printf("  Errors: partial=%" PRIu64 " bad_magic=%" PRIu64 " bad_wid=%" PRIu64
	       " bad_crc=%" PRIu64 " bad_payload=%" PRIu64 " dup=%" PRIu64
	       " missing=%" PRIu64 " oor=%" PRIu64 " werr=%d rerr=%d\n",
	       partial, bad_magic, bad_wid, bad_crc, bad_payload,
	       total_duplicates, total_missing, total_out_of_range,
	       atomic_load(&stress_write_err), atomic_load(&stress_read_err));

	for (int i = 0; i < STRESS_WRITERS; i++)
		tracker_destroy(&trackers[i]);

	if (total_written == 0 || total_read != total_written ||
	    partial || bad_magic || bad_wid || bad_crc || bad_payload ||
	    total_duplicates || total_missing || total_out_of_range ||
	    atomic_load(&stress_write_err) || atomic_load(&stress_read_err)) {
		fprintf(stderr, "FAIL: stress test detected data integrity violation\n");
		return 1;
	}

	printf("PASS: 4W/4R stress test passed %.2fs with 0 lost, 0 duplicated, 0 corrupted packets\n",
	       secs);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "Usage: %s <tc02_isolation|tc02_capacity <N>|tc03|tc04 <cap>|tc05|tc06|tc07 <cap>|tc08 <cap>|tc09 <cap>|tc10 <cap>|tc11 <cap>|tc12 <cap>|tc13 <cap>|tc15 <sec>>\n",
			argv[0]);
		return 2;
	}

	const char *cmd = argv[1];
	size_t cap = (argc >= 3) ? (size_t)strtoull(argv[2], NULL, 10) : 4096;

	if (strcmp(cmd, "tc02_isolation") == 0)
		return test_tc02_isolation();
	if (strcmp(cmd, "tc02_capacity") == 0)
		return test_tc02_capacity(cap);
	if (strcmp(cmd, "tc03") == 0)
		return test_tc03_lseek();
	if (strcmp(cmd, "tc04") == 0)
		return test_tc04_fifo_wrap(cap);
	if (strcmp(cmd, "tc05") == 0)
		return test_tc05_read_blocks();
	if (strcmp(cmd, "tc06") == 0)
		return test_tc06_read_eof();
	if (strcmp(cmd, "tc07") == 0)
		return test_tc07_write_partial(cap);
	if (strcmp(cmd, "tc08") == 0)
		return test_tc08_write_blocks(cap);
	if (strcmp(cmd, "tc09") == 0)
		return test_tc09_atomic_write64(cap);
	if (strcmp(cmd, "tc10") == 0)
		return test_tc10_nonblock(cap);
	if (strcmp(cmd, "tc11") == 0)
		return test_tc11_signal_eintr(cap);
	if (strcmp(cmd, "tc12") == 0)
		return test_tc12_efault(cap);
	if (strcmp(cmd, "tc13") == 0)
		return test_tc13_poll(cap);
	if (strcmp(cmd, "tc15") == 0) {
		unsigned int secs = (argc >= 3) ? (unsigned int)strtoul(argv[2], NULL, 10) : 62;
		return test_tc15_stress(secs);
	}

	fprintf(stderr, "Unknown test: %s\n", cmd);
	return 2;
}
