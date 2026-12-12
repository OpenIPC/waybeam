/* venc_live.c — live view for one viewer over HTTP: see venc_live.h. */

#include "venc_live.h"

#include "h26x_util.h"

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

/* The queue between the encoder's drain loop and the viewer: about two
 * seconds of frames.  A viewer that falls further behind than this loses
 * what is queued and resumes at the next keyframe. */
#define LIVE_Q_FRAMES    64
#define LIVE_Q_BYTES     (3u * 1024u * 1024u)
/* A viewer that takes nothing for this long is gone. */
#define LIVE_SEND_TIMEOUT_S  4
/* What the kernel may hold for a slow link.  The delay it adds is this over
 * the link's speed, so it is kept small: a quarter of a second at 1 MB/s. */
#define LIVE_SNDBUF      (256 * 1024)
#define LIVE_IDR_GAP_MS  500
#define LIVE_MJPEG_FPS   10
#define LIVE_MJPEG_FPS_MAX 30
#define LIVE_MJPEG_FAILS 20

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
	VencLiveOps ops;

	int cur_fd;             /* the viewer being served; closed by the thread */
	int next_fd;            /* a viewer waiting to replace it */
	VencLiveKind next_kind;
	unsigned next_fps, next_quality;
	unsigned gen;           /* one more with every viewer taken over */

	VencLiveKind kind;      /* of the viewer being served */
	unsigned fps, quality;

	LiveFrame q[LIVE_Q_FRAMES];
	unsigned q_head, q_count;
	size_t q_bytes;
	int need_key;
	int want_video;         /* atomic: read by the drain loop */
	uint64_t idr_asked_ms;

	uint32_t width, height, video_fps;

	/* counters, for the status */
	unsigned viewers;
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

