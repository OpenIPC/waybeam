/* test_venc_live.c — unit tests for src/venc_live.c
 *
 * The module's thread, its one-viewer rule and both wire formats, over a
 * socket pair: one end is handed over as the viewer's connection, the test
 * reads the other.  The JPEG source and the keyframe request are fakes.
 */

#include "test_helpers.h"
#include "venc_live.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_idr_asked;
static int g_captures;
static unsigned g_last_quality;

static int fake_capture(uint8_t **buf, size_t *len, uint32_t timeout_ms,
	uint32_t quality)
{
	(void)timeout_ms;
	*buf = malloc(5);
	if (!*buf)
		return -ENOMEM;
	memcpy(*buf, "JPEG", 4);
	(*buf)[4] = (uint8_t)('0' + (g_captures % 10));
	*len = 5;
	__atomic_add_fetch(&g_captures, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&g_last_quality, quality, __ATOMIC_RELAXED);
	return 0;
}

static void fake_free(uint8_t *buf)
{
	free(buf);
}

static int fake_idr(void)
{
	__atomic_add_fetch(&g_idr_asked, 1, __ATOMIC_RELAXED);
	return 0;
}

/* Read exactly n bytes within two seconds; 0 when they came. */
static int read_n(int fd, void *out, size_t n)
{
	uint8_t *p = out;

	while (n > 0) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t got;

		if (poll(&pfd, 1, 2000) <= 0)
			return -1;
		got = read(fd, p, n);
		if (got <= 0)
			return -1;
		p += got;
		n -= (size_t)got;
	}
	return 0;
}

/* Read up to and including the blank line that ends a header block. */
static int read_head(int fd, char *out, size_t cap)
{
	size_t n = 0;

	while (n + 1 < cap) {
		if (read_n(fd, out + n, 1) != 0)
			return -1;
		n++;
		out[n] = '\0';
		if (n >= 4 && memcmp(out + n - 4, "\r\n\r\n", 4) == 0)
			return 0;
	}
	return -1;
}

/* Does the peer see the end of the stream within two seconds? */
static int peer_closed(int fd)
{
	uint8_t buf[256];

	for (int i = 0; i < 200; i++) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		ssize_t got;

		if (poll(&pfd, 1, 2000) <= 0)
			return 0;
		got = read(fd, buf, sizeof(buf));
		if (got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN))
			return 1;
	}
	return 0;
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		((uint32_t)p[2] << 8) | p[3];
}

static int wait_wants_video(int want)
{
	for (int i = 0; i < 200; i++) {
		if (!!venc_live_wants_video() == !!want)
			return 1;
		usleep(5000);
	}
	return 0;
}

