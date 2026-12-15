#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>

static int total_passed = 0;
static int total_failed = 0;

static void report_tc(const char *id, const char *desc, int ok, const char *detail)
{
	if (ok) {
		printf("[%s] PASS - %s (%s)\n", id, desc, detail);
		total_passed++;
	} else {
		printf("[%s] FAIL - %s (%s)\n", id, desc, detail);
		total_failed++;
	}
	fflush(stdout);
}

static long elapsed_ms(struct timespec a, struct timespec b)
{
	return (b.tv_sec - a.tv_sec) * 1000L + (b.tv_nsec - a.tv_nsec) / 1000000L;
}

static void sigusr1_handler(int sig)
{
	(void)sig;
}

static ssize_t read_exact(int fd, char *buf, size_t n)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(fd, buf + got, n - got);
		if (r <= 0)
			return r;
		got += (size_t)r;
	}
	return (ssize_t)got;
}

static void drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	char tmp[256];
	if (fd < 0)
		return;
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

/* TC02: stream_open() -> lseek() phai tra ve ESPIPE */
static void run_tc02_espipe(void)
{
	int fd0 = open("/dev/sbpipe0", O_RDONLY);
	int fd1 = open("/dev/sbpipe1", O_RDONLY);
	int ok = 0;
	char msg[128] = {0};

	if (fd0 >= 0 && fd1 >= 0) {
		errno = 0;
		off_t r0 = lseek(fd0, 0, SEEK_SET);
		int e0 = errno;
		errno = 0;
		off_t r1 = lseek(fd1, 0, SEEK_CUR);
		int e1 = errno;

		ok = (r0 == (off_t)-1 && e0 == ESPIPE && r1 == (off_t)-1 && e1 == ESPIPE);
		snprintf(msg, sizeof(msg), "sbpipe0: err=%d, sbpipe1: err=%d", e0, e1);
	} else {
		snprintf(msg, sizeof(msg), "open failed: errno=%d", errno);
	}
	if (fd0 >= 0) close(fd0);
	if (fd1 >= 0) close(fd1);
	report_tc("TC02", "stream_open() / lseek() returns ESPIPE", ok, msg);
}

/* TC03: Doc lap trang thai giua /dev/sbpipe0 va /dev/sbpipe1 */
static void run_tc03_independence(void)
{
	int fd0 = open("/dev/sbpipe0", O_RDWR);
	int fd1 = open("/dev/sbpipe1", O_RDWR);
	char b0[32] = {0}, b1[32] = {0};
	int ok = 0;
	char msg[128] = {0};

	if (fd0 >= 0 && fd1 >= 0) {
		ssize_t w0 = write(fd0, "DEV0_DATA", 9);
		ssize_t w1 = write(fd1, "DEV1_OTHER_123", 14);
		ssize_t r0 = read(fd0, b0, sizeof(b0));
		ssize_t r1 = read(fd1, b1, sizeof(b1));
		ok = (w0 == 9 && w1 == 14 && r0 == 9 && r1 == 14 &&
		      memcmp(b0, "DEV0_DATA", 9) == 0 &&
		      memcmp(b1, "DEV1_OTHER_123", 14) == 0);
		snprintf(msg, sizeof(msg), "r0=%zd, r1=%zd", r0, r1);
	}
	if (fd0 >= 0) close(fd0);
	if (fd1 >= 0) close(fd1);
	report_tc("TC03", "Two devices have independent buffers and states", ok, msg);
}

/* TC04: read() co du lieu -> FIFO + xoa khoi buffer + wrap-around (capacity=64) */
static void run_tc04_fifo_wrap(void)
{
	int fd = open("/dev/sbpipe0", O_RDWR);
	char w1[50], w2[50], r1[40], r2[60], exp[60];
	int ok = 0;
	char msg[128] = {0};

	for (int i = 0; i < 50; i++) {
		w1[i] = (char)('A' + (i % 26));
		w2[i] = (char)('a' + (i % 26));
	}

	if (fd >= 0) {
		ssize_t a = write(fd, w1, 50);
		ssize_t b = read(fd, r1, 40);
		ssize_t c = write(fd, w2, 50); /* wrap around 64B boundary */
		ssize_t d = read_exact(fd, r2, 60);
		memcpy(exp, w1 + 40, 10);
		memcpy(exp + 10, w2, 50);

		ok = (a == 50 && b == 40 && c == 50 && d == 60 &&
		      memcmp(r1, w1, 40) == 0 && memcmp(r2, exp, 60) == 0);
		snprintf(msg, sizeof(msg), "a=%zd b=%zd c=%zd d=%zd", a, b, c, d);
		close(fd);
	}
	drain_device("/dev/sbpipe0");
	report_tc("TC04", "read() returns oldest bytes first, removes them, handles wrap-around", ok, msg);
}

