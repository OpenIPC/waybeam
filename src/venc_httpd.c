#include "venc_httpd.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ── Header parsing helpers ──────────────────────────────────────────── */

int httpd_parse_content_length(const char *headers_start,
	const char *headers_end)
{
	int content_len = 0;
	const char *p = headers_start;
	while (p && p < headers_end) {
		if (strncasecmp(p, "content-length:", 15) == 0) {
			const char *v = p + 15;
			while (*v == ' ' || *v == '\t') v++;
			content_len = atoi(v);
			if (content_len < 0) content_len = 0;
			if (content_len >= HTTPD_MAX_BODY)
				content_len = HTTPD_MAX_BODY - 1;
			return content_len;
		}
		const char *next = strstr(p, "\r\n");
		if (!next) break;
		p = next + 2;
	}
	return 0;
}

/* ── Route table ─────────────────────────────────────────────────────── */

typedef struct {
	char method[HTTPD_MAX_METHOD];
	char path_prefix[HTTPD_MAX_PATH];
	httpd_handler_fn handler;
	void *ctx;
} HttpRoute;

static HttpRoute g_routes[HTTPD_MAX_ROUTES];
static int g_route_count = 0;

int venc_httpd_route(const char *method, const char *path_prefix,
	httpd_handler_fn handler, void *ctx)
{
	if (g_route_count >= HTTPD_MAX_ROUTES) {
		fprintf(stderr, "[httpd] ERROR: route table full\n");
		return -1;
	}
	HttpRoute *r = &g_routes[g_route_count++];
	snprintf(r->method, sizeof(r->method), "%s", method);
	snprintf(r->path_prefix, sizeof(r->path_prefix), "%s", path_prefix);
	r->handler = handler;
	r->ctx = ctx;
	return 0;
}

/* ── Response helpers ────────────────────────────────────────────────── */

static int write_socket_all(int fd, const char *buf, int len)
{
	int total = 0;

	while (total < len) {
		int n = (int)send(fd, buf + total, (size_t)(len - total),
			MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		total += n;
	}

	return 0;
}

static int send_response(int fd, int status, const char *status_text,
	const char *content_type, const char *body, int body_len)
{
	char header[512];
	int hlen = snprintf(header, sizeof(header),
		"HTTP/1.0 %d %s\r\n"
		"Content-Type: %s\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n"
		"\r\n",
		status, status_text, content_type, body_len);

	if (write_socket_all(fd, header, hlen) != 0)
		return -1;
	if (write_socket_all(fd, body, body_len) != 0)
		return -1;

	return 0;
}

static const char *status_text(int code)
{
	switch (code) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 409: return "Conflict";
	case 500: return "Internal Server Error";
	case 501: return "Not Implemented";
	default:  return "Unknown";
	}
}

/* ── Control socket reply ────────────────────────────────────────────── */

/* The fd the control thread passes to a handler.  httpd_send_json() answers it
 * with a datagram; every other helper fails at its first send() (EBADF), so a
 * route that is not JSON sends nothing. */
#define HTTPD_CTL_FD     (-2)

#define CTL_ID_MAX       16
#define CTL_REPLY_MAX    65536
/* The longest valid request: id, space, path, '?', query. */
#define CTL_REQUEST_MAX  (CTL_ID_MAX + 1 + (HTTPD_MAX_PATH - 1) + 1 + \
	(HTTPD_MAX_QUERY - 1))

static struct {
	int fd;                     /* -1 = no control socket */
	int running;
	pthread_t thread;
	struct sockaddr_un addr;
	dev_t dev;                  /* the file bind() made */
	ino_t ino;
	/* The request in hand; control thread only. */
	struct sockaddr_un peer;
	socklen_t peer_len;
	char id[CTL_ID_MAX + 2];    /* "<id> ", or "" */
	int replied;
	int drop_logged;
} g_ctl = { .fd = -1 };

