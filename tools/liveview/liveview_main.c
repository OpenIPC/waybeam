/* waybeam_liveview — the camera's video in a browser, for one viewer.
 *
 * A program of its own beside venc: it receives the RTP stream venc sends
 * anyway (outgoing.server = udp://<this host>:5600 or unix://<name>), puts
 * the H.265 frames together again and hands them to a browser, where
 * jMuxer feeds them to the browser's own decoder.  Nothing of it runs in
 * the encoder.
 *
 *   GET /               the player page (also /liveview)
 *   GET /jmuxer.min.js  jMuxer (MIT)
 *   GET /stream.h265    the frames: see live_stream.h
 *   GET /snapshot.jpg   venc's /api/v1/snapshot.jpg, passed on
 *   GET /status         counters
 *
 * The only thing it asks of venc is a keyframe for a viewer that needs one,
 * through GET /request/idr (venc's own rate limit applies), and no
 * more often than live_idr_due() allows. */

#include "h265_depay.h"
#include "live_stream.h"
#include "liveview_page.h"
#include "venc_httpd.h"

#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define RTP_PT_H265        97
#define MAX_FRAME_BYTES    (4u * 1024u * 1024u)
#define MAX_REPLY_BYTES    (4u * 1024u * 1024u)
#define RECEIVE_BUFFER     (1024 * 1024)
#define UNIX_QLEN_WANTED   64

static volatile sig_atomic_t g_running = 1;

static char g_in[128] = "udp://0.0.0.0:5600";
static char g_venc_host[64] = "127.0.0.1";
static char g_venc_port[8] = "80";

/* What the receiving thread counted, copied once a frame for /status. */
static pthread_mutex_t g_stat_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
	uint64_t packets, lost, other, frames, spoiled;
	unsigned idr_asked, idr_failed;
} g_stat;

static pthread_mutex_t g_ask_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ask_cv = PTHREAD_COND_INITIALIZER;
static int g_ask_pending;

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void on_signal(int signo)
{
	(void)signo;
	g_running = 0;
}

/* ── venc's HTTP API ─────────────────────────────────────────────────── */

/* GET `path` from venc.  Returns the HTTP status, or -1.  With `body`, the
 * answer's body is malloc'd into it. */
static int venc_get(const char *path, uint8_t **body, size_t *body_len)
{
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
	struct addrinfo *ai = NULL;
	char req[256];
	uint8_t *buf = NULL;
	size_t len = 0, cap = 0;
	int fd = -1, status = -1, n;
	char *end;

	if (!g_venc_host[0] || getaddrinfo(g_venc_host, g_venc_port, &hints, &ai) != 0)
		return -1;
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		goto out;
	/* The send timeout bounds connect() as well. */
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (connect(fd, ai->ai_addr, ai->ai_addrlen) != 0)
		goto out;
	n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n",
		path, g_venc_host);
	if (send(fd, req, (size_t)n, MSG_NOSIGNAL) != n)
		goto out;
	for (;;) {
		ssize_t r;

		if (len + 16384 > cap) {
			uint8_t *grown;

			cap = cap ? cap * 2 : 65536;
			if (cap > MAX_REPLY_BYTES + 65536 || !(grown = realloc(buf, cap)))
				goto out;
			buf = grown;
		}
		r = recv(fd, buf + len, cap - len - 1, 0);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0)
			goto out;
		if (r == 0)
			break;
		len += (size_t)r;
	}
	if (len < 12 || memcmp(buf, "HTTP/1.", 7) != 0)
		goto out;
	buf[len] = 0;
	status = atoi((const char *)buf + 9);
	end = strstr((const char *)buf, "\r\n\r\n");
	if (body && end) {
		size_t head = (size_t)(end + 4 - (const char *)buf);

		memmove(buf, buf + head, len - head);
		*body = buf;
		*body_len = len - head;
		buf = NULL;
	}
out:
	free(buf);
	if (fd >= 0)
		close(fd);
	freeaddrinfo(ai);
	return status;
}

/* The request can take as long as the link to venc does, so it is not made
 * on the receiving thread: that one must keep emptying its socket. */
static void *ask_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g_ask_mu);
	while (g_running) {
		int ok;

		if (!g_ask_pending) {
			struct timespec until;

			clock_gettime(CLOCK_REALTIME, &until);
			until.tv_sec += 1;
			pthread_cond_timedwait(&g_ask_cv, &g_ask_mu, &until);
			continue;
		}
		g_ask_pending = 0;
		pthread_mutex_unlock(&g_ask_mu);
		ok = venc_get("/request/idr", NULL, NULL) == 200;
		pthread_mutex_lock(&g_stat_mu);
		g_stat.idr_asked++;
		if (!ok)
			g_stat.idr_failed++;
		pthread_mutex_unlock(&g_stat_mu);
		pthread_mutex_lock(&g_ask_mu);
	}
	pthread_mutex_unlock(&g_ask_mu);
	return NULL;
}

/* ── HTTP routes ─────────────────────────────────────────────────────── */