struct delayed_arg {
	int fd;
	int delay_ms;
};

static void *delayed_write_close_fn(void *arg)
{
	struct delayed_arg *a = arg;
	usleep((useconds_t)a->delay_ms * 1000);
	if (write(a->fd, "WAKE_MSG", 8) != 8)
		perror("delayed_write");
	usleep((useconds_t)a->delay_ms * 1000);
	close(a->fd);
	return NULL;
}

/* TC05 & TC06: read() ngu khi rong + con writer, thuc day khi co data; tra EOF khi dong writer */
static void run_tc05_tc06_read_sleep_eof(void)
{
	int fd_r = open("/dev/sbpipe0", O_RDONLY);
	int fd_w = open("/dev/sbpipe0", O_WRONLY);
	struct delayed_arg arg = { .fd = fd_w, .delay_ms = 200 };
	pthread_t th;
	struct timespec t0, t1, t2;
	char buf[32] = {0};
	ssize_t n1 = -1, n2 = -1;
	long dt1 = 0, dt2 = 0;
	char msg5[128], msg6[128];

	if (fd_r >= 0 && fd_w >= 0) {
		pthread_create(&th, NULL, delayed_write_close_fn, &arg);
		clock_gettime(CLOCK_MONOTONIC, &t0);
		n1 = read(fd_r, buf, sizeof(buf));
		clock_gettime(CLOCK_MONOTONIC, &t1);
		n2 = read(fd_r, buf, sizeof(buf));
		clock_gettime(CLOCK_MONOTONIC, &t2);
		pthread_join(th, NULL);
		dt1 = elapsed_ms(t0, t1);
		dt2 = elapsed_ms(t1, t2);
	}
	if (fd_r >= 0) close(fd_r);

	snprintf(msg5, sizeof(msg5), "n1=%zd, woke after %ldms", n1, dt1);
	report_tc("TC05", "read() blocks when empty with active writer and wakes on write",
		  (n1 == 8 && memcmp(buf, "WAKE_MSG", 8) == 0 && dt1 >= 150), msg5);

	snprintf(msg6, sizeof(msg6), "n2=%zd (EOF), woke after %ldms", n2, dt2);
	report_tc("TC06", "read() returns 0 (EOF) when empty and last writer closes",
		  (n2 == 0 && dt2 >= 150), msg6);
}

/* TC07: write() con cho trong -> luu toi da so byte co the (partial write khi len > 64) */
static void run_tc07_write_partial(void)
{
	int fd = open("/dev/sbpipe0", O_RDWR);
	char w1[20], w2[100], r[64];
	int ok = 0;
	char msg[128] = {0};

	memset(w1, '1', sizeof(w1));
	memset(w2, '2', sizeof(w2));

	if (fd >= 0) {
		ssize_t a = write(fd, w1, 20);  /* 44 bytes free */
		ssize_t b = write(fd, w2, 100); /* >64B -> partial write 44 bytes */
		ssize_t c = read_exact(fd, r, 64);
		ok = (a == 20 && b == 44 && c == 64 &&
		      memcmp(r, w1, 20) == 0 && memcmp(r + 20, w2, 44) == 0);
		snprintf(msg, sizeof(msg), "first=%zd, partial=%zd, read=%zd", a, b, c);
		close(fd);
	}
	drain_device("/dev/sbpipe0");
	report_tc("TC07", "write() stores maximum available bytes when free space < len (>64B)", ok, msg);
}

static void *delayed_read_fn(void *arg)
{
	struct delayed_arg *a = arg;
	char tmp[24];
	usleep((useconds_t)a->delay_ms * 1000);
	if (read(a->fd, tmp, sizeof(tmp)) != (ssize_t)sizeof(tmp))
		perror("delayed_read");
	return NULL;
}