/* Never blocks: a client that does not read loses its reply. */
static int ctl_send_json(int status, const char *json)
{
	char prefix[CTL_ID_MAX + 16];
	struct iovec iov[2];
	struct msghdr msg;
	int plen;

	if (g_ctl.replied)
		return -1;
	g_ctl.replied = 1;

	plen = snprintf(prefix, sizeof(prefix), "%s%d ", g_ctl.id, status);
	if ((size_t)plen + strlen(json) > CTL_REPLY_MAX) {
		json = "{\"ok\":false,\"error\":{\"code\":\"too_large\","
			"\"message\":\"reply exceeds 64 KiB; use HTTP\"}}";
		plen = snprintf(prefix, sizeof(prefix), "%s413 ", g_ctl.id);
	}

	/* An unbound client has no address to answer. */
	if (g_ctl.peer_len <= sizeof(sa_family_t))
		return 0;

	iov[0].iov_base = prefix;
	iov[0].iov_len = (size_t)plen;
	iov[1].iov_base = (void *)(uintptr_t)json;
	iov[1].iov_len = strlen(json);
	memset(&msg, 0, sizeof(msg));
	msg.msg_name = &g_ctl.peer;
	msg.msg_namelen = g_ctl.peer_len;
	msg.msg_iov = iov;
	msg.msg_iovlen = 2;
	if (sendmsg(g_ctl.fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0)
		return 0;
	if (errno == EAGAIN && !g_ctl.drop_logged) {
		g_ctl.drop_logged = 1;
		fprintf(stderr, "[httpd] control socket: reply dropped, a "
			"client is not reading (logged once)\n");
	}
	return -1;
}

int httpd_send_json(int client_fd, int status_code, const char *json_str)
{
	if (client_fd == HTTPD_CTL_FD)
		return ctl_send_json(status_code, json_str);
	return send_response(client_fd, status_code, status_text(status_code),
		"application/json", json_str, (int)strlen(json_str));
}

int httpd_send_text(int client_fd, int status_code, const char *text_str)
{
	return send_response(client_fd, status_code, status_text(status_code),
		"text/plain; charset=utf-8", text_str, (int)strlen(text_str));
}

int httpd_send_html(int client_fd, int status_code, const char *html_str)
{
	return send_response(client_fd, status_code, status_text(status_code),
		"text/html; charset=utf-8", html_str, (int)strlen(html_str));
}

int httpd_send_html_gz(int client_fd, int status_code,
	const void *gz_data, int gz_len)
{
	char header[512];
	int hlen = snprintf(header, sizeof(header),
		"HTTP/1.0 %d %s\r\n"
		"Content-Type: text/html; charset=utf-8\r\n"
		"Content-Encoding: gzip\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n"
		"\r\n",
		status_code, status_text(status_code), gz_len);
	if (write_socket_all(client_fd, header, hlen) != 0)
		return -1;
	if (write_socket_all(client_fd, (const char *)gz_data, gz_len) != 0)
		return -1;
	return 0;
}

int httpd_send_binary(int client_fd, int status_code,
	const char *content_type, const void *data, int len)
{
	if (!content_type || !data || len < 0)
		return -1;
	return send_response(client_fd, status_code,
		status_text(status_code), content_type,
		(const char *)data, len);
}

int httpd_send_ok(int client_fd, const char *data_json)
{
	char buf[2048];
	int len;
	if (data_json && data_json[0]) {
		len = snprintf(buf, sizeof(buf),
			"{\"ok\":true,\"data\":%s}", data_json);
	} else {
		len = snprintf(buf, sizeof(buf), "{\"ok\":true}");
	}
	if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
	return httpd_send_json(client_fd, 200, buf);
}

int httpd_send_error(int client_fd, int status_code,
	const char *code, const char *message)
{
	char buf[1024];
	int len = snprintf(buf, sizeof(buf),
		"{\"ok\":false,\"error\":{\"code\":\"%s\",\"message\":\"%s\"}}",
		code ? code : "internal_error",
		message ? message : "unknown error");
	if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
	return httpd_send_json(client_fd, status_code, buf);
}

/* ── Query string + file streaming helpers ───────────────────────────── */

static int hex_nibble(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

int httpd_query_param(const HttpRequest *req, const char *key,
	char *out, size_t out_sz)
{
	if (!req || !key || !out || out_sz == 0)
		return -1;

	size_t klen = strlen(key);
	const char *q = req->query;
	while (q && *q) {
		if (*q == '&') { q++; continue; }
		int match = (strncmp(q, key, klen) == 0) &&
			(q[klen] == '=' || q[klen] == '&' || q[klen] == '\0');
		const char *val_start = NULL;
		if (match) {
			val_start = (q[klen] == '=') ? q + klen + 1 : q + klen;
			size_t i = 0;
			while (*val_start && *val_start != '&' && i < out_sz - 1) {
				if (*val_start == '+') {
					out[i++] = ' ';
					val_start++;
				} else if (*val_start == '%' &&
				           val_start[1] && val_start[2]) {
					int hi = hex_nibble((unsigned char)val_start[1]);
					int lo = hex_nibble((unsigned char)val_start[2]);
					if (hi >= 0 && lo >= 0) {
						out[i++] = (char)((hi << 4) | lo);
						val_start += 3;
					} else {
						out[i++] = *val_start++;
					}
				} else {
					out[i++] = *val_start++;
				}
			}
			out[i] = '\0';
			return 0;
		}
		/* advance to next '&' */
		while (*q && *q != '&') q++;
	}
	return -1;
}

int httpd_send_file(int client_fd, const char *path,
	const char *content_type, const char *download_name)
{
	if (!path || !content_type)
		return -1;

	int file_fd = open(path, O_RDONLY);
	if (file_fd < 0) {
		int status = (errno == ENOENT) ? 404 : 500;
		const char *code = (errno == ENOENT) ? "not_found" : "internal_error";
		const char *msg = (errno == ENOENT) ? "file not found" :
			"cannot open file";
		return httpd_send_error(client_fd, status, code, msg);
	}

	struct stat st;
	if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(file_fd);
		return httpd_send_error(client_fd, 400, "invalid_request",
			"not a regular file");
	}

	char header[768];
	int hlen;
	if (download_name && download_name[0]) {
		/* Content-Disposition with a percent-encoded filename so that
		 * unusual characters cannot break out of the header quoting. */
		char enc[256];
		size_t ei = 0;
		for (const unsigned char *p = (const unsigned char *)download_name;
		     *p && ei + 4 < sizeof(enc); p++) {
			if (isalnum(*p) || *p == '.' || *p == '_' || *p == '-')
				enc[ei++] = (char)*p;
			else
				ei += (size_t)snprintf(enc + ei, sizeof(enc) - ei,
					"%%%02X", *p);
		}
		enc[ei] = '\0';
		hlen = snprintf(header, sizeof(header),
			"HTTP/1.0 200 OK\r\n"
			"Content-Type: %s\r\n"
			"Content-Length: %lld\r\n"
			"Content-Disposition: attachment; filename*=UTF-8''%s\r\n"
			"Cache-Control: no-store\r\n"
			"Connection: close\r\n"
			"\r\n",
			content_type, (long long)st.st_size, enc);
	} else {
		hlen = snprintf(header, sizeof(header),
			"HTTP/1.0 200 OK\r\n"
			"Content-Type: %s\r\n"
			"Content-Length: %lld\r\n"
			"Connection: close\r\n"
			"\r\n",
			content_type, (long long)st.st_size);
	}

	if (write_socket_all(client_fd, header, hlen) != 0) {
		close(file_fd);
		return -1;
	}

	char buf[16384];
	for (;;) {
		ssize_t n = read(file_fd, buf, sizeof(buf));
		if (n == 0) break;
		if (n < 0) {
			if (errno == EINTR) continue;
			close(file_fd);
			return -1;
		}
		if (write_socket_all(client_fd, buf, (int)n) != 0) {
			close(file_fd);
			return -1;
		}
	}
	close(file_fd);
	return 0;
}

/* ── Request parsing ─────────────────────────────────────────────────── */

static int parse_request(int fd, HttpRequest *req)
{
	memset(req, 0, sizeof(*req));

	/* Read the full request into a buffer.  HTTP/1.0, small payloads. */
	char raw[HTTPD_MAX_BODY + 2048];
	int total = 0;
	while (total < (int)sizeof(raw) - 1) {
		int n = (int)read(fd, raw + total, (size_t)(sizeof(raw) - 1 - (size_t)total));
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;
		total += n;
		/* Check for end of headers (body handled via Content-Length) */
		if (total >= 4 && memmem(raw, (size_t)total, "\r\n\r\n", 4))
			break;
	}
	if (total <= 0) return -1;
	raw[total] = '\0';

	/* Parse request line: METHOD /path?query HTTP/1.x */
	char *line_end = strstr(raw, "\r\n");
	if (!line_end) return -1;
	*line_end = '\0';

	char *sp1 = strchr(raw, ' ');
	if (!sp1) return -1;
	*sp1 = '\0';
	size_t mlen = (size_t)(sp1 - raw);
	if (mlen >= sizeof(req->method))
		mlen = sizeof(req->method) - 1;
	memcpy(req->method, raw, mlen);
	req->method[mlen] = '\0';

	char *uri = sp1 + 1;
	char *sp2 = strchr(uri, ' ');
	if (sp2) *sp2 = '\0';

	/* Split URI into path and query */
	char *qmark = strchr(uri, '?');
	if (qmark) {
		*qmark = '\0';
		snprintf(req->query, sizeof(req->query), "%s", qmark + 1);
	}
	snprintf(req->path, sizeof(req->path), "%s", uri);

	/* Parse Content-Length and read body if present */
	char *headers_start = line_end + 2;
	char *body_start = strstr(headers_start, "\r\n\r\n");
	if (body_start) {
		body_start += 4;
		int content_len =
			httpd_parse_content_length(headers_start, body_start - 2);

		/* Copy what we already have */
		int already = total - (int)(body_start - raw);
		if (already < 0) already = 0;
		if (already > content_len) already = content_len;
		if (already > 0)
			memcpy(req->body, body_start, (size_t)already);

		/* Read remaining body if needed */
		while (already < content_len) {
			int n = (int)read(fd, req->body + already,
				(size_t)(content_len - already));
			if (n < 0 && errno == EINTR) continue;
			if (n <= 0) break;
			already += n;
		}
		req->body_len = already;
		req->body[already] = '\0';
	}

	return 0;
}

/* ── Route dispatch ──────────────────────────────────────────────────── */

static void dispatch(int client_fd, const HttpRequest *req)
{
	for (int i = 0; i < g_route_count; i++) {
		HttpRoute *r = &g_routes[i];
		if (strcmp(req->method, r->method) != 0)
			continue;
		size_t pfx_len = strlen(r->path_prefix);
		if (strncmp(req->path, r->path_prefix, pfx_len) != 0)
			continue;
		/* Prefix matches — only if path ends here or continues with / or ? */
		char next = req->path[pfx_len];
		if (next != '\0' && next != '/' && next != '?')
			continue;
		r->handler(client_fd, req, r->ctx);
		return;
	}

	httpd_send_error(client_fd, 404, "not_found", "no matching route");
}

/* ── Pause gate ──────────────────────────────────────────────────────── */

/* g_dispatch_mu is held for the duration of dispatch(), by the HTTP worker
 * and by the control socket's thread.
 * Pause raises the g_paused depth under the same mutex, which (a) changes
 * it atomically with respect to a worker checking it, and (b) blocks
 * pause() until the in-flight handler finishes — that's the drain.
 * Resume lowers the depth; dispatch runs again at 0.
 *
 * At most one dispatch is in flight, over both transports: the handlers
 * rely on that, and it lets a plain mutex do the drain (no refcount). */
static pthread_mutex_t g_dispatch_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_paused = 0;   /* pause depth: pauses nest */

static void send_paused(int client_fd)
{
	httpd_send_error(client_fd, 503, "paused",
		"service paused for pipeline reinit, retry");
}

/* ── Server thread ───────────────────────────────────────────────────── */

static int g_listen_fd = -1;
static pthread_t g_thread;
static int g_running = 0;

static void *httpd_thread(void *arg)
{
	(void)arg;

	while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
		struct sockaddr_in client_addr;
		socklen_t addr_len = sizeof(client_addr);
		int listen_fd = __atomic_load_n(&g_listen_fd, __ATOMIC_ACQUIRE);
		/* accept4 + SOCK_CLOEXEC: if SIGHUP-respawn fires while a
		 * client is mid-request, the inherited client fd would be
		 * orphaned in the new image (no thread reading it).  Bounded
		 * by the 2 s SO_RCVTIMEO below, but free hygiene. */
		int client_fd = listen_fd >= 0 ?
			accept4(listen_fd, (struct sockaddr *)&client_addr,
				&addr_len, SOCK_CLOEXEC) : -1;
		if (client_fd < 0) {
			if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) && errno != EINTR)
				fprintf(stderr, "[httpd] accept error: %s\n", strerror(errno));
			continue;
		}

		/* Set a read timeout so we don't hang on slow/malformed clients */
		struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
		setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

		HttpRequest req;
		if (parse_request(client_fd, &req) == 0) {
			pthread_mutex_lock(&g_dispatch_mu);
			if (g_paused) {
				pthread_mutex_unlock(&g_dispatch_mu);
				send_paused(client_fd);
			} else {
				/* Hold g_dispatch_mu across the entire dispatch so a
				 * concurrent venc_httpd_pause() drains in-flight work
				 * before returning. */
				dispatch(client_fd, &req);
				pthread_mutex_unlock(&g_dispatch_mu);
			}
		}

		close(client_fd);
	}

	return NULL;
}

