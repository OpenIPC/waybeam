/* waybeam_liveview — the camera's video in a browser, for one viewer.
 *
 * A program of its own beside venc.  It receives venc's second channel
 * (ch1, record.mode "dual-stream", record.server = udp://127.0.0.1:5603),
 * puts the H.265 frames together again and hands them to a browser, where
 * jMuxer feeds them to the browser's own decoder.  The stream that goes
 * over the radio is never touched.
 *
 *   GET /               the player page (also /liveview)
 *   GET /jmuxer.min.js  jMuxer (MIT)
 *   GET /stream.h265    the frames: see live_stream.h
 *   GET /snapshot.jpg   venc's /api/v1/snapshot.jpg, passed on
 *   GET /status         counters
 *
 * ch1 sleeps while nobody watches: this program wakes it for the first
 * viewer and puts it to sleep CH1_SLEEP_AFTER_MS after the last, through
 * venc's /api/v1/dual/set?awake=.  Waking gives the viewer its keyframe (the
 * encoder emits one on resume); no keyframe is ever asked for.  It checks
 * ch1's state every CH1_CHECK_MS, since every venc pipeline start brings
 * ch1 back awake. */

#include "h265_depay.h"
#include "live_stream.h"
#include "liveview_page.h"
#include "venc_httpd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define RTP_PT_H265          97
#define MAX_REPLY_BYTES      (4u * 1024u * 1024u)
#define RECEIVE_BUFFER       (1024 * 1024)
#define CH1_SLEEP_AFTER_MS   10000u
#define CH1_CHECK_MS         2000u
/* After venc refused a wake or a sleep (409 in record.mode "dual", where
 * ch1 is the recorder): ask again this much later, or for a new viewer. */
#define CH1_REFUSED_MS       30000u

static volatile sig_atomic_t g_running = 1;

static char g_in[64] = "udp://127.0.0.1:5603";
static char g_venc_host[64] = "127.0.0.1";
static char g_venc_port[8] = "80";

/* What the threads counted, for /status. */
static pthread_mutex_t g_stat_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
	uint64_t packets, lost, other, frames, spoiled, restarts;
	const char *ch1;    /* "awake", "asleep", "off", "recording", "refused", "unknown" */
	unsigned ch1_wakes, ch1_sleeps, ch1_failed;
} g_stat = { .ch1 = "unknown" };

/* A new viewer: the ch1 thread wakes ch1 at once rather than at its next
 * look. */
static pthread_mutex_t g_ch1_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ch1_cv = PTHREAD_COND_INITIALIZER;
static int g_ch1_kick;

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
 * answer's body is malloc'd into it, NUL-terminated. */
