#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

#define NUM_WRITERS    4
#define NUM_READERS    4
#define FRAME_MAGIC    0x53425050U
#define MAX_VALID_SEQ  100000000ULL

struct sb_frame {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t  payload[44];
	uint32_t crc;
};

_Static_assert(sizeof(struct sb_frame) == 64, "sb_frame must be exactly 64 bytes");

static uint32_t crc_table[256];

static void crc32_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
		crc_table[i] = c;
	}
}

static uint32_t crc32_calc(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t c = 0xFFFFFFFFU;
	for (size_t i = 0; i < len; i++)
		c = crc_table[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
	return c ^ 0xFFFFFFFFU;
}

static uint8_t expected_payload_byte(uint32_t wid, uint64_t seq, size_t idx)
{
	return (uint8_t)(((wid * 37U) + (uint32_t)(seq * 13U) + (uint32_t)(idx * 7U) + 0x5AU) & 0xFFU);
}

struct writer_tracker {
	pthread_mutex_t mtx;
	uint8_t *bits;
	size_t cap_bits;
	uint64_t sent_frames;
	uint64_t recv_frames;
	uint64_t dup_frames;
};

static struct writer_tracker trackers[NUM_WRITERS];
static atomic_int stop_flag = 0;
static atomic_ullong corrupt_frames = 0;
static atomic_ullong partial_reads = 0;
static atomic_ullong write_errors = 0;
static atomic_ullong read_errors = 0;
static atomic_ullong dev1_errors = 0;
static atomic_ullong dev1_frames = 0;

static void tracker_init(struct writer_tracker *t)
{
	pthread_mutex_init(&t->mtx, NULL);
	t->cap_bits = 1024U * 1024U;
	t->bits = calloc(t->cap_bits / 8, 1);
	t->sent_frames = 0;
	t->recv_frames = 0;
	t->dup_frames = 0;
}

static void tracker_destroy(struct writer_tracker *t)
{
	free(t->bits);
	t->bits = NULL;
	pthread_mutex_destroy(&t->mtx);
}

static void tracker_mark_seen(uint32_t wid, uint64_t seq)
{
	struct writer_tracker *t = &trackers[wid];

	if (seq >= MAX_VALID_SEQ) {
		atomic_fetch_add(&corrupt_frames, 1);
		return;
	}
	pthread_mutex_lock(&t->mtx);
	if (seq >= t->cap_bits) {
		size_t new_cap = t->cap_bits;
		while (seq >= new_cap)
			new_cap *= 2;
		uint8_t *nb = realloc(t->bits, new_cap / 8);
		if (!nb) {
			pthread_mutex_unlock(&t->mtx);
			atomic_fetch_add(&read_errors, 1);
			return;
		}
		memset(nb + (t->cap_bits / 8), 0, (new_cap - t->cap_bits) / 8);
		t->bits = nb;
		t->cap_bits = new_cap;
	}
	size_t byte_idx = (size_t)(seq >> 3);
	uint8_t mask = (uint8_t)(1U << (seq & 7U));
	if (t->bits[byte_idx] & mask)
		t->dup_frames++;
	else {
		t->bits[byte_idx] |= mask;
		t->recv_frames++;
	}
	pthread_mutex_unlock(&t->mtx);
}

struct worker_arg {
	int id;
	int fd;
};

static void *writer_thread(void *arg)
{
	struct worker_arg *a = arg;
	struct sb_frame f;
	uint64_t seq = 0;

	while (!atomic_load(&stop_flag)) {
		f.magic = FRAME_MAGIC;
		f.writer_id = (uint32_t)a->id;
		f.seq = seq;
		for (size_t i = 0; i < sizeof(f.payload); i++)
			f.payload[i] = expected_payload_byte(f.writer_id, seq, i);
		f.crc = crc32_calc(&f, sizeof(f) - sizeof(f.crc));

		ssize_t w = write(a->fd, &f, sizeof(f));
		if (w != (ssize_t)sizeof(f)) {
			if (w < 0 && errno == EINTR)
				continue;
			atomic_fetch_add(&write_errors, 1);
			break;
		}
		seq++;
	}
	trackers[a->id].sent_frames = seq;
	close(a->fd);
	return NULL;
}

static void *reader_thread(void *arg)
{
	struct worker_arg *a = arg;
	struct sb_frame f;

	for (;;) {
		ssize_t r = read(a->fd, &f, sizeof(f));
		if (r == 0)
			break;
		if (r < 0) {
			if (errno == EINTR)
				continue;
			atomic_fetch_add(&read_errors, 1);
			break;
		}
		if (r != (ssize_t)sizeof(f)) {
			atomic_fetch_add(&partial_reads, 1);
			continue;
		}
		uint32_t calc_crc = crc32_calc(&f, sizeof(f) - sizeof(f.crc));
		if (f.magic != FRAME_MAGIC || f.writer_id >= NUM_WRITERS || f.crc != calc_crc) {
			atomic_fetch_add(&corrupt_frames, 1);
			continue;
		}
		int payload_ok = 1;
		for (size_t i = 0; i < sizeof(f.payload); i++) {
			if (f.payload[i] != expected_payload_byte(f.writer_id, f.seq, i)) {
				payload_ok = 0;
				break;
			}
		}
		if (!payload_ok) {
			atomic_fetch_add(&corrupt_frames, 1);
			continue;
		}
		tracker_mark_seen(f.writer_id, f.seq);
	}
	close(a->fd);
	return NULL;
}

static void *dev1_writer_fn(void *arg)
{
	int fd = *(int *)arg;
	struct sb_frame f;
	uint64_t seq = 0;

	while (!atomic_load(&stop_flag)) {
		f.magic = FRAME_MAGIC;
		f.writer_id = 99;
		f.seq = seq;
		for (size_t i = 0; i < sizeof(f.payload); i++)
			f.payload[i] = expected_payload_byte(99, seq, i);
		f.crc = crc32_calc(&f, sizeof(f) - sizeof(f.crc));

		ssize_t w = write(fd, &f, sizeof(f));
		if (w != (ssize_t)sizeof(f)) {
			atomic_fetch_add(&dev1_errors, 1);
			break;
		}
		seq++;
		usleep(2000);
	}
	close(fd);
	return NULL;
}

static void *dev1_reader_fn(void *arg)
{
	int fd = *(int *)arg;
	struct sb_frame f;
	uint64_t expected_seq = 0;

	for (;;) {
		ssize_t r = read(fd, &f, sizeof(f));
		if (r == 0)
			break;
		if (r != (ssize_t)sizeof(f)) {
			atomic_fetch_add(&dev1_errors, 1);
			continue;
		}
		uint32_t c = crc32_calc(&f, sizeof(f) - sizeof(f.crc));
		if (f.magic != FRAME_MAGIC || f.writer_id != 99 || f.seq != expected_seq || f.crc != c)
			atomic_fetch_add(&dev1_errors, 1);
		expected_seq++;
		atomic_fetch_add(&dev1_frames, 1);
	}
	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	int duration_sec = 60;
	if (argc >= 2) {
		duration_sec = atoi(argv[1]);
		if (duration_sec <= 0)
			duration_sec = 60;
	}

	crc32_init();
	for (int i = 0; i < NUM_WRITERS; i++)
		tracker_init(&trackers[i]);

	pthread_t w_th[NUM_WRITERS], r_th[NUM_READERS], d1_w, d1_r;
	struct worker_arg w_args[NUM_WRITERS], r_args[NUM_READERS];

	for (int i = 0; i < NUM_WRITERS; i++) {
		w_args[i].id = i;
		w_args[i].fd = open("/dev/sbpipe0", O_WRONLY);
		if (w_args[i].fd < 0) { perror("open sbpipe0 writer"); return 1; }
	}
	for (int i = 0; i < NUM_READERS; i++) {
		r_args[i].id = i;
		r_args[i].fd = open("/dev/sbpipe0", O_RDONLY);
		if (r_args[i].fd < 0) { perror("open sbpipe0 reader"); return 1; }
	}
	int fd1_w = open("/dev/sbpipe1", O_WRONLY);
	int fd1_r = open("/dev/sbpipe1", O_RDONLY);
	if (fd1_w < 0 || fd1_r < 0) { perror("open sbpipe1"); return 1; }

	printf("[TC15] Starting stress test: %d writers + %d readers on /dev/sbpipe0 (+1 pair on /dev/sbpipe1) for %ds...\n",
	       NUM_WRITERS, NUM_READERS, duration_sec);
	fflush(stdout);

	for (int i = 0; i < NUM_READERS; i++)
		pthread_create(&r_th[i], NULL, reader_thread, &r_args[i]);
	for (int i = 0; i < NUM_WRITERS; i++)
		pthread_create(&w_th[i], NULL, writer_thread, &w_args[i]);
	pthread_create(&d1_r, NULL, dev1_reader_fn, &fd1_r);
	pthread_create(&d1_w, NULL, dev1_writer_fn, &fd1_w);

	for (int elapsed = 0; elapsed < duration_sec; ) {
		int step = (duration_sec - elapsed >= 10) ? 10 : (duration_sec - elapsed);
		sleep((unsigned int)step);
		elapsed += step;
		printf("[TC15] Progress: %d/%ds...\n", elapsed, duration_sec);
		fflush(stdout);
	}

	atomic_store(&stop_flag, 1);

	for (int i = 0; i < NUM_WRITERS; i++)
		pthread_join(w_th[i], NULL);
	for (int i = 0; i < NUM_READERS; i++)
		pthread_join(r_th[i], NULL);
	pthread_join(d1_w, NULL);
	pthread_join(d1_r, NULL);

	uint64_t total_sent = 0, total_recv = 0, total_dup = 0, total_missing = 0, total_extra = 0;

	for (int w = 0; w < NUM_WRITERS; w++) {
		struct writer_tracker *t = &trackers[w];
		uint64_t missing = 0;

		for (uint64_t s = 0; s < t->sent_frames; s++) {
			if (s >= t->cap_bits || !(t->bits[s >> 3] & (1U << (s & 7U))))
				missing++;
		}
		if (t->recv_frames > t->sent_frames)
			total_extra += (t->recv_frames - t->sent_frames);

		printf("  Writer %d: sent=%llu frames (%llu B), recv=%llu, missing=%llu, dup=%llu\n",
		       w, (unsigned long long)t->sent_frames,
		       (unsigned long long)(t->sent_frames * 64ULL),
		       (unsigned long long)t->recv_frames,
		       (unsigned long long)missing,
		       (unsigned long long)t->dup_frames);

		total_sent += t->sent_frames;
		total_recv += t->recv_frames;
		total_dup += t->dup_frames;
		total_missing += missing;
		tracker_destroy(t);
	}

	unsigned long long corrupt = atomic_load(&corrupt_frames);
	unsigned long long partial = atomic_load(&partial_reads);
	unsigned long long werr = atomic_load(&write_errors);
	unsigned long long rerr = atomic_load(&read_errors);
	unsigned long long d1err = atomic_load(&dev1_errors);
	unsigned long long d1cnt = atomic_load(&dev1_frames);

	printf("  Total sbpipe0: sent=%llu frames (%llu B), recv=%llu, missing=%llu, dup=%llu, corrupt=%llu, partial=%llu, werr=%llu, rerr=%llu\n",
	       (unsigned long long)total_sent, (unsigned long long)(total_sent * 64ULL),
	       (unsigned long long)total_recv, (unsigned long long)total_missing,
	       (unsigned long long)total_dup, corrupt, partial, werr, rerr);
	printf("  Parallel sbpipe1: verified=%llu frames, errors=%llu\n", d1cnt, d1err);

	int ok = (total_sent > 0 && total_sent == total_recv &&
		  total_missing == 0 && total_dup == 0 && total_extra == 0 &&
		  corrupt == 0 && partial == 0 && werr == 0 && rerr == 0 &&
		  d1cnt > 0 && d1err == 0);

	if (ok) {
		printf("[TC15] PASS - 60s multi-threaded stress test: 0 lost, 0 duplicated, 0 corrupted/interleaved bytes\n");
		return 0;
	}
	printf("[TC15] FAIL - Data integrity violation detected in stress test\n");
	return 1;
}