/* ── Control socket ──────────────────────────────────────────────────── */

/* "[<id> ]<path>[?<query>]" into req and g_ctl.id.  n is the datagram's real
 * length, which may exceed what buf holds (CTL_REQUEST_MAX, plus a NUL). */
static int ctl_parse(char *buf, size_t n, HttpRequest *req)
{
	size_t len = n > CTL_REQUEST_MAX ? CTL_REQUEST_MAX : n;
	char *path = buf;
	char *query;

	memset(req, 0, sizeof(*req));
	g_ctl.id[0] = '\0';
	buf[len] = '\0';

	if (buf[0] != '/') {
		size_t id_len = strspn(buf, "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
			"abcdefghijklmnopqrstuvwxyz0123456789_-");

		if (id_len == 0 || id_len > CTL_ID_MAX || buf[id_len] != ' ')
			return -1;
		path = buf + id_len + 1;
		memcpy(g_ctl.id, buf, id_len + 1);
		g_ctl.id[id_len + 1] = '\0';
	}
	if (n > CTL_REQUEST_MAX || path[0] != '/')
		return -1;
	for (const char *c = path; c < buf + len; c++) {
		if (*c <= ' ' || *c > '~')
			return -1;
	}

	query = strchr(path, '?');
	if (query)
		*query++ = '\0';
	else
		query = buf + len;
	if (strlen(path) >= sizeof(req->path) ||
	    strlen(query) >= sizeof(req->query))
		return -1;
	memcpy(req->method, "GET", sizeof("GET"));
	memcpy(req->path, path, strlen(path) + 1);
	memcpy(req->query, query, strlen(query) + 1);
	return 0;
}