static int venc_get(const char *path, uint8_t **body, size_t *body_len)
{
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
	struct addrinfo *ai = NULL;
	char req[256];
	uint8_t *buf = NULL;
	size_t len = 0, cap = 0;
	int fd = -1, status = -1, n;
	const char *end;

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

		memmove(buf, buf + head, len - head + 1);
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

/* ── ch1: awake while watched ────────────────────────────────────────── */

/* venc's view of ch1: 1 awake, 0 asleep, -1 off (no ch1), -2 no answer. */
static int ch1_read(void)
{
	uint8_t *body = NULL;
	size_t len = 0;
	int st = -2;

	if (venc_get("/api/v1/dual/status", &body, &len) == 200 && body)
		st = !strstr((const char *)body, "\"active\":true") ? -1 :
			strstr((const char *)body, "\"awake\":false") ? 0 : 1;
	free(body);
	return st;
}

static void ch1_note(const char *state, unsigned *counter, int failed)
{
	pthread_mutex_lock(&g_stat_mu);
	g_stat.ch1 = state;
	if (counter)
		(*counter)++;
	if (failed)
		g_stat.ch1_failed++;
	pthread_mutex_unlock(&g_stat_mu);
}

static void *ch1_thread(void *arg)
{
	uint64_t last_watched = 0, last_check = 0, refused_until = 0;
	int known = -3;             /* what venc said last; -3 not asked */
	int recorder = 0;           /* venc said 409: ch1 records (mode "dual") */

	(void)arg;
	while (g_running) {
		uint64_t now;
		int kicked, want;

		pthread_mutex_lock(&g_ch1_mu);
		if (!g_ch1_kick) {
			struct timespec until;

			clock_gettime(CLOCK_MONOTONIC, &until);
			until.tv_nsec += 500000000L;
			if (until.tv_nsec >= 1000000000L) {
				until.tv_sec++;
				until.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&g_ch1_cv, &g_ch1_mu, &until);
		}
		kicked = g_ch1_kick;
		g_ch1_kick = 0;
		pthread_mutex_unlock(&g_ch1_mu);

		now = now_ms();
		if (kicked || live_stream_wants_video())
			last_watched = now;
		want = last_watched && now - last_watched < CH1_SLEEP_AFTER_MS;
		/* Otherwise venc is asked once every CH1_CHECK_MS, also while
		 * ch1 is off or venc does not answer; after a refusal, once
		 * every CH1_REFUSED_MS, viewers or not (a page that gets
		 * nothing reconnects every few seconds). */
		if (now < refused_until)
			continue;
		if ((want == known || (known < 0 && !kicked)) &&
		    now - last_check < CH1_CHECK_MS)
			continue;
		last_check = now;
		known = ch1_read();
		if (!g_running)
			break;
		if (known < 0) {
			if (known == -1)
				recorder = 0;
			ch1_note(known == -1 ? "off" : "unknown", NULL, 0);
			continue;
		}
		if (known != want) {
			int st = venc_get(want ? "/api/v1/dual/set?awake=1" :
				"/api/v1/dual/set?awake=0", NULL, NULL);

			if (st == 200) {
				known = want;
				recorder = 0;
				refused_until = 0;
				ch1_note(known ? "awake" : "asleep", want ?
					&g_stat.ch1_wakes : &g_stat.ch1_sleeps, 0);
			} else if (st == 409 || st == 501) {
				/* 409: ch1 is the recorder (mode "dual") and sends
				 * nothing here; 501: venc cannot sleep it. */
				known = -3;     /* venc will not: ask again later */
				recorder = st == 409;
				refused_until = now + CH1_REFUSED_MS;
				ch1_note(recorder ? "recording" : "refused", NULL, 1);
			} else {
				known = -3;     /* no answer or a failure: ask again */
				ch1_note("unknown", NULL, 1);
			}
		} else {
			ch1_note(recorder ? "recording" : known ? "awake" :
				"asleep", NULL, 0);
		}
	}
	/* Leaving: nobody will watch, so ch1 need not run.  Asked unless it
	 * is known to be asleep or off: a failed answer may hide an awake ch1
	 * (in "dual" mode venc refuses, harmlessly). */
	if (known != 0 && known != -1)
		(void)venc_get("/api/v1/dual/set?awake=0", NULL, NULL);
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
	pthread_mutex_lock(&g_ch1_mu);
	g_ch1_kick = 1;
	pthread_cond_signal(&g_ch1_cv);
	pthread_mutex_unlock(&g_ch1_mu);
	/* The stream's own thread answers on its copy of the connection. */
	return 0;
}

static int handle_snapshot(int fd, const HttpRequest *req, void *ctx)
{
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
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
	/* The page has one worker: a client that stops reading must not
	 * hold it. */
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	rc = httpd_send_binary(fd, 200, "image/jpeg", jpeg, (int)len);
	free(jpeg);
	return rc;
}

static int handle_status(int fd, const HttpRequest *req, void *ctx)
{
	char json[1024];
	size_t n = 0;

	(void)req;
	(void)ctx;
	json[n++] = '{';
	n += live_stream_status(json + n, sizeof(json) - n);
	pthread_mutex_lock(&g_stat_mu);
	/* g_in and the venc host were checked to hold no quote or
	 * backslash when they were read. */
	(void)snprintf(json + n, sizeof(json) - n,
		",\"waiting_key\":%s,\"input\":\"%s\",\"packets\":%llu,"
		"\"lost\":%llu,\"other\":%llu,\"frames\":%llu,\"spoiled\":%llu,"
		"\"restarts\":%llu,\"ch1\":\"%s\",\"ch1_wakes\":%u,"
		"\"ch1_sleeps\":%u,\"ch1_failed\":%u,\"venc_host\":\"%s\","
		"\"venc_port\":%s}",
		live_stream_needs_key() ? "true" : "false", g_in,
		(unsigned long long)g_stat.packets, (unsigned long long)g_stat.lost,
		(unsigned long long)g_stat.other, (unsigned long long)g_stat.frames,
		(unsigned long long)g_stat.spoiled,
		(unsigned long long)g_stat.restarts, g_stat.ch1, g_stat.ch1_wakes,
		g_stat.ch1_sleeps, g_stat.ch1_failed, g_venc_host,
		g_venc_host[0] ? g_venc_port : "0");
	pthread_mutex_unlock(&g_stat_mu);
	return httpd_send_ok(fd, json);
}

/* ── The RTP input ───────────────────────────────────────────────────── */

static int open_input(void)
{
	struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
	struct addrinfo hints = { .ai_family = AF_INET,
		.ai_socktype = SOCK_DGRAM, .ai_flags = AI_PASSIVE };
	struct addrinfo *ai = NULL;
	const char *colon = strrchr(g_in + 6, ':');
	int buf = RECEIVE_BUFFER, fd, rc;
	char host[64];

	if (strncmp(g_in, "udp://", 6) != 0 || !colon ||
	    (size_t)(colon - (g_in + 6)) >= sizeof(host))
		return -1;
	memcpy(host, g_in + 6, (size_t)(colon - (g_in + 6)));
	host[colon - (g_in + 6)] = 0;
	if (getaddrinfo(host[0] ? host : NULL, colon + 1, &hints, &ai) != 0)
		return -1;
	/* No SO_REUSEADDR: on a port another receiver holds, the packets
	 * would come here and no longer reach it. */
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	rc = fd >= 0 ? bind(fd, ai->ai_addr, ai->ai_addrlen) : -1;
	freeaddrinfo(ai);
	if (rc != 0) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	return fd;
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
	unsigned unchecked = 0;
	int idle = 1;

	h265_depay_init(&depay, RTP_PT_H265, LIVE_STREAM_MAX_FRAME);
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
		g_stat.restarts = depay.restarts;
		pthread_mutex_unlock(&g_stat_mu);
	}
	h265_depay_free(&depay);
}

