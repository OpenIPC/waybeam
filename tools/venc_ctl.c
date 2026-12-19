/* venc_ctl — client for venc's control socket (system.ctlSocket), and the
 * bench that compares it with HTTP.
 *
 * The protocol is in documentation/HTTP_API_CONTRACT.md, "Control Socket
 * Transport". */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SOCKET "/var/run/waybeam.ctl"
#define REPLY_MAX 65536
#define TIMEOUT_SEC 5

static char g_reply[REPLY_MAX + 1];

static uint32_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)((uint64_t)ts.tv_sec * 1000000u +
		(uint64_t)ts.tv_nsec / 1000u);
}

static int set_timeouts(int fd)
{
	struct timeval tv = { .tv_sec = TIMEOUT_SEC };

	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
		return -1;
	return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int ctl_open(const char *path)
{
	struct sockaddr_un addr;
	int fd;

	if (strlen(path) >= sizeof(addr.sun_path)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	/* Autobind: venc can only answer a socket that has an address. */
	if (bind(fd, (struct sockaddr *)&addr, sizeof(sa_family_t)) != 0 ||
	    set_timeouts(fd) != 0)
		goto fail;
	memcpy(addr.sun_path, path, strlen(path) + 1);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
		goto fail;
	return fd;

fail:
	close(fd);
	return -1;
}

/* One round trip.  Returns the status and leaves "<status> <json>" in
 * g_reply, or -1. */
static int ctl_request(int fd, const char *target)
{
	static unsigned seq;
	char request[1024];
	char id[16];
	int id_len = snprintf(id, sizeof(id), "%u ", ++seq);
	int len = snprintf(request, sizeof(request), "%s%s", id, target);

	if (len >= (int)sizeof(request)) {
		errno = EMSGSIZE;
		return -1;
	}
	if (send(fd, request, (size_t)len, 0) != len)
		return -1;
	for (;;) {
		ssize_t n = recv(fd, g_reply, REPLY_MAX, 0);

		if (n < 0)
			return -1;
		g_reply[n] = '\0';
		/* Anything else is a late reply to a request that timed out. */
		if (strncmp(g_reply, id, (size_t)id_len) == 0) {
			memmove(g_reply, g_reply + id_len,
				(size_t)(n - id_len) + 1);
			return atoi(g_reply);
		}
	}
}

static int http_request(const struct sockaddr_in *addr, const char *target)
{
	char request[1024];
	size_t used = 0;
	int status = -1;
	int len = snprintf(request, sizeof(request),
		"GET %s HTTP/1.0\r\n\r\n", target);
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	if (len >= (int)sizeof(request) || set_timeouts(fd) != 0 ||
	    connect(fd, (const struct sockaddr *)addr, sizeof(*addr)) != 0 ||
	    send(fd, request, (size_t)len, MSG_NOSIGNAL) != len)
		goto out;
	for (;;) {
		ssize_t n = recv(fd, g_reply + used, REPLY_MAX - used, 0);

		if (n < 0)
			goto out;
		if (n == 0)
			break;
		used += (size_t)n;
	}
	g_reply[used] = '\0';
	if (sscanf(g_reply, "HTTP/%*u.%*u %d", &status) != 1)
		status = -1;
out:
	close(fd);
	return status;
}

static int parse_http_addr(const char *text, struct sockaddr_in *addr)
{
	char host[64];
	unsigned port = 80;

	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	if (sscanf(text, "%63[0-9.]:%u", host, &port) < 1 || port > 65535 ||
	    inet_pton(AF_INET, host, &addr->sin_addr) != 1)
		return -1;
	addr->sin_port = htons((uint16_t)port);
	return 0;
}

static int compare_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x > y) - (x < y);
}

static void summary(const char *name, uint32_t *us, unsigned n, unsigned bad)
{
	qsort(us, n, sizeof(*us), compare_u32);
	fprintf(stderr, "%-6s n=%u not-200=%u p50=%u p99=%u max=%u us\n", name,
		n, bad, us[(n - 1) / 2], us[(n * 99 + 99) / 100 - 1],
		us[n - 1]);
}

/* Round trips on both transports, taken in turn so that a change in load
 * falls on both.  Raw lines on stdout, the summary on stderr.  A request that
 * fails counts with the time it took. */
static int bench(int fd, const struct sockaddr_in *http, unsigned n,
	char *const *targets, int target_count)
{
	uint32_t *ctl_us = calloc(n, sizeof(*ctl_us));
	uint32_t *http_us = calloc(n, sizeof(*http_us));
	unsigned ctl_bad = 0, http_bad = 0;

	if (!ctl_us || !http_us) {
		free(ctl_us);
		free(http_us);
		return 1;
	}
	for (unsigned i = 0; i < n; i++) {
		const char *target = targets[i % (unsigned)target_count];
		uint32_t start = now_us();
		int status = ctl_request(fd, target);

		ctl_us[i] = now_us() - start;
		ctl_bad += status != 200;
		printf("%u socket %d %u\n", i, status, ctl_us[i]);
		if (!http)
			continue;
		start = now_us();
		status = http_request(http, target);
		http_us[i] = now_us() - start;
		http_bad += status != 200;
		printf("%u http %d %u\n", i, status, http_us[i]);
	}
	summary("socket", ctl_us, n, ctl_bad);
	if (http)
		summary("http", http_us, n, http_bad);
	free(ctl_us);
	free(http_us);
	return ctl_bad || http_bad;
}

static int usage(void)
{
	fprintf(stderr,
		"Usage: venc_ctl [--socket PATH] TARGET\n"
		"       venc_ctl [--socket PATH] --bench N [--http IP:PORT] TARGET...\n"
		"\n"
		"TARGET is what follows the host in the HTTP URL, for example\n"
		"/api/v1/get?video0.bitrate. The bench cycles through its targets.\n"
		"Default socket: " DEFAULT_SOCKET "\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *path = DEFAULT_SOCKET;
	struct sockaddr_in http;
	int have_http = 0;
	unsigned n = 0;
	int status, fd, i;

	for (i = 1; i + 1 < argc && argv[i][0] == '-'; i += 2) {
		if (strcmp(argv[i], "--socket") == 0) {
			path = argv[i + 1];
		} else if (strcmp(argv[i], "--http") == 0) {
			if (parse_http_addr(argv[i + 1], &http) != 0)
				return usage();
			have_http = 1;
		} else if (strcmp(argv[i], "--bench") == 0) {
			n = (unsigned)strtoul(argv[i + 1], NULL, 10);
			if (n == 0 || n > 1000000)
				return usage();
		} else {
			return usage();
		}
	}
	if (i >= argc || argv[i][0] != '/' || (n == 0 && (have_http || i + 1 != argc)))
		return usage();

	fd = ctl_open(path);
	if (fd < 0) {
		fprintf(stderr, "venc_ctl: %s: %s\n", path, strerror(errno));
		return 1;
	}
	if (n > 0) {
		status = bench(fd, have_http ? &http : NULL, n, argv + i,
			argc - i);
		close(fd);
		return status;
	}
	status = ctl_request(fd, argv[i]);
	if (status < 0)
		fprintf(stderr, "venc_ctl: no reply: %s\n", strerror(errno));
	else
		printf("%s\n", g_reply);
	close(fd);
	return status == 200 ? 0 : 1;
}
