/* test_live_stream.c — unit tests for tools/liveview/live_stream.c
 *
 * The module's thread, its one-viewer rule and the record format, over a
 * socket pair: one end is handed over as the viewer's connection, the test
 * reads the other.  Also the pace at which keyframes may be asked for.
 */

#include "test_helpers.h"
#include "live_stream.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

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
		if (!!live_stream_wants_video() == !!want)
			return 1;
		usleep(5000);
	}
	return 0;
}

/* The module takes the frame over, so each push gets a copy of its own. */
static void push(const uint8_t *au, size_t len, int key, uint32_t ts_ms)
{
	uint8_t *copy = malloc(len);

	if (!copy)
		return;
	memcpy(copy, au, len);
	live_stream_push(copy, len, key, ts_ms);
}

static int test_idr_pace(void)
{
	LiveIdrPace p = { 0 };
	int failures = 0, asked = 0;

	CHECK("first asking is at once", live_idr_due(&p, 5000) == 1);
	CHECK("not again within a second", live_idr_due(&p, 5999) == 0);
	CHECK("again after a second", live_idr_due(&p, 6000) == 1);
	CHECK("then the gap is two seconds", live_idr_due(&p, 7999) == 0 &&
		live_idr_due(&p, 8000) == 1);
	CHECK("then four", live_idr_due(&p, 11999) == 0 &&
		live_idr_due(&p, 12000) == 1);
	CHECK("then eight, and no more than that",
		live_idr_due(&p, 19999) == 0 && live_idr_due(&p, 20000) == 1 &&
		live_idr_due(&p, 27999) == 0 && live_idr_due(&p, 28000) == 1);

	/* Asked for on every frame for a minute: a handful get through. */
	for (uint64_t t = 28000; t < 88000; t += 16)
		asked += live_idr_due(&p, t);
	CHECK("a minute of asking is eight askings at most", asked <= 8);

	/* After a calm time the first one is at once again, a second apart. */
	CHECK("at once after a calm time", live_idr_due(&p, 200000) == 1);
	CHECK("and a second apart again", live_idr_due(&p, 200999) == 0 &&
		live_idr_due(&p, 201000) == 1);
	return failures;
}

int test_live_stream(void)
{
	static const uint8_t key_frame[] = { 0, 0, 0, 1, 0x40, 0x01, 0xAA,
		0, 0, 0, 1, 0x26, 0x01, 0xBB };
	static const uint8_t p_frame[] = { 0, 0, 0, 1, 0x02, 0x01, 0xDD };
	int failures = test_idr_pace();
	int sv[2], sv2[2];
	char head[512];
	uint8_t hdr[LIVE_STREAM_HEADER_LEN], body[256];
	char json[512];

	live_stream_stop();

	/* Not running: no viewer is taken, nothing is wanted. */
	CHECK("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	CHECK("adopt before start refused", live_stream_adopt(sv[0]) == -ENODEV);
	CHECK("no video wanted before start", !live_stream_wants_video());
	close(sv[0]);
	close(sv[1]);

	CHECK("start", live_stream_start() == 0);
	CHECK("start twice is fine", live_stream_start() == 0);

	CHECK("socketpair viewer", socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
	CHECK("adopt", live_stream_adopt(sv2[0]) == 0);
	close(sv2[0]);   /* as the HTTP server does when the handler returns */

	CHECK("head arrives", read_head(sv2[1], head, sizeof(head)) == 0);
	CHECK("head is binary",
		strstr(head, "Content-Type: application/octet-stream") != NULL);
	CHECK("head forbids caching",
		strstr(head, "Cache-Control: no-store") != NULL);
	CHECK("viewer wants video", wait_wants_video(1));
	CHECK("a new viewer waits for a keyframe", live_stream_needs_key());

	/* Nothing before a keyframe; then the keyframe and what follows. */
	push(p_frame, sizeof(p_frame), 0, 1000);
	CHECK("still waiting after a P frame", live_stream_needs_key());
	push(key_frame, sizeof(key_frame), 1, 2000);
	CHECK("not waiting after the keyframe", !live_stream_needs_key());
	push(p_frame, sizeof(p_frame), 0, 2033);
	CHECK("first record is the keyframe", read_n(sv2[1], hdr, sizeof(hdr)) == 0 &&
		hdr[9] == LIVE_STREAM_REC_VIDEO && (hdr[8] & LIVE_STREAM_FLAG_KEY) &&
		be32(hdr) == sizeof(key_frame) && be32(hdr + 4) == 2000);
	CHECK("keyframe is sent as it came",
		read_n(sv2[1], body, sizeof(key_frame)) == 0 &&
		memcmp(body, key_frame, sizeof(key_frame)) == 0);
	CHECK("then the P frame", read_n(sv2[1], hdr, sizeof(hdr)) == 0 &&
		!(hdr[8] & LIVE_STREAM_FLAG_KEY) && be32(hdr) == sizeof(p_frame) &&
		be32(hdr + 4) == 2033 &&
		read_n(sv2[1], body, sizeof(p_frame)) == 0 &&
		memcmp(body, p_frame, sizeof(p_frame)) == 0);

	/* A viewer that does not read: the queue overflows, is dropped
	 * whole, and the stream waits for a keyframe again. */
	{
		static uint8_t big[70000];

		memcpy(big, p_frame, sizeof(p_frame));
		for (int i = 0; i < 400 && !live_stream_needs_key(); i++)
			push(big, sizeof(big), 0, 4000);
		CHECK("a viewer that falls behind waits for a keyframe",
			live_stream_needs_key());
		(void)live_stream_status(json, sizeof(json));
		CHECK("overflow is counted", strstr(json, "\"dropped\":0,") == NULL);
	}

	/* The viewer goes away: the module notices at its next send. */
	close(sv2[1]);
	push(key_frame, sizeof(key_frame), 1, 5000);
	CHECK("gone viewer ends the wish for video", wait_wants_video(0));
	CHECK("nobody waits for a keyframe then", !live_stream_needs_key());

	/* ── a second viewer takes the stream from a first that reads ── */
	CHECK("socketpair a", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	CHECK("adopt a", live_stream_adopt(sv[0]) == 0);
	close(sv[0]);
	CHECK("a is served", read_head(sv[1], head, sizeof(head)) == 0);
	CHECK("socketpair b", socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
	CHECK("adopt b", live_stream_adopt(sv2[0]) == 0);
	close(sv2[0]);
	CHECK("a is dropped", peer_closed(sv[1]));
	close(sv[1]);
	CHECK("b is served", read_head(sv2[1], head, sizeof(head)) == 0);

	/* ── stop with a viewer connected ── */
	live_stream_stop();
	CHECK("stop drops the viewer", peer_closed(sv2[1]));
	close(sv2[1]);
	CHECK("no video wanted after stop", !live_stream_wants_video());
	live_stream_stop();   /* idempotent */
	(void)live_stream_status(json, sizeof(json));
	CHECK("status after stop", strstr(json, "\"viewer\":false") != NULL);

	return failures;
}