/* TC08: write() ngu khi buffer day va thuc day khi reader giai phong cho */
static void run_tc08_write_full_sleep(void)
{
	int fd_r = open("/dev/sbpipe0", O_RDONLY);
	int fd_w = open("/dev/sbpipe0", O_WRONLY);
	struct delayed_arg arg = { .fd = fd_r, .delay_ms = 200 };
	pthread_t th;
	struct timespec t0, t1;
	char fill[64], drain[64];
	ssize_t n = -1, rem = -1;
	long dt = 0;
	char msg[128] = {0};

	memset(fill, 'F', sizeof(fill));
	if (fd_r >= 0 && fd_w >= 0) {
		ssize_t f = write(fd_w, fill, 64);
		pthread_create(&th, NULL, delayed_read_fn, &arg);
		clock_gettime(CLOCK_MONOTONIC, &t0);
		n = write(fd_w, "0123456789", 10);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		pthread_join(th, NULL);
		dt = elapsed_ms(t0, t1);
		rem = read_exact(fd_r, drain, 50);
		snprintf(msg, sizeof(msg), "fill=%zd, woke after %ldms, n=%zd, rem=%zd", f, dt, n, rem);
	}
	if (fd_r >= 0) close(fd_r);
	if (fd_w >= 0) close(fd_w);
	drain_device("/dev/sbpipe0");

	report_tc("TC08", "write() blocks when buffer is full and wakes when reader drains",
		  (n == 10 && dt >= 150 && rem == 50 && memcmp(drain + 40, "0123456789", 10) == 0), msg);
}

/* TC09: write() toi da 64 byte luon nguyen tu, khong bao gio xen ke */
struct atomic_arg {
	int tid;
	int fd;
	int frames;
};

static void *atomic_writer_fn(void *arg)
{
	struct atomic_arg *a = arg;
	char frame[64];
	memset(frame, 'A' + a->tid, sizeof(frame));
	for (int i = 0; i < a->frames; i++) {
		if (write(a->fd, frame, sizeof(frame)) != (ssize_t)sizeof(frame)) {
			close(a->fd);
			return (void *)1;
		}
	}
	close(a->fd);
	return NULL;
}

static void run_tc09_atomic_64(void)
{
	int fd_r = open("/dev/sbpipe0", O_RDONLY);
	pthread_t th[4];
	struct atomic_arg args[4];
	int counts[4] = {0, 0, 0, 0};
	const int nframes = 250;
	char buf[64];
	int ok = 1;
	char msg[128] = "4 writers x 250 x 64B = 64000B, 0 interleaved";

	if (fd_r < 0) {
		report_tc("TC09", "Atomic <=64B writes never interleave", 0, "open failed");
		return;
	}

	for (int i = 0; i < 4; i++) {
		args[i].tid = i;
		args[i].frames = nframes;
		args[i].fd = open("/dev/sbpipe0", O_WRONLY);
		if (args[i].fd < 0)
			ok = 0;
	}

	if (ok) {
		for (int i = 0; i < 4; i++)
			pthread_create(&th[i], NULL, atomic_writer_fn, &args[i]);

		for (int k = 0; k < 4 * nframes; k++) {
			if (read_exact(fd_r, buf, 19) != 19 || read_exact(fd_r, buf + 19, 45) != 45) {
				snprintf(msg, sizeof(msg), "premature EOF at frame %d", k);
				ok = 0;
				break;
			}
			int id = buf[0] - 'A';
			if (id < 0 || id >= 4) {
				snprintf(msg, sizeof(msg), "bad tag %d", buf[0]);
				ok = 0;
				break;
			}
			for (int j = 1; j < 64; j++) {
				if (buf[j] != buf[0]) {
					snprintf(msg, sizeof(msg), "interleaved at frame %d byte %d", k, j);
					ok = 0;
					break;
				}
			}
			if (!ok)
				break;
			counts[id]++;
		}
		if (!ok) {
			while (read(fd_r, buf, sizeof(buf)) > 0)
				;
		}
		for (int i = 0; i < 4; i++) {
			void *ret = NULL;
			pthread_join(th[i], &ret);
			if (ret != NULL || counts[i] != nframes)
				ok = 0;
		}
	}
	close(fd_r);
	drain_device("/dev/sbpipe0");
	report_tc("TC09", "Atomic <=64B writes never interleave across concurrent writers", ok, msg);
}

