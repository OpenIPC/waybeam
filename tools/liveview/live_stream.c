/* live_stream.c — H.265 frames to one browser over HTTP: see live_stream.h. */

#include "live_stream.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* About two seconds of frames.  A viewer that falls further behind loses
 * what is queued and resumes at the next keyframe. */
#define LIVE_Q_FRAMES    64
#define LIVE_Q_BYTES     LIVE_STREAM_MAX_FRAME
/* A viewer that takes nothing for this long is gone. */
#define LIVE_SEND_TIMEOUT_S  4   /* also in live_send()'s message */
/* What the kernel may hold for a slow link (Linux doubles it).  The delay it
 * adds is that over the link's speed, so it is kept small: about a quarter
 * of a second of a 4 Mbit/s stream. */
#define LIVE_SNDBUF      (64 * 1024)

typedef struct {
	uint8_t *data;
	size_t len;
	uint32_t ts_ms;
	uint8_t key;
} LiveFrame;

static struct {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	pthread_t thread;
	int started;
	int stop;

	int cur_fd;             /* the viewer being served; closed by the thread */
	int next_fd;            /* a viewer waiting to replace it */
	unsigned gen;           /* one more with every viewer taken over */

	LiveFrame q[LIVE_Q_FRAMES];
	unsigned q_head, q_count;
	size_t q_bytes;
	int need_key;
	int want_video;         /* atomic: read by the receiving thread */

	unsigned viewers;
	int cv_monotonic;       /* cv set to time out on CLOCK_MONOTONIC */
	uint64_t sent_frames, sent_bytes, dropped;
	uint64_t win_ms, win_frames, win_bytes;
	double rate_fps, rate_kbps;
} g = {
	.mu = PTHREAD_MUTEX_INITIALIZER,
	.cv = PTHREAD_COND_INITIALIZER,
	.cur_fd = -1,
	.next_fd = -1,
};

static uint64_t live_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int live_send(int fd, const void *data, size_t len, int more)
{
	const uint8_t *p = data;

	while (len > 0) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL | (more ? MSG_MORE : 0));

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			/* Closed, or nothing taken within the timeout. */
			fprintf(stderr, "[liveview] viewer gone: %s\n",
				n == 0 ? "closed" : errno == EAGAIN ||
				errno == EWOULDBLOCK ? "took nothing for 4 s" :
				strerror(errno));
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* Under g.mu: empty the queue into `out` (LIVE_Q_FRAMES pointers), to be
 * freed once the lock is released.  Returns how many. */
static unsigned live_take_queue(uint8_t **out)
{
	unsigned n = 0;

	while (g.q_count > 0) {
		out[n++] = g.q[g.q_head].data;
		g.q_head = (g.q_head + 1) % LIVE_Q_FRAMES;
		g.q_count--;
	}
	g.q_head = 0;
	g.q_bytes = 0;
	return n;
}

static void live_free_all(uint8_t *const *p, unsigned n)
{
	while (n > 0)
		free(p[--n]);
}

/* Under g.mu.  Has this viewer been replaced, or the module stopped? */
static int live_over(unsigned gen)
{
	return g.stop || g.gen != gen;
}

/* Under g.mu. */
static void live_count(size_t bytes)
{
	uint64_t now = live_now_ms();

	g.sent_frames++;
	g.sent_bytes += bytes;
	g.win_frames++;
	g.win_bytes += bytes;
	if (now - g.win_ms >= 2000u) {
		double s = (double)(now - g.win_ms) / 1000.0;

		g.rate_fps = (double)g.win_frames / s;
		g.rate_kbps = (double)g.win_bytes * 8.0 / 1000.0 / s;
		g.win_ms = now;
		g.win_frames = 0;
		g.win_bytes = 0;
	}
}

static void live_put_header(uint8_t *h, size_t len, uint32_t ts_ms,
	uint8_t flags, uint8_t type)
{
	h[0] = (uint8_t)(len >> 24);
	h[1] = (uint8_t)(len >> 16);
	h[2] = (uint8_t)(len >> 8);
	h[3] = (uint8_t)len;
	h[4] = (uint8_t)(ts_ms >> 24);
	h[5] = (uint8_t)(ts_ms >> 16);
	h[6] = (uint8_t)(ts_ms >> 8);
	h[7] = (uint8_t)ts_ms;
	h[8] = flags;
	h[9] = type;
	h[10] = 0;
	h[11] = 0;
}

/* nth: this viewer's number (/status "viewers"), sent as X-Viewer so the
 * page can tell, when the stream ends, whether another viewer took it. */