int test_venc_live(void)
{
	static const VencLiveOps ops = {
		.jpeg_capture = fake_capture,
		.jpeg_free = fake_free,
		.request_idr = fake_idr,
	};
	/* VPS-first keyframe, a keyframe without its sets, and a P frame. */
	static const uint8_t key_full[] = { 0, 0, 0, 1, 0x40, 0x01, 0xAA,
		0, 0, 0, 1, 0x26, 0x01, 0xBB };
	static const uint8_t key_bare[] = { 0, 0, 0, 1, 0x26, 0x01, 0xCC };
	static const uint8_t p_frame[] = { 0, 0, 0, 1, 0x02, 0x01, 0xDD };
	H26xParamSets sets;
	int failures = 0;
	int sv[2], sv2[2];
	char head[512];
	uint8_t hdr[VENC_LIVE_HEADER_LEN], body[256];
	char json[512];

	memset(&sets, 0, sizeof(sets));
	sets.vps[0] = 0x40; sets.vps[1] = 0x01; sets.vps_len = 2;
	sets.sps[0] = 0x42; sets.sps[1] = 0x01; sets.sps_len = 2;
	sets.pps[0] = 0x44; sets.pps[1] = 0x01; sets.pps_len = 2;

	venc_live_stop();

	/* Not running: no viewer is taken, nothing is wanted. */
	CHECK("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	CHECK("adopt before start refused",
		venc_live_adopt(sv[0], VENC_LIVE_H265, 0, 0) == -ENODEV);
	CHECK("no video wanted before start", !venc_live_wants_video());
	close(sv[0]);
	close(sv[1]);

	CHECK("start", venc_live_start(&ops) == 0);
	CHECK("start twice is fine", venc_live_start(&ops) == 0);
	venc_live_set_video_info(1920, 1080, 30);

	/* ── MJPEG ── */
	CHECK("socketpair mjpeg", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	CHECK("bad kind refused", venc_live_adopt(sv[0], (VencLiveKind)9, 0, 0) == -EINVAL);
	CHECK("adopt mjpeg", venc_live_adopt(sv[0], VENC_LIVE_MJPEG, 30, 35) == 0);
	close(sv[0]);   /* as the HTTP server does when the handler returns */
	CHECK("mjpeg head arrives", read_head(sv[1], head, sizeof(head)) == 0);
	CHECK("mjpeg head is multipart", strstr(head,
		"Content-Type: multipart/x-mixed-replace; boundary=frame") != NULL);
	CHECK("mjpeg head forbids caching",
		strstr(head, "Cache-Control: no-store") != NULL);
	for (int i = 0; i < 3; i++) {
		CHECK("mjpeg part head", read_head(sv[1], head, sizeof(head)) == 0);
		CHECK("mjpeg part boundary", strncmp(head, "--frame\r\n", 9) == 0);
		CHECK("mjpeg part length", strstr(head, "Content-Length: 5\r\n") != NULL);
		CHECK("mjpeg part body", read_n(sv[1], body, 7) == 0 &&
			memcmp(body, "JPEG", 4) == 0 && body[5] == '\r' && body[6] == '\n');
	}
	CHECK("mjpeg quality passed on",
		__atomic_load_n(&g_last_quality, __ATOMIC_RELAXED) == 35);
	CHECK("mjpeg wants no video", !venc_live_wants_video());
	(void)venc_live_status_json(json, sizeof(json));
	CHECK("status names the viewer", strstr(json, "\"viewer\":true") != NULL &&
		strstr(json, "\"kind\":\"mjpeg\"") != NULL);

	/* ── a second viewer replaces the first ── */
	CHECK("socketpair h265", socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
	g_idr_asked = 0;
	CHECK("adopt h265", venc_live_adopt(sv2[0], VENC_LIVE_H265, 0, 0) == 0);
	close(sv2[0]);
	CHECK("first viewer is dropped", peer_closed(sv[1]));
	close(sv[1]);

	CHECK("h265 head arrives", read_head(sv2[1], head, sizeof(head)) == 0);
	CHECK("h265 head is binary",
		strstr(head, "Content-Type: application/octet-stream") != NULL);
	CHECK("info record header", read_n(sv2[1], hdr, sizeof(hdr)) == 0 &&
		hdr[9] == VENC_LIVE_REC_INFO && be32(hdr) < sizeof(body));
	memset(body, 0, sizeof(body));
	CHECK("info record body", read_n(sv2[1], body, be32(hdr)) == 0 &&
		strstr((char *)body, "\"width\":1920") != NULL &&
		strstr((char *)body, "\"fps\":30") != NULL);
	CHECK("h265 viewer wants video", wait_wants_video(1));
	CHECK("a keyframe was asked for",
		__atomic_load_n(&g_idr_asked, __ATOMIC_RELAXED) >= 1);

	/* Nothing before a keyframe; then the keyframe and what follows. */
	venc_live_push_video(p_frame, sizeof(p_frame), 0, 1000000, &sets);
	venc_live_push_video(key_full, sizeof(key_full), 1, 2000000, &sets);
	venc_live_push_video(p_frame, sizeof(p_frame), 0, 2033000, &sets);
	CHECK("first record is the keyframe", read_n(sv2[1], hdr, sizeof(hdr)) == 0 &&
		hdr[9] == VENC_LIVE_REC_VIDEO && (hdr[8] & VENC_LIVE_FLAG_KEY) &&
		be32(hdr) == sizeof(key_full) && be32(hdr + 4) == 2000);
	CHECK("keyframe with its sets is sent as is",
		read_n(sv2[1], body, sizeof(key_full)) == 0 &&
		memcmp(body, key_full, sizeof(key_full)) == 0);
	CHECK("then the P frame", read_n(sv2[1], hdr, sizeof(hdr)) == 0 &&
		!(hdr[8] & VENC_LIVE_FLAG_KEY) && be32(hdr) == sizeof(p_frame) &&
		be32(hdr + 4) == 2033 &&
		read_n(sv2[1], body, sizeof(p_frame)) == 0 &&
		memcmp(body, p_frame, sizeof(p_frame)) == 0);

	/* A keyframe that lacks its parameter sets gets the stored ones. */
	venc_live_push_video(key_bare, sizeof(key_bare), 1, 3000000, &sets);
	CHECK("bare keyframe grows by the sets",
		read_n(sv2[1], hdr, sizeof(hdr)) == 0 &&
		be32(hdr) == sizeof(key_bare) + 18);
	CHECK("sets come first, then the frame",
		read_n(sv2[1], body, sizeof(key_bare) + 18) == 0 &&
		body[3] == 1 && body[4] == 0x40 && body[10] == 0x42 &&
		body[16] == 0x44 &&
		memcmp(body + 18, key_bare, sizeof(key_bare)) == 0);

	/* A viewer that does not read: the queue overflows, is dropped
	 * whole, and the stream waits for a keyframe again. */
	{
		static uint8_t big[70000];
		int before = __atomic_load_n(&g_idr_asked, __ATOMIC_RELAXED);

		memcpy(big, p_frame, sizeof(p_frame));
		for (int i = 0; i < 400; i++)
			venc_live_push_video(big, sizeof(big), 0, 4000000, &sets);
		(void)venc_live_status_json(json, sizeof(json));
		CHECK("overflow is counted", strstr(json, "\"dropped\":0,") == NULL);
		usleep(600000);   /* past the gap between keyframe requests */
		venc_live_push_video(big, sizeof(big), 0, 4000000, &sets);
		for (int i = 0; i < 400; i++)
			venc_live_push_video(big, sizeof(big), 0, 4000000, &sets);
		CHECK("overflow asks for a keyframe",
			__atomic_load_n(&g_idr_asked, __ATOMIC_RELAXED) > before);
	}

	/* The viewer goes away: the module notices at its next send. */
	close(sv2[1]);
	venc_live_push_video(key_full, sizeof(key_full), 1, 5000000, &sets);
	CHECK("gone viewer ends the wish for video", wait_wants_video(0));

	/* ── stop with a viewer connected ── */
	CHECK("socketpair stop", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	CHECK("adopt before stop", venc_live_adopt(sv[0], VENC_LIVE_H265, 0, 0) == 0);
	close(sv[0]);
	CHECK("viewer served before stop", read_head(sv[1], head, sizeof(head)) == 0);
	venc_live_stop();
	CHECK("stop drops the viewer", peer_closed(sv[1]));
	close(sv[1]);
	CHECK("no video wanted after stop", !venc_live_wants_video());
	venc_live_stop();   /* idempotent */
	(void)venc_live_status_json(json, sizeof(json));
	CHECK("status after stop", strstr(json, "\"running\":false") != NULL &&
		strstr(json, "\"viewer\":false") != NULL);

	return failures;
}