static void *ctl_thread(void *arg)
{
	struct pollfd pfd = { .fd = g_ctl.fd, .events = POLLIN };

	(void)arg;
	while (__atomic_load_n(&g_ctl.running, __ATOMIC_ACQUIRE)) {
		char buf[CTL_REQUEST_MAX + 1];
		HttpRequest req;
		ssize_t n;
		int valid;

		/* The timeout is how a stop is noticed. */
		if (poll(&pfd, 1, 200) <= 0)
			continue;
		g_ctl.peer_len = sizeof(g_ctl.peer);
		n = recvfrom(g_ctl.fd, buf, CTL_REQUEST_MAX,
			MSG_DONTWAIT | MSG_TRUNC,
			(struct sockaddr *)&g_ctl.peer, &g_ctl.peer_len);
		if (n < 0)
			continue;
		/* A path that fills sun_path is reported one byte longer, and
		 * sendmsg() refuses that length. */
		if (g_ctl.peer_len > sizeof(g_ctl.peer))
			g_ctl.peer_len = sizeof(g_ctl.peer);
		valid = ctl_parse(buf, (size_t)n, &req) == 0;
		g_ctl.replied = 0;

		/* The reply goes out before the lock is released, so a request
		 * that restarts venc is answered before pause() returns. */
		pthread_mutex_lock(&g_dispatch_mu);
		if (g_paused)
			send_paused(HTTPD_CTL_FD);
		else if (!valid)
			httpd_send_error(HTTPD_CTL_FD, 400, "invalid_request",
				"expected [<id> ]<path>[?<query>]");
		else
			dispatch(HTTPD_CTL_FD, &req);
		if (!g_ctl.replied)
			httpd_send_error(HTTPD_CTL_FD, 415, "not_json",
				"route does not answer JSON; use HTTP");
		pthread_mutex_unlock(&g_dispatch_mu);
	}
	return NULL;
}