static void live_serve(int fd, unsigned gen, unsigned nth)
{
	char head[160];
	int head_len = snprintf(head, sizeof(head),
		"HTTP/1.0 200 OK\r\n"
		"Content-Type: application/octet-stream\r\n"
		"Cache-Control: no-store\r\n"
		"X-Viewer: %u\r\n"
		"Connection: close\r\n"
		"\r\n", nth);
	uint8_t hdr[LIVE_STREAM_HEADER_LEN];
	uint8_t *old[LIVE_Q_FRAMES];
	unsigned n_old;

	pthread_mutex_lock(&g.mu);
	n_old = live_take_queue(old);
	g.need_key = 1;
	__atomic_store_n(&g.want_video, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g.mu);
	live_free_all(old, n_old);

	if (live_send(fd, head, (size_t)head_len, 0) != 0)
		goto out;

	for (;;) {
		LiveFrame f;
		int rc, gone = 0;

		pthread_mutex_lock(&g.mu);
		while (g.q_count == 0 && !live_over(gen) && !gone) {
			struct timespec until;

			/* Woken by a frame, a new viewer or the stop.  Each
			 * quiet second: has the viewer left?  Without frames
			 * no send would tell, and ch1 would stay awake. */
			clock_gettime(CLOCK_MONOTONIC, &until);
			until.tv_sec += 1;
			if (pthread_cond_timedwait(&g.cv, &g.mu, &until) ==
			    ETIMEDOUT) {
				char c;
				ssize_t n = recv(fd, &c, 1,
					MSG_PEEK | MSG_DONTWAIT);

				gone = n == 0 || (n < 0 && errno != EAGAIN &&
					errno != EWOULDBLOCK && errno != EINTR);
			}
		}
		if (live_over(gen) || gone) {
			pthread_mutex_unlock(&g.mu);
			if (gone)
				fprintf(stderr, "[liveview] viewer gone: closed\n");
			break;
		}
		f = g.q[g.q_head];
		g.q_head = (g.q_head + 1) % LIVE_Q_FRAMES;
		g.q_count--;
		g.q_bytes -= f.len;
		pthread_mutex_unlock(&g.mu);

		live_put_header(hdr, f.len, f.ts_ms,
			f.key ? LIVE_STREAM_FLAG_KEY : 0, LIVE_STREAM_REC_VIDEO);
		/* MSG_MORE: the header goes out with its frame, not as a
		 * segment of its own. */
		rc = live_send(fd, hdr, sizeof(hdr), 1) != 0 ||
			live_send(fd, f.data, f.len, 0) != 0;
		free(f.data);
		if (rc)
			break;
		pthread_mutex_lock(&g.mu);
		live_count(f.len);
		pthread_mutex_unlock(&g.mu);
	}
out:
	pthread_mutex_lock(&g.mu);
	__atomic_store_n(&g.want_video, 0, __ATOMIC_RELEASE);
	n_old = live_take_queue(old);
	pthread_mutex_unlock(&g.mu);
	live_free_all(old, n_old);
}

static void *live_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g.mu);
	for (;;) {
		unsigned gen, nth;
		int fd;

		while (g.next_fd < 0 && !g.stop)
			pthread_cond_wait(&g.cv, &g.mu);
		if (g.stop)
			break;
		fd = g.cur_fd = g.next_fd;
		g.next_fd = -1;
		gen = g.gen;
		nth = ++g.viewers;
		g.win_ms = live_now_ms();
		g.win_frames = 0;
		g.win_bytes = 0;
		g.rate_fps = 0.0;
		g.rate_kbps = 0.0;
		pthread_mutex_unlock(&g.mu);

		live_serve(fd, gen, nth);

		pthread_mutex_lock(&g.mu);
		close(fd);
		g.cur_fd = -1;
	}
	pthread_mutex_unlock(&g.mu);
	return NULL;
}

int live_stream_start(void)
{
	int rc;

	pthread_mutex_lock(&g.mu);
	if (g.started) {
		pthread_mutex_unlock(&g.mu);
		return 0;
	}
	if (!g.cv_monotonic) {
		/* Waits time out on the monotonic clock: a camera without an
		 * RTC steps its wall clock at the first NTP sync. */
		pthread_condattr_t a;

		pthread_condattr_init(&a);
		pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
		pthread_cond_destroy(&g.cv);
		pthread_cond_init(&g.cv, &a);
		pthread_condattr_destroy(&a);
		g.cv_monotonic = 1;
	}
	g.stop = 0;
	rc = pthread_create(&g.thread, NULL, live_thread, NULL);
	if (rc == 0)
		g.started = 1;
	pthread_mutex_unlock(&g.mu);
	return rc == 0 ? 0 : -rc;
}