/* ── main ────────────────────────────────────────────────────────────── */

static void usage(void)
{
	fprintf(stderr,
		"waybeam_liveview %s — the camera's video in a browser\n\n"
		"  --in URI     where venc sends ch1: udp://[ADDR]:PORT\n"
		"               (default udp://127.0.0.1:5603)\n"
		"  --venc URL   venc's HTTP API, to wake and sleep ch1 and for\n"
		"               snapshots: http://HOST[:PORT], or none\n"
		"               (default http://127.0.0.1:80)\n"
		"  --port N     the port of the page (default 8081)\n"
		"  --bind ADDR  the address of the page (default all)\n",
		LIVEVIEW_VERSION);
}

/* No quote or backslash: the string goes into /status as it is. */
static int plain(const char *s)
{
	return strpbrk(s, "\"\\") == NULL;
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
	if (!plain(url))
		return -1;
	if (strncmp(url, "http://", 7) == 0)
		host += 7;
	n = strcspn(host, "/");
	colon = memchr(host, ':', n);
	if (colon) {
		size_t pn = n - (size_t)(colon + 1 - host);

		if (pn == 0 || pn >= sizeof(g_venc_port) || colon[1] == '0' ||
		    strspn(colon + 1, "0123456789") < pn)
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
	struct in_addr bind_addr = { .s_addr = htonl(INADDR_ANY) };
	pthread_t ch1;
	unsigned port = 8081;
	int fd, r = 0, ch1_started = 0;

	for (int i = 1; i < argc; i++) {
		const char *val = i + 1 < argc ? argv[i + 1] : NULL;

		if (val && strcmp(argv[i], "--in") == 0 &&
		    strlen(val) < sizeof(g_in) && plain(val)) {
			strcpy(g_in, val);
		} else if (val && strcmp(argv[i], "--venc") == 0 && parse_venc(val) == 0) {
			;
		} else if (val && strcmp(argv[i], "--port") == 0 &&
		           (port = (unsigned)atoi(val)) > 0 && port < 65536) {
			;
		} else if (val && strcmp(argv[i], "--bind") == 0 &&
		           inet_pton(AF_INET, val, &bind_addr) == 1) {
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
	if (live_stream_start() != 0) {
		fprintf(stderr, "[liveview] cannot start a thread\n");
		return 1;
	}
	if (g_venc_host[0]) {
		pthread_condattr_t a;

		/* Timeouts on the monotonic clock: a camera without an RTC
		 * steps its wall clock at the first NTP sync. */
		pthread_condattr_init(&a);
		pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
		pthread_cond_destroy(&g_ch1_cv);
		pthread_cond_init(&g_ch1_cv, &a);
		pthread_condattr_destroy(&a);
		if (pthread_create(&ch1, NULL, ch1_thread, NULL) != 0) {
			fprintf(stderr, "[liveview] cannot start a thread\n");
			return 1;
		}
		ch1_started = 1;
	}
	r |= venc_httpd_route("GET", "/stream.h265", handle_stream, NULL);
	r |= venc_httpd_route("GET", "/snapshot.jpg", handle_snapshot, NULL);
	r |= venc_httpd_route("GET", "/status", handle_status, NULL);
	r |= liveview_page_register();
	if (r != 0 || venc_httpd_start_on(bind_addr.s_addr, (uint16_t)port) != 0)
		return 1;
	fprintf(stderr, "[liveview] %s: ch1 from %s, venc at %s%s%s, page on %s:%u\n",
		LIVEVIEW_VERSION, g_in, g_venc_host[0] ? g_venc_host : "none",
		g_venc_host[0] ? ":" : "", g_venc_host[0] ? g_venc_port : "",
		inet_ntoa(bind_addr), port);

	receive_loop(fd);

	venc_httpd_stop();
	live_stream_stop();
	if (ch1_started) {
		pthread_mutex_lock(&g_ch1_mu);
		pthread_cond_signal(&g_ch1_cv);
		pthread_mutex_unlock(&g_ch1_mu);
		pthread_join(ch1, NULL);
	}
	close(fd);
	return 0;
}