/* Clear the way for bind(): remove a socket nobody has open (a crash leaves
 * one), and refuse anything else. */
static int ctl_claim_path(const struct sockaddr_un *addr)
{
	struct stat st;
	int fd, err;

	if (lstat(addr->sun_path, &st) != 0)
		return 0;   /* nothing there; any other fault shows in bind() */
	if (!S_ISSOCK(st.st_mode)) {
		fprintf(stderr, "[httpd] control socket: %s exists and is not "
			"a socket\n", addr->sun_path);
		return -1;
	}
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		fprintf(stderr, "[httpd] control socket error: %s\n",
			strerror(errno));
		return -1;
	}
	err = connect(fd, (const struct sockaddr *)addr, sizeof(*addr)) == 0 ?
		0 : errno;
	close(fd);
	if (err != ECONNREFUSED) {
		fprintf(stderr, "[httpd] control socket: %s is in use\n",
			addr->sun_path);
		return -1;
	}
	if (unlink(addr->sun_path) != 0) {
		fprintf(stderr, "[httpd] control socket: cannot remove stale "
			"%s: %s\n", addr->sun_path, strerror(errno));
		return -1;
	}
	return 0;
}

int venc_httpd_ctl_start(const char *path)
{
	int sndbuf = 1024 * 1024;
	struct stat st;
	int fd;

	if (!path || !path[0])
		return 0;
	if (g_ctl.fd >= 0) {
		fprintf(stderr, "[httpd] control socket already open\n");
		return -1;
	}
	if (path[0] != '/' || strlen(path) >= sizeof(g_ctl.addr.sun_path)) {
		fprintf(stderr, "[httpd] control socket: path must be absolute "
			"and at most %zu bytes\n",
			sizeof(g_ctl.addr.sun_path) - 1);
		return -1;
	}
	memset(&g_ctl.addr, 0, sizeof(g_ctl.addr));
	g_ctl.addr.sun_family = AF_UNIX;
	memcpy(g_ctl.addr.sun_path, path, strlen(path) + 1);
	if (ctl_claim_path(&g_ctl.addr) != 0)
		return -1;

	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		fprintf(stderr, "[httpd] control socket error: %s\n",
			strerror(errno));
		return -1;
	}
	/* Every client's unread replies count against this one buffer, and the
	 * kernel does not limit the share of a client that connect()ed.  Large,
	 * so that one which stops reading takes long to silence the others.  A
	 * limit, not an allocation; FORCE (root) passes net.core.wmem_max. */
	if (setsockopt(fd, SOL_SOCKET, SO_SNDBUFFORCE, &sndbuf,
	    sizeof(sndbuf)) != 0)
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf,
			sizeof(sndbuf));
	if (bind(fd, (struct sockaddr *)&g_ctl.addr, sizeof(g_ctl.addr)) != 0) {
		fprintf(stderr, "[httpd] control socket bind %s: %s\n", path,
			strerror(errno));
		close(fd);
		return -1;
	}
	if (chmod(path, 0660) != 0 || lstat(path, &st) != 0) {
		fprintf(stderr, "[httpd] control socket %s: %s\n", path,
			strerror(errno));
		goto fail;
	}
	g_ctl.dev = st.st_dev;
	g_ctl.ino = st.st_ino;
	g_ctl.fd = fd;
	__atomic_store_n(&g_ctl.running, 1, __ATOMIC_RELEASE);
	if (pthread_create(&g_ctl.thread, NULL, ctl_thread, NULL) != 0) {
		fprintf(stderr, "[httpd] control socket: no thread\n");
		g_ctl.fd = -1;
		goto fail;
	}
	fprintf(stderr, "[httpd] control socket %s\n", path);
	return 0;