void live_stream_stop(void)
{
	uint8_t *old[LIVE_Q_FRAMES];
	unsigned n_old;

	pthread_mutex_lock(&g.mu);
	if (!g.started) {
		pthread_mutex_unlock(&g.mu);
		return;
	}
	g.stop = 1;
	/* A send that waits on a slow viewer returns at once. */
	if (g.cur_fd >= 0)
		(void)shutdown(g.cur_fd, SHUT_RDWR);
	if (g.next_fd >= 0) {
		close(g.next_fd);
		g.next_fd = -1;
	}
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);

	pthread_join(g.thread, NULL);

	pthread_mutex_lock(&g.mu);
	g.started = 0;
	__atomic_store_n(&g.want_video, 0, __ATOMIC_RELEASE);
	n_old = live_take_queue(old);
	pthread_mutex_unlock(&g.mu);
	live_free_all(old, n_old);
}

int live_stream_adopt(int client_fd)
{
	struct timeval tv = { .tv_sec = LIVE_SEND_TIMEOUT_S, .tv_usec = 0 };
	int one = 1, buf = LIVE_SNDBUF, fd;

	fd = fcntl(client_fd, F_DUPFD_CLOEXEC, 3);
	if (fd < 0)
		return -errno;
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	pthread_mutex_lock(&g.mu);
	if (!g.started || g.stop) {
		pthread_mutex_unlock(&g.mu);
		close(fd);
		return -ENODEV;
	}
	/* One viewer: this one replaces whoever waits or is being served. */
	if (g.next_fd >= 0)
		close(g.next_fd);
	g.next_fd = fd;
	g.gen++;
	if (g.cur_fd >= 0)
		(void)shutdown(g.cur_fd, SHUT_RDWR);
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);
	return 0;
}

int live_stream_wants_video(void)
{
	return __atomic_load_n(&g.want_video, __ATOMIC_ACQUIRE);
}

int live_stream_needs_key(void)
{
	int need;

	pthread_mutex_lock(&g.mu);
	need = g.want_video && g.need_key;
	pthread_mutex_unlock(&g.mu);
	return need;
}

void live_stream_push(uint8_t *au, size_t len, int key, uint32_t ts_ms)
{
	uint8_t *old[LIVE_Q_FRAMES];
	unsigned n_old = 0;

	if (!au)
		return;
	pthread_mutex_lock(&g.mu);
	if (len == 0 || !g.want_video || (g.need_key && !key)) {
		/* Nobody watches, or the viewer waits for a keyframe. */
	} else if (g.q_count == LIVE_Q_FRAMES || g.q_bytes + len > LIVE_Q_BYTES) {
		/* The viewer is too far behind: what waits is of no use to a
		 * live view.  Start again at this frame if it is a keyframe,
		 * else at the next one. */
		g.dropped += g.q_count + (key ? 0 : 1);
		n_old = live_take_queue(old);
		g.need_key = !key || len > LIVE_Q_BYTES;
		if (!g.need_key) {
			g.q[0] = (LiveFrame){ .data = au, .len = len,
				.ts_ms = ts_ms, .key = 1 };
			g.q_count = 1;
			g.q_bytes = len;
			au = NULL;
			pthread_cond_broadcast(&g.cv);
		}
	} else {
		LiveFrame *f = &g.q[(g.q_head + g.q_count) % LIVE_Q_FRAMES];

		f->data = au;
		f->len = len;
		f->ts_ms = ts_ms;
		f->key = key ? 1 : 0;
		g.q_count++;
		g.q_bytes += len;
		g.need_key = 0;
		au = NULL;
		pthread_cond_broadcast(&g.cv);
	}
	pthread_mutex_unlock(&g.mu);
	free(au);
	live_free_all(old, n_old);
}

size_t live_stream_status(char *buf, size_t cap)
{
	int n;

	pthread_mutex_lock(&g.mu);
	n = snprintf(buf, cap,
		"\"viewer\":%s,\"viewers\":%u,\"sent_frames\":%llu,"
		"\"sent_bytes\":%llu,\"dropped\":%llu,\"rate_fps\":%.1f,"
		"\"rate_kbps\":%.0f,\"queued\":%u",
		g.cur_fd >= 0 ? "true" : "false", g.viewers,
		(unsigned long long)g.sent_frames,
		(unsigned long long)g.sent_bytes, (unsigned long long)g.dropped,
		g.cur_fd >= 0 ? g.rate_fps : 0.0, g.cur_fd >= 0 ? g.rate_kbps : 0.0,
		g.q_count);
	pthread_mutex_unlock(&g.mu);
	if (n < 0)
		return 0;
	return (size_t)n < cap ? (size_t)n : cap ? cap - 1 : 0;
}