/* TC10: O_NONBLOCK tra ve -EAGAIN */
static void run_tc10_nonblock(void)
{
	int fd_r = open("/dev/sbpipe0", O_RDONLY | O_NONBLOCK);
	int fd_w = open("/dev/sbpipe0", O_WRONLY | O_NONBLOCK);
	char buf[64];
	int ok = 0;
	char msg[128] = {0};

	memset(buf, 'N', sizeof(buf));
	if (fd_r >= 0 && fd_w >= 0) {
		errno = 0; ssize_t r1 = read(fd_r, buf, 10); int e1 = errno;
		ssize_t w1 = write(fd_w, buf, 40);
		errno = 0; ssize_t w2 = write(fd_w, buf, 32); int e2 = errno;
		ssize_t w3 = write(fd_w, buf, 24);
		errno = 0; ssize_t w4 = write(fd_w, "Z", 1); int e4 = errno;
		ssize_t r2 = read_exact(fd_r, buf, 64);
		close(fd_w); fd_w = -1;
		ssize_t r3 = read(fd_r, buf, 10);

		ok = (r1 == -1 && e1 == EAGAIN && w1 == 40 &&
		      w2 == -1 && e2 == EAGAIN && w3 == 24 &&
		      w4 == -1 && e4 == EAGAIN && r2 == 64 && r3 == 0);
		snprintf(msg, sizeof(msg), "e_read=%d, e_atomic=%d, e_full=%d, eof=%zd", e1, e2, e4, r3);
	}
	if (fd_r >= 0) close(fd_r);
	if (fd_w >= 0) close(fd_w);
	report_tc("TC10", "O_NONBLOCK returns -EAGAIN instead of sleeping (and 0 on EOF)", ok, msg);
}

/* TC11: Signal ngat read() va write() dang ngu -> -ERESTARTSYS (EINTR) */
struct sig_arg {
	int fd;
	int is_write;
	ssize_t ret;
	int err;
};

static void *sleep_io_fn(void *arg)
{
	struct sig_arg *a = arg;
	char buf[16] = "0123456789abcdef";
	errno = 0;
	a->ret = a->is_write ? write(a->fd, buf, 10) : read(a->fd, buf, 10);
	a->err = errno;
	return NULL;
}

static void run_tc11_signal(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sigusr1_handler;
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);

	int fd_r = open("/dev/sbpipe0", O_RDONLY);
	int fd_w = open("/dev/sbpipe0", O_WRONLY);
	struct sig_arg a = { .fd = fd_r, .is_write = 0 };
	struct sig_arg b = { .fd = fd_w, .is_write = 1 };
	pthread_t th;
	char fill[64];
	char msg[128] = {0};

	memset(fill, 'S', sizeof(fill));
	if (fd_r >= 0 && fd_w >= 0) {
		pthread_create(&th, NULL, sleep_io_fn, &a);
		usleep(100000);
		pthread_kill(th, SIGUSR1);
		pthread_join(th, NULL);

		if (write(fd_w, fill, 64) == 64) {
			pthread_create(&th, NULL, sleep_io_fn, &b);
			usleep(100000);
			pthread_kill(th, SIGUSR1);
			pthread_join(th, NULL);
			read_exact(fd_r, fill, 64);
		}
	}
	if (fd_r >= 0) close(fd_r);
	if (fd_w >= 0) close(fd_w);
	drain_device("/dev/sbpipe0");

	snprintf(msg, sizeof(msg), "read(ret=%zd,err=%d), write(ret=%zd,err=%d)",
		 a.ret, a.err, b.ret, b.err);
	report_tc("TC11", "Signal interrupts sleeping read() and write() (-ERESTARTSYS -> EINTR)",
		  (a.ret == -1 && a.err == EINTR && b.ret == -1 && b.err == EINTR), msg);
}