static int handle_stream(int fd, const HttpRequest *req, void *ctx)
{
	(void)req;
	(void)ctx;
	if (live_stream_adopt(fd) != 0)
		return httpd_send_error(fd, 500, "live_failed",
			"could not take the connection over");
	/* The stream's own thread answers on its copy of the connection. */
	return 0;
}

static int handle_snapshot(int fd, const HttpRequest *req, void *ctx)
{
	uint8_t *jpeg = NULL;
	size_t len = 0;
	int status, rc;

	(void)req;
	(void)ctx;
	status = venc_get("/api/v1/snapshot.jpg", &jpeg, &len);
	if (status != 200 || !jpeg || len == 0) {
		free(jpeg);
		return httpd_send_error(fd, 502, "venc_unreachable",
			"venc gave no snapshot");
	}
	rc = httpd_send_binary(fd, 200, "image/jpeg", jpeg, (int)len);
	free(jpeg);
	return rc;
}

static int handle_status(int fd, const HttpRequest *req, void *ctx)
{
	char json[768];
	size_t n = 0;

	(void)req;
	(void)ctx;
	json[n++] = '{';
	n += live_stream_status(json + n, sizeof(json) - n);
	pthread_mutex_lock(&g_stat_mu);
	(void)snprintf(json + n, sizeof(json) - n,
		",\"input\":\"%s\",\"packets\":%llu,\"lost\":%llu,\"other\":%llu,"
		"\"frames\":%llu,\"spoiled\":%llu,\"idr_asked\":%u,"
		"\"idr_failed\":%u,\"venc_host\":\"%s\",\"venc_port\":%s}",
		g_in, (unsigned long long)g_stat.packets,
		(unsigned long long)g_stat.lost, (unsigned long long)g_stat.other,
		(unsigned long long)g_stat.frames,
		(unsigned long long)g_stat.spoiled, g_stat.idr_asked,
		g_stat.idr_failed, g_venc_host, g_venc_host[0] ? g_venc_port : "0");
	pthread_mutex_unlock(&g_stat_mu);
	return httpd_send_ok(fd, json);
}

/* ── The RTP input ───────────────────────────────────────────────────── */