fail:
	(void)unlink(path);
	close(fd);
	return -1;
}

static void ctl_stop(void)
{
	struct stat st;

	if (g_ctl.fd < 0)
		return;
	__atomic_store_n(&g_ctl.running, 0, __ATOMIC_RELEASE);
	pthread_join(g_ctl.thread, NULL);
	/* Only our own file: someone may have replaced it.  Before close(),
	 * while our inode number cannot be reused. */
	if (lstat(g_ctl.addr.sun_path, &st) == 0 &&
	    st.st_dev == g_ctl.dev && st.st_ino == g_ctl.ino)
		(void)unlink(g_ctl.addr.sun_path);
	close(g_ctl.fd);
	g_ctl.fd = -1;
}

/* ── Public API ──────────────────────────────────────────────────────── */

int venc_httpd_start(uint16_t port)
{
	return venc_httpd_start_on(htonl(INADDR_ANY), port);
}

int venc_httpd_start_on(uint32_t bind_addr, uint16_t port)
{
	if (g_running) {
		fprintf(stderr, "[httpd] already running\n");
		return -1;
	}

	g_listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (g_listen_fd < 0) {
		fprintf(stderr, "[httpd] socket error: %s\n", strerror(errno));
		return -1;
	}

	int opt = 1;
	setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = bind_addr;
	addr.sin_port = htons(port);

	if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "[httpd] bind port %u error: %s\n", port, strerror(errno));
		close(g_listen_fd);
		g_listen_fd = -1;
		return -1;
	}

	if (listen(g_listen_fd, 4) < 0) {
		fprintf(stderr, "[httpd] listen error: %s\n", strerror(errno));
		close(g_listen_fd);
		g_listen_fd = -1;
		return -1;
	}

	__atomic_store_n(&g_running, 1, __ATOMIC_RELEASE);
	if (pthread_create(&g_thread, NULL, httpd_thread, NULL) != 0) {
		fprintf(stderr, "[httpd] pthread_create error: %s\n", strerror(errno));
		__atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
		close(g_listen_fd);
		g_listen_fd = -1;
		return -1;
	}

	fprintf(stderr, "[httpd] listening on port %u\n", port);
	return 0;
}

void venc_httpd_stop(void)
{
	/* First: it may be open although the HTTP port did not bind. */
	ctl_stop();

	if (!__atomic_load_n(&g_running, __ATOMIC_ACQUIRE))
		return;

	__atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);

	/* Close the listen socket to unblock accept() */
	{
		int fd = __atomic_exchange_n(&g_listen_fd, -1, __ATOMIC_ACQ_REL);
		if (fd >= 0) {
			shutdown(fd, SHUT_RDWR);
			close(fd);
		}
	}

	/* Detach instead of join — on some embedded kernels, closing the listen
	 * fd does not reliably unblock accept() in another thread, which would
	 * cause pthread_join to hang and block the entire shutdown sequence. */
	pthread_detach(g_thread);
	fprintf(stderr, "[httpd] stopped\n");
}

void venc_httpd_pause(void)
{
	pthread_mutex_lock(&g_dispatch_mu);
	g_paused++;
	pthread_mutex_unlock(&g_dispatch_mu);
}

void venc_httpd_resume(void)
{
	pthread_mutex_lock(&g_dispatch_mu);
	if (g_paused > 0)
		g_paused--;
	pthread_mutex_unlock(&g_dispatch_mu);
}