/* TC12: Con tro user khong hop le -> -EFAULT, buffer khong thay doi */
static void run_tc12_efault(void)
{
	void *bad = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int fd = open("/dev/sbpipe0", O_RDWR);
	char buf[32] = {0};
	int ok = 0;
	char msg[128] = {0};

	if (bad != MAP_FAILED && fd >= 0) {
		ssize_t w0 = write(fd, "KEEP_INTACT!", 12);
		errno = 0; ssize_t bw = write(fd, bad, 10); int ew = errno;
		errno = 0; ssize_t br = read(fd, bad, 10);  int er = errno;
		ssize_t r0 = read(fd, buf, sizeof(buf));
		ok = (w0 == 12 && bw == -1 && ew == EFAULT &&
		      br == -1 && er == EFAULT && r0 == 12 &&
		      memcmp(buf, "KEEP_INTACT!", 12) == 0);
		snprintf(msg, sizeof(msg), "ew=%d, er=%d, preserved=%zdB", ew, er, r0);
	}
	if (bad != MAP_FAILED) munmap(bad, 4096);
	if (fd >= 0) close(fd);
	drain_device("/dev/sbpipe0");
	report_tc("TC12", "Invalid user pointer returns -EFAULT and leaves buffer unchanged", ok, msg);
}

/* TC13: poll() o ca 4 trang thai + ngu cho va duoc danh thuc */
static void *poll_waker_write(void *arg)
{
	int fd = *(int *)arg;
	usleep(150000);
	if (write(fd, "POLL", 4) != 4)
		perror("poll_waker_write");
	return NULL;
}

static void *poll_waker_read(void *arg)
{
	int fd = *(int *)arg;
	char tmp[16];
	usleep(150000);
	if (read(fd, tmp, sizeof(tmp)) != (ssize_t)sizeof(tmp))
		perror("poll_waker_read");
	return NULL;
}

static void run_tc13_poll(void)
{
	int fd_r = open("/dev/sbpipe0", O_RDONLY);
	int fd_w = open("/dev/sbpipe0", O_WRONLY);
	struct pollfd pfd;
	pthread_t th;
	char buf[64];
	int ok = 0;
	char msg[128] = {0};

	memset(buf, 'P', sizeof(buf));
	if (fd_r >= 0 && fd_w >= 0) {
		pfd.fd = fd_r; pfd.events = POLLIN | POLLOUT; pfd.revents = 0;
		int c1 = (poll(&pfd, 1, 0) == 1 && !(pfd.revents & POLLIN) && (pfd.revents & POLLOUT));

		pthread_create(&th, NULL, poll_waker_write, &fd_w);
		pfd.events = POLLIN; pfd.revents = 0;
		int c2 = (poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN));
		pthread_join(th, NULL);

		pfd.events = POLLIN | POLLOUT; pfd.revents = 0;
		int c3 = (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) && (pfd.revents & POLLOUT));

		ssize_t wf = write(fd_w, buf, 60);
		pfd.events = POLLIN | POLLOUT; pfd.revents = 0;
		int c4 = (wf == 60 && poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) && !(pfd.revents & POLLOUT));

		pthread_create(&th, NULL, poll_waker_read, &fd_r);
		pfd.fd = fd_w; pfd.events = POLLOUT; pfd.revents = 0;
		int c5 = (poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLOUT));
		pthread_join(th, NULL);

		ssize_t dr = read_exact(fd_r, buf, 48);
		close(fd_w); fd_w = -1;
		pfd.fd = fd_r; pfd.events = POLLIN; pfd.revents = 0;
		int c6 = (dr == 48 && poll(&pfd, 1, 100) == 1 && (pfd.revents & POLLHUP));

		ok = c1 && c2 && c3 && c4 && c5 && c6;
		snprintf(msg, sizeof(msg), "states=%d%d%d%d%d%d", c1, c2, c3, c4, c5, c6);
	}
	if (fd_r >= 0) close(fd_r);
	if (fd_w >= 0) close(fd_w);
	report_tc("TC13", "poll() reports POLLIN/POLLOUT/POLLHUP and wakes blocking pollers", ok, msg);
}

int main(void)
{
	run_tc02_espipe();
	run_tc03_independence();
	run_tc04_fifo_wrap();
	run_tc05_tc06_read_sleep_eof();
	run_tc07_write_partial();
	run_tc08_write_full_sleep();
	run_tc09_atomic_64();
	run_tc10_nonblock();
	run_tc11_signal();
	run_tc12_efault();
	run_tc13_poll();

	printf("--- Functional Suite Summary: %d passed, %d failed ---\n",
	       total_passed, total_failed);
	return (total_failed == 0) ? 0 : 1;
}