static int live_send(int fd, const void *data, size_t len)
{
	const uint8_t *p = data;

	while (len > 0) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;   /* closed, or nothing taken within the timeout */
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

/* Under g.mu. */
static void live_flush_queue(void)
{
	while (g.q_count > 0) {
		free(g.q[g.q_head].data);
		g.q_head = (g.q_head + 1) % LIVE_Q_FRAMES;
		g.q_count--;
	}
	g.q_head = 0;
	g.q_bytes = 0;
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

static void live_ask_idr(void)
{
	uint64_t now = live_now_ms();
	int ask;

	pthread_mutex_lock(&g.mu);
	ask = g.ops.request_idr && now - g.idr_asked_ms >= LIVE_IDR_GAP_MS;
	if (ask)
		g.idr_asked_ms = now;
	pthread_mutex_unlock(&g.mu);
	if (ask)
		(void)g.ops.request_idr();
}

static const char live_head_common[] =
	"Cache-Control: no-store\r\n"
	"Connection: close\r\n"
	"\r\n";

static void live_run_mjpeg(int fd, unsigned gen)
{
	static const char head[] =
		"HTTP/1.0 200 OK\r\n"
		"Content-Type: multipart/x-mixed-replace; boundary=frame\r\n";
	unsigned fps, quality, fails = 0;
	uint64_t period_ms;

	pthread_mutex_lock(&g.mu);
	fps = g.fps;
	quality = g.quality;
	pthread_mutex_unlock(&g.mu);
	period_ms = 1000u / fps;
	if (!g.ops.jpeg_capture || !g.ops.jpeg_free)
		return;
	if (live_send(fd, head, sizeof(head) - 1) != 0 ||
	    live_send(fd, live_head_common, sizeof(live_head_common) - 1) != 0)
		return;

	for (;;) {
		uint64_t t0 = live_now_ms(), spent;
		uint8_t *buf = NULL;
		size_t len = 0;
		char part[96];
		int n, over, rc;

		pthread_mutex_lock(&g.mu);
		over = live_over(gen);
		pthread_mutex_unlock(&g.mu);
		if (over)
			return;

		rc = g.ops.jpeg_capture(&buf, &len, 1500, quality);
		if (rc != 0 || !buf || len == 0) {
			if (buf)
				g.ops.jpeg_free(buf);
			/* The channel is busy with a snapshot, or the pipeline
			 * is restarting: try again for a while, then give up. */
			if (++fails >= LIVE_MJPEG_FAILS)
				return;
			usleep(100000);
			continue;
		}
		fails = 0;
		n = snprintf(part, sizeof(part),
			"--frame\r\nContent-Type: image/jpeg\r\n"
			"Content-Length: %zu\r\n\r\n", len);
		rc = live_send(fd, part, (size_t)n) != 0 ||
			live_send(fd, buf, len) != 0 ||
			live_send(fd, "\r\n", 2) != 0;
		g.ops.jpeg_free(buf);
		if (rc)
			return;
		pthread_mutex_lock(&g.mu);
		live_count(len);
		pthread_mutex_unlock(&g.mu);

		/* The rate asked for, or what the capture and the link allow. */
		spent = live_now_ms() - t0;
		if (spent < period_ms)
			usleep((useconds_t)((period_ms - spent) * 1000u));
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

static void live_run_h265(int fd, unsigned gen)
{
	static const char head[] =
		"HTTP/1.0 200 OK\r\n"
		"Content-Type: application/octet-stream\r\n";
	uint8_t hdr[VENC_LIVE_HEADER_LEN];
	char info[128];
	int n;

	if (live_send(fd, head, sizeof(head) - 1) != 0 ||
	    live_send(fd, live_head_common, sizeof(live_head_common) - 1) != 0)
		return;

	pthread_mutex_lock(&g.mu);
	n = snprintf(info, sizeof(info),
		"{\"codec\":\"h265\",\"width\":%u,\"height\":%u,\"fps\":%u}",
		(unsigned)g.width, (unsigned)g.height, (unsigned)g.video_fps);
	live_flush_queue();
	g.need_key = 1;
	g.idr_asked_ms = 0;   /* a new viewer asks at once */
	__atomic_store_n(&g.want_video, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g.mu);

	live_put_header(hdr, (size_t)n, 0, 0, VENC_LIVE_REC_INFO);
	if (live_send(fd, hdr, sizeof(hdr)) != 0 ||
	    live_send(fd, info, (size_t)n) != 0)
		goto out;
	live_ask_idr();

	for (;;) {
		LiveFrame f;
		int rc;

		pthread_mutex_lock(&g.mu);
		while (g.q_count == 0 && !live_over(gen)) {
			struct timespec until;

			/* Woken by a frame, a new viewer or the stop; the
			 * timeout only bounds a missed wake-up. */
			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec += 1;
			pthread_cond_timedwait(&g.cv, &g.mu, &until);
		}
		if (live_over(gen)) {
			pthread_mutex_unlock(&g.mu);
			break;
		}
		f = g.q[g.q_head];
		g.q_head = (g.q_head + 1) % LIVE_Q_FRAMES;
		g.q_count--;
		g.q_bytes -= f.len;
		pthread_mutex_unlock(&g.mu);

		live_put_header(hdr, f.len, f.ts_ms,
			f.key ? VENC_LIVE_FLAG_KEY : 0, VENC_LIVE_REC_VIDEO);
		rc = live_send(fd, hdr, sizeof(hdr)) != 0 ||
			live_send(fd, f.data, f.len) != 0;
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
	live_flush_queue();
	pthread_mutex_unlock(&g.mu);
}

static void *live_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g.mu);
	for (;;) {
		VencLiveKind kind;
		unsigned gen;
		int fd;

		while (g.next_fd < 0 && !g.stop)
			pthread_cond_wait(&g.cv, &g.mu);
		if (g.stop)
			break;
		fd = g.cur_fd = g.next_fd;
		g.next_fd = -1;
		kind = g.kind = g.next_kind;
		g.fps = g.next_fps;
		g.quality = g.next_quality;
		gen = g.gen;
		g.viewers++;
		g.win_ms = live_now_ms();
		g.win_frames = 0;
		g.win_bytes = 0;
		g.rate_fps = 0.0;
		g.rate_kbps = 0.0;
		pthread_mutex_unlock(&g.mu);

		if (kind == VENC_LIVE_MJPEG)
			live_run_mjpeg(fd, gen);
		else
			live_run_h265(fd, gen);

		pthread_mutex_lock(&g.mu);
		close(fd);
		g.cur_fd = -1;
	}
	pthread_mutex_unlock(&g.mu);
	return NULL;
}

int venc_live_start(const VencLiveOps *ops)
{
	int rc;

	if (!ops)
		return -EINVAL;
	pthread_mutex_lock(&g.mu);
	if (g.started) {
		pthread_mutex_unlock(&g.mu);
		return 0;
	}
	g.ops = *ops;
	g.stop = 0;
	g.gen = 0;
	rc = pthread_create(&g.thread, NULL, live_thread, NULL);
	if (rc == 0)
		g.started = 1;
	pthread_mutex_unlock(&g.mu);
	return rc == 0 ? 0 : -rc;
}

void venc_live_stop(void)
{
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
	live_flush_queue();
	pthread_mutex_unlock(&g.mu);
}

void venc_live_set_video_info(uint32_t width, uint32_t height, uint32_t fps)
{
	pthread_mutex_lock(&g.mu);
	g.width = width;
	g.height = height;
	g.video_fps = fps;
	pthread_mutex_unlock(&g.mu);
}

int venc_live_adopt(int client_fd, VencLiveKind kind, unsigned fps,
	unsigned quality)
{
	struct timeval tv = { .tv_sec = LIVE_SEND_TIMEOUT_S, .tv_usec = 0 };
	int one = 1, buf = LIVE_SNDBUF, fd;

	if (kind != VENC_LIVE_MJPEG && kind != VENC_LIVE_H265)
		return -EINVAL;
	if (fps == 0)
		fps = LIVE_MJPEG_FPS;
	if (fps > LIVE_MJPEG_FPS_MAX)
		fps = LIVE_MJPEG_FPS_MAX;
	if (quality > 99)
		quality = 99;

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
	g.next_kind = kind;
	g.next_fps = fps;
	g.next_quality = quality;
	g.gen++;
	if (g.cur_fd >= 0)
		(void)shutdown(g.cur_fd, SHUT_RDWR);
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);
	return 0;
}

int venc_live_wants_video(void)
{
	return __atomic_load_n(&g.want_video, __ATOMIC_ACQUIRE);
}

void venc_live_push_video(const uint8_t *au, size_t len, int is_idr,
	uint64_t time_us, const H26xParamSets *sets)
{
	static const uint8_t start[4] = { 0, 0, 0, 1 };
	size_t extra = 0, off = 0;
	uint8_t *copy;
	int dropped = 0;

	if (!au || len == 0 || !venc_live_wants_video())
		return;

	/* A keyframe must bring its parameter sets.  The encoder puts them in
	 * front of it; when it did not, the last ones seen go there. */
	if (is_idr && sets && sets->vps_len && sets->sps_len && sets->pps_len) {
		size_t cursor = 0, nal_len;
		const uint8_t *nal;

		if (h26x_util_annexb_next(au, len, &cursor, &nal, &nal_len) &&
		    h26x_util_hevc_nalu_type(nal, nal_len) != 32)
			extra = sets->vps_len + sets->sps_len + sets->pps_len + 12;
	}
	copy = malloc(len + extra);
	if (!copy)
		return;
	if (extra) {
		const struct { const uint8_t *p; size_t n; } set[3] = {
			{ sets->vps, sets->vps_len }, { sets->sps, sets->sps_len },
			{ sets->pps, sets->pps_len } };

		for (unsigned i = 0; i < 3; i++) {
			memcpy(copy + off, start, 4);
			memcpy(copy + off + 4, set[i].p, set[i].n);
			off += 4 + set[i].n;
		}
	}
	memcpy(copy + off, au, len);
	len += extra;

	pthread_mutex_lock(&g.mu);
	if (!g.want_video || (g.need_key && !is_idr)) {
		int waiting = g.want_video;

		pthread_mutex_unlock(&g.mu);
		free(copy);
		/* Waiting for a keyframe: ask again now and then, since a
		 * request may have been refused as too soon after another, and
		 * a stream without periodic keyframes would never bring one. */
		if (waiting)
			live_ask_idr();
		return;
	}
	if (g.q_count == LIVE_Q_FRAMES || g.q_bytes + len > LIVE_Q_BYTES) {
		/* The viewer is too far behind: what waits is of no use to a
		 * live view.  Start again at the next keyframe. */
		g.dropped += g.q_count + 1;
		live_flush_queue();
		g.need_key = 1;
		dropped = 1;
	} else {
		LiveFrame *f = &g.q[(g.q_head + g.q_count) % LIVE_Q_FRAMES];

		f->data = copy;
		f->len = len;
		f->ts_ms = (uint32_t)(time_us / 1000u);
		f->key = is_idr ? 1 : 0;
		g.q_count++;
		g.q_bytes += len;
		g.need_key = 0;
		copy = NULL;
		pthread_cond_broadcast(&g.cv);
	}
	pthread_mutex_unlock(&g.mu);
	free(copy);
	if (dropped)
		live_ask_idr();
}

size_t venc_live_status_json(char *buf, size_t cap)
{
	int n;

	pthread_mutex_lock(&g.mu);
	n = snprintf(buf, cap,
		"{\"running\":%s,\"viewer\":%s,\"kind\":\"%s\",\"fps\":%u,"
		"\"quality\":%u,\"viewers\":%u,\"sent_frames\":%llu,"
		"\"sent_bytes\":%llu,\"dropped\":%llu,\"rate_fps\":%.1f,"
		"\"rate_kbps\":%.0f,\"queued\":%u}",
		g.started ? "true" : "false", g.cur_fd >= 0 ? "true" : "false",
		g.cur_fd < 0 ? "" : g.kind == VENC_LIVE_MJPEG ? "mjpeg" : "h265",
		g.cur_fd >= 0 && g.kind == VENC_LIVE_MJPEG ? g.fps : 0,
		g.cur_fd >= 0 && g.kind == VENC_LIVE_MJPEG ? g.quality : 0,
		g.viewers, (unsigned long long)g.sent_frames,
		(unsigned long long)g.sent_bytes, (unsigned long long)g.dropped,
		g.cur_fd >= 0 ? g.rate_fps : 0.0, g.cur_fd >= 0 ? g.rate_kbps : 0.0,
		g.q_count);
	pthread_mutex_unlock(&g.mu);
	if (n < 0)
		return 0;
	return (size_t)n < cap ? (size_t)n : cap ? cap - 1 : 0;
}

static unsigned live_query_uint(const HttpRequest *req, const char *key)
{
	char val[16];

	if (httpd_query_param(req, key, val, sizeof(val)) != 0)
		return 0;
	return (unsigned)strtoul(val, NULL, 10);
}

static int live_handle(int client_fd, const HttpRequest *req, VencLiveKind kind)
{
	int rc = venc_live_adopt(client_fd, kind, live_query_uint(req, "fps"),
		live_query_uint(req, "q"));

	if (rc == -ENODEV)
		return httpd_send_error(client_fd, 503, "live_unavailable",
			"the live view is not running (pipeline not started)");
	if (rc != 0)
		return httpd_send_error(client_fd, 500, "live_failed",
			"could not take the connection over");
	/* The module's thread answers on its copy of the connection. */
	return 0;
}

static int live_handle_mjpeg(int client_fd, const HttpRequest *req, void *ctx)
{
	(void)ctx;
	return live_handle(client_fd, req, VENC_LIVE_MJPEG);
}

static int live_handle_h265(int client_fd, const HttpRequest *req, void *ctx)
{
	(void)ctx;
	return live_handle(client_fd, req, VENC_LIVE_H265);
}

static int live_handle_status(int client_fd, const HttpRequest *req, void *ctx)
{
	char json[512];

	(void)req;
	(void)ctx;
	(void)venc_live_status_json(json, sizeof(json));
	return httpd_send_ok(client_fd, json);
}

int venc_live_register(void)
{
	int r = 0;

	r |= venc_httpd_route("GET", "/api/v1/liveview/status", live_handle_status, NULL);
	r |= venc_httpd_route("GET", "/api/v1/liveview.mjpeg", live_handle_mjpeg, NULL);
	r |= venc_httpd_route("GET", "/api/v1/liveview.h265", live_handle_h265, NULL);
	r |= venc_live_page_register();
	return r;
}