static int open_input(void)
{
	struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
	int buf = RECEIVE_BUFFER, fd = -1;

	if (strncmp(g_in, "unix://", 7) == 0) {
		const char *name = g_in + 7;
		struct sockaddr_un addr;
		size_t n = strlen(name);
		FILE *f;
		int qlen = 0;

		if (n == 0 || n >= sizeof(addr.sun_path) - 1)
			return -1;
		/* venc waits on this queue: a short one makes it drop packets
		 * (README, "unix:// requires a deep datagram queue"). */
		f = fopen("/proc/sys/net/unix/max_dgram_qlen", "r");
		if (f) {
			if (fscanf(f, "%d", &qlen) == 1 && qlen < UNIX_QLEN_WANTED)
				fprintf(stderr, "[liveview] WARN: net.unix.max_dgram_qlen "
					"is %d; venc will drop packets.  Before starting: "
					"echo 256 > /proc/sys/net/unix/max_dgram_qlen\n", qlen);
			fclose(f);
		}
		fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return -1;
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		memcpy(addr.sun_path + 1, name, n);   /* abstract: leading NUL */
		if (bind(fd, (const struct sockaddr *)&addr,
		    (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) != 0)
			goto fail;
	} else if (strncmp(g_in, "udp://", 6) == 0) {
		struct addrinfo hints = { .ai_family = AF_INET,
			.ai_socktype = SOCK_DGRAM, .ai_flags = AI_PASSIVE };
		struct addrinfo *ai = NULL;
		char host[64];
		const char *colon = strrchr(g_in + 6, ':');
		int rc;

		if (!colon || (size_t)(colon - (g_in + 6)) >= sizeof(host))
			return -1;
		memcpy(host, g_in + 6, (size_t)(colon - (g_in + 6)));
		host[colon - (g_in + 6)] = 0;
		if (getaddrinfo(host[0] ? host : NULL, colon + 1, &hints, &ai) != 0)
			return -1;
		/* No SO_REUSEADDR: on a port another receiver holds, the
		 * packets would come here and no longer reach it. */
		fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		rc = fd >= 0 ? bind(fd, ai->ai_addr, ai->ai_addrlen) : -1;
		freeaddrinfo(ai);
		if (rc != 0)
			goto fail;
	} else {
		return -1;
	}
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	return fd;
fail:
	if (fd >= 0)
		close(fd);
	return -1;
}

static void on_frame(void *ctx, uint8_t *au, size_t len, int key, uint32_t rtp_ts)
{
	(void)ctx;
	live_stream_push(au, len, key, rtp_ts / 90u);   /* 90 kHz clock */
}

static void receive_loop(int fd)
{
	static uint8_t pkt[65536];
	H265Depay depay;
	LiveIdrPace pace = { 0 };
	unsigned unchecked = 0;
	int idle = 1;

	h265_depay_init(&depay, RTP_PT_H265, MAX_FRAME_BYTES);
	while (g_running) {
		ssize_t n = recv(fd, pkt, sizeof(pkt), 0);

		if (n < 12)
			continue;           /* timeout, signal, or not RTP */
		/* Nobody watches: the socket is emptied and nothing else. */
		if (!live_stream_wants_video()) {
			idle = 1;
			continue;
		}
		if (idle) {
			h265_depay_reset(&depay);   /* packets were skipped */
			idle = 0;
		}
		h265_depay_push(&depay, pkt, (size_t)n, on_frame, NULL);

		/* Once a frame (the marker), or now and then when markers
		 * are lost. */
		if (!(pkt[1] & 0x80) && ++unchecked < 64)
			continue;
		unchecked = 0;
		pthread_mutex_lock(&g_stat_mu);
		g_stat.packets = depay.packets;
		g_stat.lost = depay.lost;
		g_stat.other = depay.other;
		g_stat.frames = depay.frames;
		g_stat.spoiled = depay.spoiled;
		pthread_mutex_unlock(&g_stat_mu);
		if (g_venc_host[0] && (depay.need_key || live_stream_needs_key()) &&
		    live_idr_due(&pace, now_ms())) {
			pthread_mutex_lock(&g_ask_mu);
			g_ask_pending = 1;
			pthread_cond_signal(&g_ask_cv);
			pthread_mutex_unlock(&g_ask_mu);
		}
	}
	h265_depay_free(&depay);
}

/* ── main ────────────────────────────────────────────────────────────── */

static void usage(void)
{
	fprintf(stderr,
		"waybeam_liveview %s — the camera's video in a browser\n\n"
		"  --in URI     where venc sends its RTP: udp://[ADDR]:PORT or\n"
		"               unix://NAME (default udp://0.0.0.0:5600)\n"
		"  --venc URL   venc's HTTP API, for keyframes and snapshots:\n"
		"               http://HOST[:PORT], or none (default http://127.0.0.1:80)\n"
		"  --port N     the port of the page (default 8081)\n",
		LIVEVIEW_VERSION);
}

/* http://HOST[:PORT][/] or "none" into g_venc_host and g_venc_port. */
static int parse_venc(const char *url)
{
	const char *host = url, *colon;
	size_t n;

	if (strcmp(url, "none") == 0) {
		g_venc_host[0] = 0;
		return 0;
	}
	if (strncmp(url, "http://", 7) == 0)
		host += 7;
	n = strcspn(host, "/");
	colon = memchr(host, ':', n);
	if (colon) {
		size_t pn = n - (size_t)(colon + 1 - host);

		if (pn == 0 || pn >= sizeof(g_venc_port))
			return -1;
		memcpy(g_venc_port, colon + 1, pn);
		g_venc_port[pn] = 0;
		n = (size_t)(colon - host);
	}
	if (n == 0 || n >= sizeof(g_venc_host))
		return -1;
	memcpy(g_venc_host, host, n);
	g_venc_host[n] = 0;
	return 0;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_signal };
	pthread_t asker;
	unsigned port = 8081;
	int fd, r = 0;

	for (int i = 1; i < argc; i++) {
		const char *val = i + 1 < argc ? argv[i + 1] : NULL;

		if (val && strcmp(argv[i], "--in") == 0 && strlen(val) < sizeof(g_in)) {
			strcpy(g_in, val);
		} else if (val && strcmp(argv[i], "--venc") == 0 && parse_venc(val) == 0) {
			;
		} else if (val && strcmp(argv[i], "--port") == 0 &&
		           (port = (unsigned)atoi(val)) > 0 && port < 65536) {
			;
		} else {
			usage();
			return 2;
		}
		i++;
	}

	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	fd = open_input();
	if (fd < 0) {
		fprintf(stderr, "[liveview] cannot receive on %s: %s\n", g_in,
			errno ? strerror(errno) : "bad address");
		return 1;
	}
	if (live_stream_start() != 0 ||
	    pthread_create(&asker, NULL, ask_thread, NULL) != 0) {
		fprintf(stderr, "[liveview] cannot start a thread\n");
		return 1;
	}
	r |= venc_httpd_route("GET", "/stream.h265", handle_stream, NULL);
	r |= venc_httpd_route("GET", "/snapshot.jpg", handle_snapshot, NULL);
	r |= venc_httpd_route("GET", "/status", handle_status, NULL);
	r |= liveview_page_register();
	if (r != 0 || venc_httpd_start((uint16_t)port) != 0)
		return 1;
	fprintf(stderr, "[liveview] %s: RTP from %s, venc at %s%s%s, page on port %u\n",
		LIVEVIEW_VERSION, g_in, g_venc_host[0] ? g_venc_host : "none",
		g_venc_host[0] ? ":" : "", g_venc_host[0] ? g_venc_port : "", port);

	receive_loop(fd);

	venc_httpd_stop();
	live_stream_stop();
	pthread_mutex_lock(&g_ask_mu);
	pthread_cond_signal(&g_ask_cv);
	pthread_mutex_unlock(&g_ask_mu);
	pthread_join(asker, NULL);
	close(fd);
	return 0;
}
