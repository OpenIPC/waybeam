#include "star6e_output.h"
#include "venc_rec_writer.h"
#include "timing.h"

#include "output_socket.h"
#include "rs_fec.h"
#include "venc_config.h"
#include "test_helpers.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

typedef struct {
	int socket_handle;
	int stop;
	uint32_t packets_read;
} UnixDrainThread;

static void *delayed_unix_drain(void *opaque)
{
	UnixDrainThread *drain = opaque;
	uint8_t packet[2048];

	/* Long enough that the sender reliably meets the full queue first:
	 * the stall tests check that it calibrates on it. */
	usleep(100000);
	while (!__atomic_load_n(&drain->stop, __ATOMIC_ACQUIRE)) {
		ssize_t n;

		do {
			n = recv(drain->socket_handle, packet, sizeof(packet),
				MSG_DONTWAIT);
			if (n > 0)
				drain->packets_read++;
		} while (n > 0);
		usleep(1000);
	}
	return NULL;
}

static int create_udp_receiver(uint16_t *port)
{
	struct sockaddr_in addr;
	socklen_t addr_len = sizeof(addr);
	struct timeval timeout = { .tv_sec = 1, .tv_usec = 0 };
	int socket_handle;

	socket_handle = socket(AF_INET, SOCK_DGRAM, 0);
	if (socket_handle < 0)
		return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(0);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(socket_handle, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(socket_handle);
		return -1;
	}
	if (getsockname(socket_handle, (struct sockaddr *)&addr, &addr_len) != 0) {
		close(socket_handle);
		return -1;
	}

	(void)setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO, &timeout,
		sizeof(timeout));
	*port = ntohs(addr.sin_port);
	return socket_handle;
}

static int create_unix_receiver(const char *name)
{
	struct sockaddr_un addr;
	struct timeval timeout = { .tv_sec = 1, .tv_usec = 0 };
	size_t name_len;
	socklen_t addr_len;
	int socket_handle;

	if (!name || !name[0])
		return -1;

	name_len = strlen(name);
	if (name_len > sizeof(addr.sun_path) - 2)
		return -1;

	socket_handle = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (socket_handle < 0)
		return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path + 1, name, name_len);
	addr_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + name_len);
	if (bind(socket_handle, (struct sockaddr *)&addr, addr_len) != 0) {
		close(socket_handle);
		return -1;
	}

	(void)setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO, &timeout,
		sizeof(timeout));
	return socket_handle;
}

static uint16_t output_udp_port(const Star6eOutput *output)
{
	const struct sockaddr_in *dst;

	if (!output || output->dst_len != sizeof(*dst))
		return 0;

	dst = (const struct sockaddr_in *)&output->dst;
	return ntohs(dst->sin_port);
}

static uint32_t output_udp_addr(const Star6eOutput *output)
{
	const struct sockaddr_in *dst;

	if (!output || output->dst_len != sizeof(*dst))
		return 0;

	dst = (const struct sockaddr_in *)&output->dst;
	return dst->sin_addr.s_addr;
}

static int g_test_star6e_rtp_send_called;
static int g_test_star6e_rtp_send_valid;

static size_t test_star6e_output_rtp_send_stub(Star6eOutput *output,
	const MI_VENC_Stream_t *stream, void *opaque)
{
	size_t *result = opaque;

	g_test_star6e_rtp_send_called++;
	g_test_star6e_rtp_send_valid = (output != NULL && stream != NULL);
	return result ? *result : 0;
}

static int test_star6e_output_reset_state(void)
{
	Star6eOutput output;
	int failures = 0;

	memset(&output, 0xA5, sizeof(output));
	star6e_output_reset(&output);
	CHECK("star6e output reset socket", output.socket_handle == -1);
	CHECK("star6e output reset transport",
		output.transport == VENC_OUTPUT_URI_UDP);
	return failures;
}

static int test_star6e_output_udp_init(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	int failures = 0;
	int ret;

	ret = star6e_output_prepare(&setup, "udp://127.0.0.1:5600", 0);
	CHECK("star6e output udp prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e output udp init", ret == 0);
	CHECK("star6e output udp transport",
		output.transport == VENC_OUTPUT_URI_UDP);
	CHECK("star6e output udp socket", output.socket_handle >= 0);
	CHECK("star6e output udp port", output_udp_port(&output) == 5600);
	CHECK("star6e output udp addr",
		output_udp_addr(&output) == inet_addr("127.0.0.1"));
	star6e_output_teardown(&output);
	return failures;
}

static int test_star6e_output_udp_invalid_host_rejected(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	int failures = 0;
	int ret;

	ret = star6e_output_prepare(&setup, "udp://localhost:5600", 0);
	CHECK("star6e output invalid host prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e output invalid host init rejected", ret == -1);
	return failures;
}

static int test_star6e_output_udp_apply_server(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	int failures = 0;
	int ret;

	ret = star6e_output_prepare(&setup, "udp://127.0.0.1:5600", 1);
	CHECK("star6e output udp apply prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e output udp apply init", ret == 0);
	ret = star6e_output_apply_server(&output, "udp://127.0.0.1:5601");
	CHECK("star6e output udp apply ok", ret == 0);
	CHECK("star6e output udp apply port", output_udp_port(&output) == 5601);
	star6e_output_teardown(&output);
	return failures;
}

static int test_star6e_output_udp_send_rtp(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	uint8_t header[12] = { 0x80, 97, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3 };
	uint8_t payload[4] = { 1, 2, 3, 4 };
	uint8_t buf[16];
	char uri[64];
	uint16_t port;
	ssize_t received;
	int recv_socket;
	int failures = 0;
	int ret;

	recv_socket = create_udp_receiver(&port);
	CHECK("star6e output udp rtp receiver", recv_socket >= 0);
	snprintf(uri, sizeof(uri), "udp://127.0.0.1:%u", port);
	ret = star6e_output_prepare(&setup, uri, 0);
	CHECK("star6e output udp rtp prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e output udp rtp init", ret == 0);
	ret = star6e_output_send_rtp_parts(&output, header, sizeof(header), payload,
		sizeof(payload), NULL, 0);
	CHECK("star6e output udp rtp send", ret == 0);
	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("star6e output udp rtp recv size",
		received == (ssize_t)(sizeof(header) + sizeof(payload)));
	CHECK("star6e output udp rtp recv header",
		received >= (ssize_t)sizeof(header) &&
		memcmp(buf, header, sizeof(header)) == 0);
	CHECK("star6e output udp rtp recv payload",
		received >= (ssize_t)(sizeof(header) + sizeof(payload)) &&
		memcmp(buf + sizeof(header), payload, sizeof(payload)) == 0);
	star6e_output_teardown(&output);
	close(recv_socket);
	return failures;
}

/* ── RS parity (protocols/venc-fec.md) ─────────────────────────────── */

static uint32_t rd_u32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
		(uint32_t)p[2] << 8 | p[3];
}

static uint8_t fec_byte(uint16_t seq, size_t j)
{
	return (uint8_t)(seq * 37u + j * 11u + 5u);
}

/* Run once, just before source packet g_fec_hook_at of the next frame. */
static void (*g_fec_hook)(Star6eOutput *output);
static unsigned g_fec_hook_at;

/* Send one frame of `k` packets (seq from `base`, payload split 3 B + rest
 * like an FU) and collect every datagram the receiver got. */
static int fec_send_frame(Star6eOutput *output, int rx, uint16_t base,
	unsigned k, size_t (*len_of)(unsigned), uint8_t (*pkts)[1500],
	ssize_t *lens, int max_pkts)
{
	uint8_t header[12] = { 0x80, 97, 0, 0, 0, 0, 0x10, 0, 0x12, 0x34, 0x56, 0x78 };
	uint8_t payload[1400];
	int n = 0;

	star6e_output_begin_frame(output);
	/* These tests check parity, not the 4 ms real-time budget: a loaded
	 * host (sanitizers, parallel jobs) can take longer than that to send a
	 * 300-packet frame, which would drop the parity.  Hooks still cut it. */
	output->batch.flush_budget_us = 1000000;
	for (unsigned i = 0; i < k; i++) {
		const uint16_t seq = (uint16_t)(base + i);
		const size_t len = len_of(i);

		header[1] = (uint8_t)(97 | (i == k - 1 ? 0x80 : 0));
		header[2] = (uint8_t)(seq >> 8);
		header[3] = (uint8_t)seq;
		for (size_t j = 0; j < len; j++)
			payload[j] = fec_byte(seq, j);
		if (g_fec_hook && i == g_fec_hook_at) {
			g_fec_hook(output);
			g_fec_hook = NULL;
		}
		if (star6e_output_send_rtp_parts(output, header, 12, payload, 3,
		    payload + 3, len - 3) != 0)
			return -1;
	}
	star6e_output_end_frame(output);
	while (n < max_pkts) {
		lens[n] = recv(rx, pkts[n], sizeof(pkts[n]), MSG_DONTWAIT);
		if (lens[n] <= 0)
			break;
		n++;
	}
	return n;
}

static size_t fec_len_mixed(unsigned i) { return 600 + (i * 97) % 800; }
static size_t fec_len_small(unsigned i) { return 60 + i * 20; }

static int fec_open(Star6eOutput *output, int fec, int *rx)
{
	Star6eOutputSetup setup;
	char uri[64];
	uint16_t port;
	int rcvbuf = 4 << 20;

	*rx = create_udp_receiver(&port);
	if (*rx < 0)
		return -1;
	(void)setsockopt(*rx, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	snprintf(uri, sizeof(uri), "udp://127.0.0.1:%u", port);
	if (star6e_output_prepare(&setup, uri, 0) != 0)
		return -1;
	setup.fec = fec;
	return star6e_output_init(output, &setup);
}

/* Check every parity datagram of a frame against an independent re-encode
 * of the expected source symbols; return the parity count, -1 on a fault.
 * Block sizes seen are written to ks[] (one entry per new block). */
static int fec_check_parity(uint8_t (*pkts)[1500], const ssize_t *lens,
	int n, unsigned k_total, uint16_t base, size_t (*len_of)(unsigned),
	unsigned *ks)
{
	static uint8_t sym[VENC_FEC_BLOCK_MAX][VENC_FEC_SYM_MAX];
	static uint8_t want[VENC_FEC_BLOCK_MAX][VENC_FEC_SYM_MAX];
	int parity = 0, nblocks = 0;
	int last_base = -1;

	for (int p = (int)k_total; p < n; p++) {
		const uint8_t *d = pkts[p];
		const unsigned k = d[14], idx = d[15];
		const uint16_t bseq = (uint16_t)(d[16] << 8 | d[17]);
		const unsigned first = (uint16_t)(bseq - base);
		size_t maxlen = 0;

		if ((d[1] & 0x7F) != VENC_FEC_PT || d[12] != 0x7E ||
		    (d[13] & 0xC7) != 0x01 || k == 0 || k > VENC_FEC_BLOCK_MAX ||
		    idx >= k ||
		    rd_u32(d + 8) != (0x12345678u ^ VENC_FEC_SSRC_XOR) ||
		    rd_u32(d + 4) != 0x00001000u || lens[p] > 1420 ||
		    (d[1] & 0x80))
			return -1;
		if (ks && bseq != last_base)
			ks[nblocks++] = k;
		last_base = bseq;
		/* E is set exactly on the frame's last block. */
		if (((d[13] & 0x20) != 0) != (first + k == k_total))
			return -1;
		for (unsigned i = 0; i < k; i++)
			if (len_of(first + i) > maxlen)
				maxlen = len_of(first + i);
		memset(sym, 0, sizeof(sym));
		for (unsigned i = 0; i < k; i++) {
			const uint16_t seq = (uint16_t)(bseq + i);
			const size_t len = len_of(first + i);

			sym[i][0] = (uint8_t)(len >> 8);
			sym[i][1] = (uint8_t)len;
			for (size_t j = 0; j < len; j++)
				sym[i][2 + j] = fec_byte(seq, j);
		}
		rs_fec_encode(k, idx + 1, sym[0], sizeof(sym[0]), 2 + maxlen,
			want[0], sizeof(want[0]));
		if (lens[p] != (ssize_t)(12 + VENC_FEC_HDR + 2 + maxlen) ||
		    memcmp(d + 12 + VENC_FEC_HDR, want[idx], 2 + maxlen) != 0)
			return -1;
		parity++;
	}
	return parity;
}

/* 1500 frames of k0 + f % kn packets at `pct`; 0 when parity datagram
 * bytes land within [lo, hi] per mille of source datagram bytes. */
static int fec_ratio(Star6eOutput *output, int rx, uint16_t *seq,
	unsigned k0, unsigned kn, size_t (*len_of)(unsigned), unsigned pct,
	unsigned lo, unsigned hi)
{
	static uint8_t pkts[64][1500];
	static ssize_t lens[64];
	uint64_t src = 0, par = 0;

	venc_fec_set_percent(&output->fec, pct);
	for (unsigned f = 0; f < 1500; f++) {
		const unsigned k = k0 + f % kn;
		const int n = fec_send_frame(output, rx, *seq, k, len_of, pkts,
			lens, 64);

		for (int p = 0; p < n; p++)
			*(p < (int)k ? &src : &par) += (uint64_t)lens[p];
		*seq = (uint16_t)(*seq + k);
	}
	if (par * 1000 < src * lo || par * 1000 > src * hi) {
		fprintf(stderr, "  fec ratio at %u %%: %llu per mille\n", pct,
			(unsigned long long)(par * 1000 / src));
		return -1;
	}
	return 0;
}

static int test_star6e_output_fec(void)
{
	static uint8_t pkts[256][1500];
	static ssize_t lens[256];
	Star6eOutput output;
	unsigned ks[8] = { 0 };
	int failures = 0, rx = -1, n, parity;
	uint16_t seq = 65530; /* first frame wraps the media seq */

	/* Control: fec off sends the source packets and nothing else. */
	CHECK("fec off init", fec_open(&output, 0, &rx) == 0);
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 256);
	CHECK("fec off: exactly the 12 source packets", n == 12);
	star6e_output_teardown(&output);
	close(rx);

	CHECK("fec on init", fec_open(&output, 1, &rx) == 0);
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 256);
	CHECK("fec on: sources first, untouched",
		n > 12 && (pkts[0][1] & 0x7F) == 97 && lens[0] == 12 + 600 &&
		pkts[0][12] == fec_byte(seq, 0) && (pkts[11][1] & 0x80));
	parity = fec_check_parity(pkts, lens, n, 12, seq, fec_len_mixed, NULL);
	CHECK("fec on: parity after the frame, valid, M=0", parity >= 1);
	seq = (uint16_t)(seq + 12);

	/* 100 sources split into 34 + 33 + 33, E only on the last block. */
	n = fec_send_frame(&output, rx, seq, 100, fec_len_mixed, pkts, lens, 256);
	parity = fec_check_parity(pkts, lens, n, 100, seq, fec_len_mixed, ks);
	CHECK("fec on: 100 sources -> blocks of 34, 33, 33",
		parity >= 3 && ks[0] == 34 && ks[1] == 33 && ks[2] == 33);
	seq = (uint16_t)(seq + 100);

	/* Small packets in slots that still hold the frame above's larger
	 * ones: padding is to the block's own longest, byte-exact. */
	n = fec_send_frame(&output, rx, seq, 12, fec_len_small, pkts, lens, 256);
	CHECK("fec on: stale larger slots never leak into parity",
		fec_check_parity(pkts, lens, n, 12, seq, fec_len_small, NULL) >= 1);
	seq = (uint16_t)(seq + 12);

	/* Frames of 8-12 packets afford the one-parity floor, so parity
	 * datagram bytes stay at fecPercent of source datagram bytes, and
	 * every frame is protected. */
	CHECK("fec ratio 25 %", fec_ratio(&output, rx, &seq, 8, 5,
		fec_len_mixed, 25, 240, 260) == 0 && output.fec.unprotected == 0);
	CHECK("fec ratio 50 %", fec_ratio(&output, rx, &seq, 8, 5,
		fec_len_mixed, 50, 490, 510) == 0 && output.fec.unprotected == 0);
	CHECK("fec ratio 10 %: the floor lifts it, every frame protected",
		fec_ratio(&output, rx, &seq, 8, 5, fec_len_mixed, 10, 110, 400) ==
		0 && output.fec.unprotected == 0);
	/* One-packet frames: one parity costs 111 % of the frame.  The floor
	 * holds only while parity stays within 60 % of the video. */
	CHECK("fec cap: one-packet frames, parity held to 60 %",
		fec_ratio(&output, rx, &seq, 1, 1, fec_len_small, 25, 560, 605) ==
		0 && output.fec.unprotected > 0);
	CHECK("fec counters move", output.fec.parity_pkts > 0);
	star6e_output_teardown(&output);
	close(rx);
	return failures;
}

static size_t fec_len_600(unsigned i) { (void)i; return 600; }
static void fec_hook_off(Star6eOutput *output) { star6e_output_set_fec(output, 0); }
static void fec_hook_give_up(Star6eOutput *output)
{
	output->batch.discard_remaining = 1; /* as after ENOBUFS / budget */
}
static void fec_hook_no_budget(Star6eOutput *output)
{
	output->batch.flush_budget_us = 0; /* the flush sends, then gives up */
}

/* Live outgoing.fec: a toggle takes effect at the next frame and never
 * splits one; a frame past VENC_FEC_MAX_SRC keeps its first 256 protected
 * with no E; a frame whose video flush gave up gets no parity. */
static int test_star6e_output_fec_live(void)
{
	static uint8_t pkts[400][1500];
	static ssize_t lens[400];
	Star6eOutput output;
	int failures = 0, rx = -1, n;
	uint32_t unprot, par, drops;
	uint16_t seq = 100;

	CHECK("fec live: init off", fec_open(&output, 0, &rx) == 0 &&
		!output.fec.arena);
	CHECK("fec live: enable", star6e_output_set_fec(&output, 1) == 0 &&
		output.fec.arena);
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 400);
	CHECK("fec live: parity from the next frame",
		fec_check_parity(pkts, lens, n, 12, seq, fec_len_mixed, NULL) >= 1);
	seq = (uint16_t)(seq + 12);

	g_fec_hook = fec_hook_off;
	g_fec_hook_at = 5;
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 400);
	CHECK("fec live: off mid-frame still finishes that frame's parity",
		fec_check_parity(pkts, lens, n, 12, seq, fec_len_mixed, NULL) >= 1);
	seq = (uint16_t)(seq + 12);
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 400);
	CHECK("fec live: then off", n == 12);
	seq = (uint16_t)(seq + 12);

	CHECK("fec live: re-enable keeps the arena",
		star6e_output_set_fec(&output, 1) == 0 && output.fec.arena);
	unprot = output.fec.unprotected;
	n = fec_send_frame(&output, rx, seq, 300, fec_len_600, pkts, lens, 400);
	CHECK("fec live: 300 sources, first 256 protected, no E",
		n > 300 && fec_check_parity(pkts, lens, n, 300, seq, fec_len_600,
		NULL) >= 7 && output.fec.unprotected - unprot == 300 - 256);
	seq = (uint16_t)(seq + 300);

	par = output.fec.parity_pkts;
	drops = output.socket_drops;
	unprot = output.fec.unprotected;
	g_fec_hook = fec_hook_give_up;
	g_fec_hook_at = 6;
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 400);
	/* The give-up also drops the 6 still queued: nothing reaches rx. */
	CHECK("fec live: no parity after the video flush gave up",
		n == 0 && output.fec.parity_pkts == par &&
		output.socket_drops - drops == 12 && /* video only */
		output.fec.unprotected == unprot); /* refused, not unprotected */
	seq = (uint16_t)(seq + 12);
	unprot = output.fec.unprotected;
	g_fec_hook = fec_hook_no_budget;
	g_fec_hook_at = 0;
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 400);
	CHECK("fec live: budget spent, video whole -> 12 unprotected, no parity",
		n == 12 && output.fec.unprotected - unprot == 12);
	seq = (uint16_t)(seq + 12);
	par = output.fec.parity_pkts;
	n = fec_send_frame(&output, rx, seq, 12, fec_len_mixed, pkts, lens, 400);
	CHECK("fec live: parity counted as sent",
		n > 12 && output.fec.parity_pkts - par == (uint32_t)(n - 12));

	star6e_output_teardown(&output);
	CHECK("fec live: teardown clears the flag",
		!output.fec.on && !output.fec.arena);
	close(rx);
	return failures;
}

/* Parity the socket refuses is fec.parity_drops, never socket_drops or
 * send_errors: those count video (the sidecar's transport_drops and the
 * frame's fec_lost0 baseline).  A unix:// peer queue with room for exactly
 * the frame's video refuses its parity. */
static int test_star6e_output_fec_parity_drops(void)
{
	static uint8_t fill[12 + 1400]; /* header + payload, as sent below */
	uint8_t header[12] = { 0x80, 97, 0, 0, 0, 0, 0x10, 0, 0x12, 0x34, 0x56, 0x78 };
	uint8_t payload[1400];
	Star6eOutputSetup setup;
	Star6eOutput output;
	char name[64], uri[96];
	int failures = 0, rx, flags, queued = 0;
	const int video = 8;

	snprintf(name, sizeof(name), "test_star6e_fec_pdrop_%ld", (long)getpid());
	rx = create_unix_receiver(name);
	CHECK("fec pdrop: receiver", rx >= 0);
	snprintf(uri, sizeof(uri), "unix://%s", name);
	CHECK("fec pdrop: prepare", star6e_output_prepare(&setup, uri, 0) == 0);
	setup.fec = 1;
	CHECK("fec pdrop: init", star6e_output_init(&output, &setup) == 0 &&
		output.fec.arena);

	/* Fill the peer queue, then free exactly `video` datagrams of the
	 * size the frame sends: the video fits, its larger parity does not. */
	memset(fill, 'F', sizeof(fill));
	flags = fcntl(output.socket_handle, F_GETFL, 0);
	(void)fcntl(output.socket_handle, F_SETFL, flags | O_NONBLOCK);
	while (sendto(output.socket_handle, fill, 12 + sizeof(payload), 0,
	    (const struct sockaddr *)&output.dst, output.dst_len) > 0)
		queued++;
	(void)fcntl(output.socket_handle, F_SETFL, flags);
	CHECK("fec pdrop: queue holds more than the frame", queued > video);
	for (int i = 0; i < video; i++)
		(void)recv(rx, fill, sizeof(fill), MSG_DONTWAIT);

	memset(payload, 'V', sizeof(payload));
	star6e_output_begin_frame(&output);
	for (int i = 0; i < video; i++) {
		header[1] = (uint8_t)(97 | (i == video - 1 ? 0x80 : 0));
		header[3] = (uint8_t)i;
		(void)star6e_output_send_rtp_parts(&output, header, 12, payload, 3,
			payload + 3, sizeof(payload) - 3);
	}
	(void)star6e_output_end_frame(&output);

	CHECK("fec pdrop: the video went out, uncounted as lost",
		output.socket_drops == 0 && output.send_errors == 0);
	CHECK("fec pdrop: refused parity is fec.parity_drops",
		output.fec.parity_drops > 0 && output.fec.parity_pkts == 0);
	CHECK("fec pdrop: not unprotected (parity was built)",
		output.fec.unprotected == 0);
	star6e_output_teardown(&output);
	close(rx);
	return failures;
}

static int test_star6e_output_unix_send_rtp(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	uint8_t header[12] = { 0x80, 97, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3 };
	uint8_t payload[4] = { 1, 2, 3, 4 };
	uint8_t buf[16];
	char name[64];
	char uri[96];
	ssize_t received;
	int recv_socket;
	int failures = 0;
	int ret;

	snprintf(name, sizeof(name), "test_star6e_unix_rtp_%ld", (long)getpid());
	recv_socket = create_unix_receiver(name);
	CHECK("star6e unix rtp receiver", recv_socket >= 0);
	snprintf(uri, sizeof(uri), "unix://%s", name);
	ret = star6e_output_prepare(&setup, uri, 1);
	CHECK("star6e unix rtp prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e unix rtp init", ret == 0);
	CHECK("star6e unix rtp transport", output.transport == VENC_OUTPUT_URI_UNIX);
	CHECK("star6e unix rtp connected udp ignored", output.connected_udp == 0);
	ret = star6e_output_send_rtp_parts(&output, header, sizeof(header), payload,
		sizeof(payload), NULL, 0);
	CHECK("star6e unix rtp send", ret == 0);
	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("star6e unix rtp recv size",
		received == (ssize_t)(sizeof(header) + sizeof(payload)));
	CHECK("star6e unix rtp recv data",
		received == (ssize_t)(sizeof(header) + sizeof(payload)) &&
		memcmp(buf, header, sizeof(header)) == 0 &&
		memcmp(buf + sizeof(header), payload, sizeof(payload)) == 0);
	star6e_output_teardown(&output);
	close(recv_socket);
	return failures;
}

static int test_star6e_output_send_frame_rtp_dispatch(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	MI_VENC_Pack_t pack = {0};
	MI_VENC_Stream_t stream = {0};
	uint8_t data[4] = { 0 };
	size_t expected = 1234;
	size_t actual;
	int failures = 0;
	int ret;

	g_test_star6e_rtp_send_called = 0;
	g_test_star6e_rtp_send_valid = 0;
	pack.data = data;
	pack.length = sizeof(data);
	stream.count = 1;
	stream.packet = &pack;
	ret = star6e_output_prepare(&setup, "udp://127.0.0.1:5600", 0);
	CHECK("star6e output send frame rtp prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e output send frame rtp init", ret == 0);
	actual = star6e_output_send_frame(&output, &stream, test_star6e_output_rtp_send_stub, &expected);
	CHECK("star6e output send frame rtp callback called",
		g_test_star6e_rtp_send_called == 1);
	CHECK("star6e output send frame rtp callback args",
		g_test_star6e_rtp_send_valid == 1);
	CHECK("star6e output send frame rtp return", actual == expected);
	star6e_output_teardown(&output);
	return failures;
}

static int test_star6e_output_empty_server_prepare(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	int failures = 0;
	int ret;

	ret = star6e_output_prepare(&setup, "", 0);
	CHECK("star6e output empty prepare", ret == 0);
	CHECK("star6e output empty prepare has no server", setup.has_server == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e output empty init", ret == 0);
	CHECK("star6e output empty socket", output.socket_handle == -1);
	star6e_output_teardown(&output);
	return failures;
}

static int test_star6e_audio_output_reset_state(void)
{
	Star6eAudioOutput audio_output;
	int failures = 0;

	memset(&audio_output, 0xA5, sizeof(audio_output));
	star6e_audio_output_reset(&audio_output);
	CHECK("star6e audio output reset socket", audio_output.socket_handle == -1);
	CHECK("star6e audio output reset port", star6e_audio_output_port(&audio_output) == 0);
	return failures;
}

static int test_star6e_audio_output_send_rtp(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state;
	uint8_t payload[5] = { 1, 2, 3, 4, 5 };
	uint8_t buf[32];
	char uri[64];
	uint16_t port;
	ssize_t received;
	int recv_socket;
	int failures = 0;
	int ret;

	recv_socket = create_udp_receiver(&port);
	CHECK("star6e audio rtp receiver", recv_socket >= 0);
	snprintf(uri, sizeof(uri), "udp://127.0.0.1:%u", port);
	ret = star6e_output_prepare(&setup, uri, 0);
	CHECK("star6e audio rtp prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e audio rtp output init", ret == 0);
	ret = star6e_audio_output_init(&audio_output, &output, 0);
	CHECK("star6e audio rtp init", ret == 0);
	CHECK("star6e audio rtp port", star6e_audio_output_port(&audio_output) == port);

	memset(&rtp_state, 0, sizeof(rtp_state));
	rtp_state.seq = 0x1234;
	rtp_state.timestamp = 0x01020304;
	rtp_state.ssrc = 0x05060708;
	rtp_state.payload_type = 110;

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload),
		&rtp_state, 320);
	CHECK("star6e audio rtp send", ret == 0);

	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("star6e audio rtp recv size",
		received == (ssize_t)(12 + sizeof(payload)));
	CHECK("star6e audio rtp payload type",
		received >= 12 && buf[1] == 110);
	CHECK("star6e audio rtp seq",
		received >= 4 && buf[2] == 0x12 && buf[3] == 0x34);
	CHECK("star6e audio rtp timestamp",
		received >= 8 && buf[4] == 0x01 && buf[5] == 0x02 &&
		buf[6] == 0x03 && buf[7] == 0x04);
	CHECK("star6e audio rtp ssrc",
		received >= 12 && buf[8] == 0x05 && buf[9] == 0x06 &&
		buf[10] == 0x07 && buf[11] == 0x08);
	CHECK("star6e audio rtp payload",
		received >= (ssize_t)(12 + sizeof(payload)) &&
		memcmp(buf + 12, payload, sizeof(payload)) == 0);
	CHECK("star6e audio rtp seq advance", rtp_state.seq == 0x1235);
	CHECK("star6e audio rtp timestamp advance",
		rtp_state.timestamp == 0x01020304u + 320u);

	/* A retarget in progress (odd transport_gen) drops the frame, but RTP
	 * time and sequence still advance, so the receiver sees a gap rather
	 * than later audio shifted against video. */
	output.transport_gen++;
	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload),
		&rtp_state, 320);
	CHECK("star6e audio rtp torn target dropped", ret != 0 &&
		recv(recv_socket, buf, sizeof(buf), MSG_DONTWAIT) < 0);
	CHECK("star6e audio rtp drop advances seq and timestamp",
		rtp_state.seq == 0x1236 &&
		rtp_state.timestamp == 0x01020304u + 640u);
	output.transport_gen++;
	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload),
		&rtp_state, 320);
	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("star6e audio rtp after drop: gap in seq, time kept",
		ret == 0 && received >= 8 && buf[2] == 0x12 && buf[3] == 0x36 &&
		buf[4] == 0x01 && buf[5] == 0x02 && buf[6] == 0x05 &&
		buf[7] == 0x84);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(recv_socket);
	return failures;
}

static int test_star6e_audio_output_shared_apply_server(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state = { .payload_type = 110 };
	uint8_t payload[3] = { 9, 8, 7 };
	uint8_t buf[16];
	char uri_a[64];
	char uri_b[64];
	uint16_t port_a;
	uint16_t port_b;
	ssize_t received;
	int recv_socket_a;
	int recv_socket_b;
	int failures = 0;
	int ret;

	recv_socket_a = create_udp_receiver(&port_a);
	CHECK("star6e audio shared receiver a", recv_socket_a >= 0);
	recv_socket_b = create_udp_receiver(&port_b);
	CHECK("star6e audio shared receiver b", recv_socket_b >= 0);
	snprintf(uri_a, sizeof(uri_a), "udp://127.0.0.1:%u", port_a);
	snprintf(uri_b, sizeof(uri_b), "udp://127.0.0.1:%u", port_b);

	ret = star6e_output_prepare(&setup, uri_a, 0);
	CHECK("star6e audio shared prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e audio shared output init", ret == 0);
	ret = star6e_audio_output_init(&audio_output, &output, 0);
	CHECK("star6e audio shared init", ret == 0);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio shared send a", ret == 0);
	received = recv(recv_socket_a, buf, sizeof(buf), 0);
	CHECK("star6e audio shared recv a size", received == 15);
	CHECK("star6e audio shared recv a data",
		received == 15 && buf[0] == 0x80 && buf[1] == 110 &&
		memcmp(buf + 12, payload, sizeof(payload)) == 0);

	ret = star6e_output_apply_server(&output, uri_b);
	CHECK("star6e audio shared apply server", ret == 0);
	CHECK("star6e audio shared port update",
		star6e_audio_output_port(&audio_output) == port_b);
	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio shared send b", ret == 0);
	received = recv(recv_socket_b, buf, sizeof(buf), 0);
	CHECK("star6e audio shared recv b size", received == 15);
	CHECK("star6e audio shared recv b data",
		received == 15 && buf[0] == 0x80 && buf[1] == 110 &&
		memcmp(buf + 12, payload, sizeof(payload)) == 0);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(recv_socket_b);
	close(recv_socket_a);
	return failures;
}

static int test_star6e_audio_output_shared_switch_udp_to_unix(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state = { .payload_type = 110 };
	uint8_t payload[3] = { 7, 6, 5 };
	uint8_t buf[16];
	char udp_uri[64];
	char unix_name[64];
	char unix_uri[96];
	uint16_t udp_port;
	ssize_t received;
	int udp_socket;
	int unix_socket;
	int failures = 0;
	int ret;

	udp_socket = create_udp_receiver(&udp_port);
	CHECK("star6e audio udp->unix receiver udp", udp_socket >= 0);
	snprintf(unix_name, sizeof(unix_name), "test_star6e_audio_udp_unix_%ld",
		(long)getpid());
	unix_socket = create_unix_receiver(unix_name);
	CHECK("star6e audio udp->unix receiver unix", unix_socket >= 0);
	snprintf(udp_uri, sizeof(udp_uri), "udp://127.0.0.1:%u", udp_port);
	snprintf(unix_uri, sizeof(unix_uri), "unix://%s", unix_name);

	ret = star6e_output_prepare(&setup, udp_uri, 0);
	CHECK("star6e audio udp->unix prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e audio udp->unix output init", ret == 0);
	ret = star6e_audio_output_init(&audio_output, &output, 0);
	CHECK("star6e audio udp->unix audio init", ret == 0);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio udp->unix send udp", ret == 0);
	received = recv(udp_socket, buf, sizeof(buf), 0);
	CHECK("star6e audio udp->unix recv udp size", received == 15);

	ret = star6e_output_apply_server(&output, unix_uri);
	CHECK("star6e audio udp->unix apply unix", ret == 0);
	CHECK("star6e audio udp->unix shared port reset",
		star6e_audio_output_port(&audio_output) == 0);
	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio udp->unix send unix", ret == 0);
	received = recv(unix_socket, buf, sizeof(buf), 0);
	CHECK("star6e audio udp->unix recv unix size", received == 15);
	CHECK("star6e audio udp->unix recv unix data",
		received == 15 && buf[0] == 0x80 && buf[1] == 110 &&
		memcmp(buf + 12, payload, sizeof(payload)) == 0);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(unix_socket);
	close(udp_socket);
	return failures;
}

static int test_star6e_audio_output_dedicated_port(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state = { .payload_type = 110 };
	uint8_t payload[2] = { 4, 2 };
	uint8_t buf[16];
	char video_uri_a[64];
	char video_uri_b[64];
	uint16_t video_port_a;
	uint16_t video_port_b;
	uint16_t audio_port;
	ssize_t received;
	int recv_socket_video_a;
	int recv_socket_video_b;
	int recv_socket_audio;
	int failures = 0;
	int ret;

	recv_socket_video_a = create_udp_receiver(&video_port_a);
	CHECK("star6e audio dedicated receiver video a", recv_socket_video_a >= 0);
	recv_socket_video_b = create_udp_receiver(&video_port_b);
	CHECK("star6e audio dedicated receiver video b", recv_socket_video_b >= 0);
	recv_socket_audio = create_udp_receiver(&audio_port);
	CHECK("star6e audio dedicated receiver audio", recv_socket_audio >= 0);

	snprintf(video_uri_a, sizeof(video_uri_a), "udp://127.0.0.1:%u", video_port_a);
	snprintf(video_uri_b, sizeof(video_uri_b), "udp://127.0.0.1:%u", video_port_b);

	ret = star6e_output_prepare(&setup, video_uri_a, 0);
	CHECK("star6e audio dedicated prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e audio dedicated output init", ret == 0);
	ret = star6e_audio_output_init(&audio_output, &output, audio_port);
	CHECK("star6e audio dedicated init", ret == 0);
	CHECK("star6e audio dedicated port",
		star6e_audio_output_port(&audio_output) == audio_port);

	ret = star6e_output_apply_server(&output, video_uri_b);
	CHECK("star6e audio dedicated apply server", ret == 0);
	CHECK("star6e audio dedicated port stable",
		star6e_audio_output_port(&audio_output) == audio_port);
	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio dedicated send", ret == 0);

	received = recv(recv_socket_audio, buf, sizeof(buf), 0);
	CHECK("star6e audio dedicated recv size", received == 14);
	CHECK("star6e audio dedicated recv data",
		received == 14 && buf[0] == 0x80 && buf[1] == 110 &&
		memcmp(buf + 12, payload, sizeof(payload)) == 0);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(recv_socket_audio);
	close(recv_socket_video_b);
	close(recv_socket_video_a);
	return failures;
}

static int test_star6e_audio_output_unix_dedicated_local_udp(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state = { .payload_type = 110 };
	uint8_t payload[2] = { 4, 2 };
	uint8_t buf[16];
	char unix_name_a[64];
	char unix_name_b[64];
	char unix_uri_a[96];
	char unix_uri_b[96];
	uint16_t audio_port;
	ssize_t received;
	int recv_socket_audio;
	int recv_socket_unix_a;
	int recv_socket_unix_b;
	int failures = 0;
	int ret;

	snprintf(unix_name_a, sizeof(unix_name_a), "test_star6e_audio_unix_a_%ld",
		(long)getpid());
	snprintf(unix_name_b, sizeof(unix_name_b), "test_star6e_audio_unix_b_%ld",
		(long)getpid());
	recv_socket_unix_a = create_unix_receiver(unix_name_a);
	CHECK("star6e audio unix dedicated receiver a", recv_socket_unix_a >= 0);
	recv_socket_unix_b = create_unix_receiver(unix_name_b);
	CHECK("star6e audio unix dedicated receiver b", recv_socket_unix_b >= 0);
	recv_socket_audio = create_udp_receiver(&audio_port);
	CHECK("star6e audio unix dedicated receiver audio", recv_socket_audio >= 0);
	snprintf(unix_uri_a, sizeof(unix_uri_a), "unix://%s", unix_name_a);
	snprintf(unix_uri_b, sizeof(unix_uri_b), "unix://%s", unix_name_b);

	ret = star6e_output_prepare(&setup, unix_uri_a, 0);
	CHECK("star6e audio unix dedicated prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e audio unix dedicated output init", ret == 0);
	ret = star6e_audio_output_init(&audio_output, &output, audio_port);
	CHECK("star6e audio unix dedicated init", ret == 0);
	CHECK("star6e audio unix dedicated port",
		star6e_audio_output_port(&audio_output) == audio_port);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio unix dedicated send a", ret == 0);
	received = recv(recv_socket_audio, buf, sizeof(buf), 0);
	CHECK("star6e audio unix dedicated recv a size", received == 14);
	CHECK("star6e audio unix dedicated recv a data",
		received == 14 && buf[0] == 0x80 && buf[1] == 110 &&
		memcmp(buf + 12, payload, sizeof(payload)) == 0);

	ret = star6e_output_apply_server(&output, unix_uri_b);
	CHECK("star6e audio unix dedicated apply b", ret == 0);
	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("star6e audio unix dedicated send b", ret == 0);
	received = recv(recv_socket_audio, buf, sizeof(buf), 0);
	CHECK("star6e audio unix dedicated recv b size", received == 14);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(recv_socket_audio);
	close(recv_socket_unix_b);
	close(recv_socket_unix_a);
	return failures;
}

static int test_star6e_audio_output_shared_teardown_keeps_video_socket(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	uint8_t header[12] = { 0x80, 97, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3 };
	uint8_t payload[4] = { 1, 2, 3, 4 };
	uint8_t buf[16];
	char uri[64];
	uint16_t port;
	ssize_t received;
	int recv_socket;
	int failures = 0;
	int ret;

	recv_socket = create_udp_receiver(&port);
	CHECK("star6e audio shared teardown receiver", recv_socket >= 0);
	snprintf(uri, sizeof(uri), "udp://127.0.0.1:%u", port);
	ret = star6e_output_prepare(&setup, uri, 0);
	CHECK("star6e audio shared teardown prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("star6e audio shared teardown output init", ret == 0);
	ret = star6e_audio_output_init(&audio_output, &output, 0);
	CHECK("star6e audio shared teardown init", ret == 0);

	star6e_audio_output_teardown(&audio_output);
	ret = star6e_output_send_rtp_parts(&output, header, sizeof(header), payload,
		sizeof(payload), NULL, 0);
	CHECK("star6e audio shared teardown video send", ret == 0);
	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("star6e audio shared teardown recv size",
		received == (ssize_t)(sizeof(header) + sizeof(payload)));

	star6e_output_teardown(&output);
	close(recv_socket);
	return failures;
}

static int test_audio_target_cache_gen_tracks_transport(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state = { .payload_type = 110 };
	uint8_t payload[2] = { 0xAB, 0xCD };
	uint8_t buf[16];
	char uri_a[64];
	char uri_b[64];
	uint16_t port_a;
	uint16_t port_b;
	uint32_t gen_after_init;
	ssize_t received;
	int recv_a;
	int recv_b;
	int failures = 0;
	int ret;

	recv_a = create_udp_receiver(&port_a);
	CHECK("cache gen receiver a", recv_a >= 0);
	recv_b = create_udp_receiver(&port_b);
	CHECK("cache gen receiver b", recv_b >= 0);
	snprintf(uri_a, sizeof(uri_a), "udp://127.0.0.1:%u", port_a);
	snprintf(uri_b, sizeof(uri_b), "udp://127.0.0.1:%u", port_b);

	ret = star6e_output_prepare(&setup, uri_a, 0);
	CHECK("cache gen prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("cache gen output init", ret == 0);
	gen_after_init = output.transport_gen;
	CHECK("cache gen init > 0", gen_after_init > 0);

	ret = star6e_audio_output_init(&audio_output, &output, 0);
	CHECK("cache gen audio init", ret == 0);
	CHECK("cache starts invalid", audio_output.cache_valid == 0);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("cache gen send a", ret == 0);
	received = recv(recv_a, buf, sizeof(buf), 0);
	CHECK("cache gen recv a", received == 14);
	CHECK("cache now valid", audio_output.cache_valid == 1);
	CHECK("cached gen matches", audio_output.cached_gen == gen_after_init);

	ret = star6e_output_apply_server(&output, uri_b);
	CHECK("cache gen apply server", ret == 0);
	CHECK("gen incremented", output.transport_gen == gen_after_init + 2);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("cache gen send b", ret == 0);
	received = recv(recv_b, buf, sizeof(buf), 0);
	CHECK("cache gen recv b", received == 14);
	CHECK("cached gen updated", audio_output.cached_gen == gen_after_init + 2);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(recv_b);
	close(recv_a);
	return failures;
}

static int test_audio_target_cache_hit_stable(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	Star6eAudioOutput audio_output;
	RtpPacketizerState rtp_state = { .payload_type = 110 };
	uint8_t payload[2] = { 0x11, 0x22 };
	uint8_t buf[16];
	char uri[64];
	uint16_t port;
	uint32_t gen_after_init;
	ssize_t received;
	int recv_socket;
	int failures = 0;
	int ret;

	recv_socket = create_udp_receiver(&port);
	CHECK("cache hit receiver", recv_socket >= 0);
	snprintf(uri, sizeof(uri), "udp://127.0.0.1:%u", port);

	ret = star6e_output_prepare(&setup, uri, 0);
	CHECK("cache hit prepare", ret == 0);
	ret = star6e_output_init(&output, &setup);
	CHECK("cache hit output init", ret == 0);
	gen_after_init = output.transport_gen;

	ret = star6e_audio_output_init(&audio_output, &output, 0);
	CHECK("cache hit audio init", ret == 0);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("cache hit send 1", ret == 0);
	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("cache hit recv 1", received == 14);
	CHECK("cache valid after send 1", audio_output.cache_valid == 1);
	CHECK("cached gen after send 1", audio_output.cached_gen == gen_after_init);

	ret = star6e_audio_output_send_rtp(&audio_output, payload, sizeof(payload), &rtp_state, 0);
	CHECK("cache hit send 2", ret == 0);
	received = recv(recv_socket, buf, sizeof(buf), 0);
	CHECK("cache hit recv 2", received == 14);
	CHECK("gen unchanged", output.transport_gen == gen_after_init);
	CHECK("cache still valid", audio_output.cache_valid == 1);

	star6e_audio_output_teardown(&audio_output);
	star6e_output_teardown(&output);
	close(recv_socket);
	return failures;
}

/* venc_observe_pressure is telemetry-only: a 75/50 hysteresis flag plus a
 * "frames observed in pressure" counter.  Skip-on-pressure was rolled back
 * (broke H.265 reference chains), so nothing here directs a skip. */
static int test_star6e_output_backpressure_hysteresis(void)
{
	Star6eOutputSetup setup;
	int in_pressure = 0;
	uint32_t drops = 0;
	int failures = 0;

	/* NULL outputs are ignored, not dereferenced. */
	venc_observe_pressure(90, NULL, &drops);
	venc_observe_pressure(90, &in_pressure, NULL);
	CHECK("bp null args ignored", in_pressure == 0 && drops == 0);

	/* Empty / below high water (74%) — no pressure, nothing counted. */
	venc_observe_pressure(0, &in_pressure, &drops);
	CHECK("bp empty in_pressure", in_pressure == 0);
	venc_observe_pressure(74, &in_pressure, &drops);
	CHECK("bp 74pct in_pressure", in_pressure == 0);
	CHECK("bp 74pct drops unchanged", drops == 0);

	/* At high water (75%) — enter pressure, counter ticks. */
	venc_observe_pressure(VENC_PRESSURE_HIGH_WATER_PCT, &in_pressure, &drops);
	CHECK("bp 75pct in_pressure", in_pressure == 1);
	CHECK("bp 75pct drop counted", drops == 1);

	/* Between low and high — must STAY in pressure (hysteresis). */
	venc_observe_pressure(60, &in_pressure, &drops);
	CHECK("bp 60pct still in_pressure", in_pressure == 1);
	CHECK("bp 60pct drop incremented", drops == 2);

	/* At low water (50%) — must STAY in pressure (strict <). */
	venc_observe_pressure(VENC_PRESSURE_LOW_WATER_PCT, &in_pressure, &drops);
	CHECK("bp 50pct still in_pressure", in_pressure == 1);
	CHECK("bp 50pct drop incremented", drops == 3);

	/* Below low water (49%) — exit pressure; that frame is not counted. */
	venc_observe_pressure(49, &in_pressure, &drops);
	CHECK("bp 49pct in_pressure cleared", in_pressure == 0);
	CHECK("bp 49pct drops unchanged", drops == 3);

	/* Re-entry needs high water again, not just low water. */
	venc_observe_pressure(74, &in_pressure, &drops);
	CHECK("bp 74pct after exit still clear", in_pressure == 0);

	/* UDP output — observation runs but stays at 0% fill (no receiver
	 * to back the kernel send queue up). */
	{
		uint16_t port = 0;
		int recv_fd = create_udp_receiver(&port);
		Star6eOutput udp_out;
		char udp_uri[64];

		CHECK("bp udp recv socket", recv_fd >= 0);
		snprintf(udp_uri, sizeof(udp_uri), "udp://127.0.0.1:%u", port);
		CHECK("bp udp prepare",
			star6e_output_prepare(&setup, udp_uri, 0) == 0);
		CHECK("bp udp init", star6e_output_init(&udp_out, &setup) == 0);
		star6e_output_observe_pressure(&udp_out);
		CHECK("bp udp in_pressure", udp_out.pressure.in_pressure == 0);
		{
			RtpSidecarTransportInfo ti;

			udp_out.pressure.last_fill_pct = 42;
			udp_out.pressure.last_full_drops = 7;
			udp_out.pressure.last_writes = 9;
			CHECK("bp trailer from the cache",
				venc_pressure_transport_info(&udp_out.pressure,
					NULL, udp_out.transport,
					udp_out.socket_handle, &ti) == &ti &&
				ti.fill_pct == 42 && ti.transport_drops == 7 &&
				ti.packets_sent == 9);
			CHECK("bp no fill source, no trailer",
				venc_pressure_transport_info(&udp_out.pressure,
					NULL, udp_out.transport, -1, &ti) == NULL);
		}
		star6e_output_teardown(&udp_out);
		if (recv_fd >= 0)
			close(recv_fd);
	}

	return failures;
}

/* The stall-mode send (CV610 with allowUnixEncoderStall): a BLOCKING unix
 * socket tried with MSG_DONTWAIT refuses at once when the peer is full
 * instead of waiting; that refusal is the calibration event (covered by the
 * backpressure test below).  SO_SNDTIMEO makes a regression that drops the
 * flag fail on the time check instead of hanging. */
static int test_output_socket_dontwait_calibrates_a_blocking_socket(void)
{
	char name[64];
	struct sockaddr_storage dst;
	struct sockaddr_un *un = (struct sockaddr_un *)&dst;
	struct timeval timeout = { .tv_sec = 1, .tv_usec = 0 };
	uint8_t header[12] = { 0x80 }, payload[1400];
	struct timespec t0, t1;
	socklen_t dst_len;
	int recv_fd, fd, sent = 0, ret = 0, err = 0, failures = 0;
	long ms;

	snprintf(name, sizeof(name), "test_unix_dontwait_%ld", (long)getpid());
	recv_fd = create_unix_receiver(name);
	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK("dontwait sockets", recv_fd >= 0 && fd >= 0);
	memset(&dst, 0, sizeof(dst));
	un->sun_family = AF_UNIX;
	memcpy(un->sun_path + 1, name, strlen(name));
	dst_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	memset(payload, 'X', sizeof(payload));
	for (int i = 0; i < 4096; i++) {
		clock_gettime(CLOCK_MONOTONIC, &t0);
		ret = output_socket_send_parts_flags(fd, &dst, dst_len, 0,
			header, sizeof(header), payload, sizeof(payload), NULL, 0,
			MSG_DONTWAIT);
		err = errno;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		if (ret != 0)
			break;
		sent++;
	}
	ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	CHECK("dontwait filled the peer", sent > 0 && ret != 0 && err == EAGAIN);
	CHECK("dontwait refused without waiting", ms < 100);
	if (fd >= 0) close(fd);
	if (recv_fd >= 0) close(recv_fd);
	return failures;
}

/* UNIX datagram backpressure: with a receiver bound but not reading, the
 * sender's SIOCOUTQ rises until SO_SNDBUF caps it.  We send raw bytes
 * directly through output->socket_handle so the test doesn't depend on
 * the higher-level RTP send path; the hysteresis state machine itself
 * is already covered by the venc_observe_pressure unit test.  This test specifically validates
 * the UNIX-fill plumbing and the observe_pressure transport switch. */
static int test_star6e_output_unix_backpressure(void)
{
	char abstract_name[64];
	char uri[80];
	Star6eOutputSetup setup;
	Star6eOutput output;
	int recv_fd = -1;
	int failures = 0;

	snprintf(abstract_name, sizeof(abstract_name),
		"test_unix_bp_%ld", (long)getpid());
	recv_fd = create_unix_receiver(abstract_name);
	CHECK("unix bp recv socket", recv_fd >= 0);

	snprintf(uri, sizeof(uri), "unix://%s", abstract_name);
	CHECK("unix bp prepare",
		star6e_output_prepare(&setup, uri, 0) == 0);
	CHECK("unix bp init", star6e_output_init(&output, &setup) == 0);
	CHECK("unix bp transport",
		output.transport == VENC_OUTPUT_URI_UNIX);

	/* Empty queue — must not enter pressure. */
	star6e_output_observe_pressure(&output);
	CHECK("unix bp empty in_pressure", output.pressure.in_pressure == 0);

	/* Stuff the queue with MTU-sized RTP payloads — the size that
	 * actually ships — until the kernel refuses.  A saturated queue must
	 * be reported as saturated: the earlier 4096-byte per-skb truesize
	 * estimate over-counted 1400-byte datagrams by ~1.8x and capped the
	 * reportable fill at 61 %, so a fully blocked socket never crossed
	 * the 75 % high-water mark and unix:// backpressure never fired. */
	{
		char payload[1400];
		int sent = 0;
		int flags;

		memset(payload, 'X', sizeof(payload));
		flags = fcntl(output.socket_handle, F_GETFL, 0);
		(void)fcntl(output.socket_handle, F_SETFL, flags | O_NONBLOCK);
		for (int i = 0; i < 4096; i++) {
			ssize_t n = sendto(output.socket_handle, payload,
				sizeof(payload), 0,
				(const struct sockaddr *)&output.dst,
				output.dst_len);
			if (n > 0) sent++;
			else break;
		}
		CHECK("unix bp pumped some packets", sent > 0);
		(void)fcntl(output.socket_handle, F_SETFL, flags);
		/* The refusal above is the calibration event the send path
		 * uses in production. */
		output_socket_note_saturation(output.socket_handle,
			&output.send_queue);
	}

	/* A saturated queue must read as saturated and must trip pressure —
	 * unconditionally, not "if it happens to reach 75". */
	{
		uint8_t fill_pct = 0;
		int got_fill = output_socket_get_fill_pct(
			output.socket_handle,
			&output.send_queue, &fill_pct);
		CHECK("unix bp fill_pct readable", got_fill == 0);
		CHECK("unix bp sndbuf capacity captured",
			output.send_queue.sndbuf_capacity > 0);
		CHECK("unix bp capacity calibrated",
			output.send_queue.unix_capacity > 0);
		CHECK("unix bp saturated reads >= high water",
			fill_pct >= VENC_PRESSURE_HIGH_WATER_PCT);

		star6e_output_observe_pressure(&output);
		CHECK("unix bp entered pressure", output.pressure.in_pressure == 1);
		CHECK("unix bp drop counted", output.pressure.pressure_drops > 0);
		CHECK("unix bp cached fill",
			output.pressure.last_fill_pct >= VENC_PRESSURE_HIGH_WATER_PCT);
	}

	/* Draining the receiver must release the pressure flag — proves the
	 * calibrated denominator tracks both directions, not just a value
	 * pinned at 100. */
	{
		char sink[2048];
		uint8_t fill_pct = 100;

		while (recv(recv_fd, sink, sizeof(sink), MSG_DONTWAIT) > 0)
			;
		CHECK("unix bp drained fill readable",
			output_socket_get_fill_pct(output.socket_handle,
				&output.send_queue, &fill_pct) == 0);
		CHECK("unix bp drained below low water",
			fill_pct < VENC_PRESSURE_LOW_WATER_PCT);
		star6e_output_observe_pressure(&output);
		CHECK("unix bp left pressure", output.pressure.in_pressure == 0);
	}

	star6e_output_teardown(&output);
	if (recv_fd >= 0)
		close(recv_fd);
	return failures;
}

/* Wrapper-level cache: star6e_output_observe_pressure() must take the
 * unix:// fill source and mirror the socket lifetime counters into the
 * last_* fields the sidecar trailer and /api/v1/transport/status read.
 * Without a fill source it must clear in_pressure and leave the cache. */
static int test_star6e_output_observe_pressure_caches(void)
{
	char abstract_name[64];
	char uri[80];
	Star6eOutputSetup setup;
	Star6eOutput output;
	int recv_fd;
	int failures = 0;

	snprintf(abstract_name, sizeof(abstract_name),
		"test_unix_cache_%ld", (long)getpid());
	recv_fd = create_unix_receiver(abstract_name);
	CHECK("cache recv socket", recv_fd >= 0);
	snprintf(uri, sizeof(uri), "unix://%s", abstract_name);
	CHECK("cache prepare",
		star6e_output_prepare(&setup, uri, 0) == 0);
	CHECK("cache init", star6e_output_init(&output, &setup) == 0);

	output.socket_writes = 7;
	output.socket_drops = 3;
	output.pressure.last_oversize_drops = 99;
	star6e_output_observe_pressure(&output);
	CHECK("cache empty fill", output.pressure.last_fill_pct == 0);
	CHECK("cache writes", output.pressure.last_writes == 7);
	CHECK("cache full drops", output.pressure.last_full_drops == 3);
	CHECK("cache no oversize on unix", output.pressure.last_oversize_drops == 0);
	CHECK("cache no pressure", output.pressure.in_pressure == 0 &&
		output.pressure.pressure_drops == 0);

	/* No fill source: the flag clears, the cache is left as it was. */
	{
		int fd = output.socket_handle;

		output.socket_handle = -1;
		output.pressure.in_pressure = 1;
		output.socket_writes = 8;
		star6e_output_observe_pressure(&output);
		CHECK("cache no source clears pressure", output.pressure.in_pressure == 0);
		CHECK("cache no source keeps cache", output.pressure.last_writes == 7);
		output.socket_handle = fd;
	}

	star6e_output_teardown(&output);
	if (recv_fd >= 0)
		close(recv_fd);
	return failures;
}

/* A wedged unix:// consumer must not stall the encode thread.
 *
 * These sends run between MI_VENC_GetStream and MI_VENC_ReleaseStream, so
 * an unbounded block holds a VENC output slot and cascades into dropped
 * capture frames.  Before SO_SNDTIMEO + the per-frame flush deadline, a
 * consumer that stopped reading blocked the producer indefinitely.
 *
 * The bound asserted here is deliberately loose (250 ms for a frame that
 * should take ~4 ms) so the test cannot flake on a loaded CI box while
 * still failing outright if the bound is ever removed. */
static int test_star6e_output_unix_flush_is_bounded(void)
{
	char abstract_name[64];
	char uri[80];
	Star6eOutputSetup setup;
	Star6eOutput output;
	int recv_fd = -1;
	int failures = 0;
	uint64_t started;
	uint64_t elapsed;
	uint8_t hdr[12];
	uint8_t payload[1400];

	memset(hdr, 0, sizeof(hdr));
	hdr[0] = 0x80;
	memset(payload, 'Z', sizeof(payload));

	snprintf(abstract_name, sizeof(abstract_name),
		"test_unix_bound_%ld", (long)getpid());
	recv_fd = create_unix_receiver(abstract_name);
	CHECK("unix bound recv socket", recv_fd >= 0);

	snprintf(uri, sizeof(uri), "unix://%s", abstract_name);
	CHECK("unix bound prepare",
		star6e_output_prepare(&setup, uri, 0) == 0);
	CHECK("unix bound init", star6e_output_init(&output, &setup) == 0);
	{
		struct timeval timeout = {0};
		socklen_t timeout_len = sizeof(timeout);

		CHECK("unix bound timeout readable",
			getsockopt(output.socket_handle, SOL_SOCKET, SO_SNDTIMEO,
				&timeout, &timeout_len) == 0);
		CHECK("unix bound timeout enabled",
			timeout.tv_sec != 0 || timeout.tv_usec != 0);
	}

	/* Fill the peer queue before starting the frame so the very first batch
	 * hits congestion. This makes the per-frame budget assertion independent
	 * of the host's configured max_dgram_qlen. */
	{
		int flags = fcntl(output.socket_handle, F_GETFL, 0);

		(void)fcntl(output.socket_handle, F_SETFL, flags | O_NONBLOCK);
		for (;;) {
			ssize_t n = sendto(output.socket_handle, payload,
				sizeof(payload), 0,
				(const struct sockaddr *)&output.dst,
				output.dst_len);
			if (n < 0)
				break;
		}
		(void)fcntl(output.socket_handle, F_SETFL, flags);
	}

	/* A frame can exceed the 64-message sendmmsg batch. The 4 ms budget is
	 * cumulative across those internal flushes: after it is exhausted, all
	 * later packets in this same frame are counted and discarded without
	 * starting another 4 ms window. */
	started = wb_monotonic_us();
	star6e_output_begin_frame(&output);
	for (int i = 0; i < STAR6E_OUTPUT_BATCH_MAX * 4; i++) {
		(void)star6e_output_send_rtp_parts(&output,
			hdr, sizeof(hdr), payload, sizeof(payload),
			NULL, 0);
	}
	(void)star6e_output_end_frame(&output);
	elapsed = wb_monotonic_us() - started;

	CHECK("unix bound flush did not hang", elapsed < 50000);
	CHECK("unix bound exhausted one frame budget",
		output.batch.flush_budget_us == 0);
	CHECK("unix bound discarded rest of frame",
		output.batch.discard_remaining == 1);
	CHECK("unix bound counted transport drops",
		__atomic_load_n(&output.socket_drops, __ATOMIC_RELAXED) > 0);
	CHECK("unix bound congestion not miscounted as error",
		output.send_errors == 0);
	CHECK("unix bound calibrated capacity",
		output.send_queue.unix_capacity > 0);

	star6e_output_teardown(&output);
	if (recv_fd >= 0)
		close(recv_fd);
	return failures;
}

/* Compatibility mode deliberately restores the old blocking contract: a
 * full unix:// peer queue holds the producer until the consumer resumes.
 * The delayed drain proves that the send actually waits, then completes the
 * entire frame without converting queue pressure into transport drops. */
static int test_star6e_output_unix_stall_mode_resumes_without_drops(void)
{
	char abstract_name[64];
	char uri[80];
	Star6eOutputSetup setup;
	Star6eOutput output;
	UnixDrainThread drain = {0};
	pthread_t drain_thread;
	int recv_fd = -1;
	int failures = 0;
	int thread_rc;
	uint64_t started;
	uint64_t elapsed;
	uint8_t hdr[12] = {0};
	uint8_t payload[1400];

	hdr[0] = 0x80;
	memset(payload, 'S', sizeof(payload));
	snprintf(abstract_name, sizeof(abstract_name),
		"test_unix_stall_%ld", (long)getpid());
	recv_fd = create_unix_receiver(abstract_name);
	CHECK("unix stall recv socket", recv_fd >= 0);

	snprintf(uri, sizeof(uri), "unix://%s", abstract_name);
	CHECK("unix stall prepare",
		star6e_output_prepare(&setup, uri, 0) == 0);
	setup.allow_unix_encoder_stall = 1;
	CHECK("unix stall init", star6e_output_init(&output, &setup) == 0);
	{
		struct timeval timeout = { .tv_sec = 1, .tv_usec = 1 };
		socklen_t timeout_len = sizeof(timeout);

		CHECK("unix stall timeout readable",
			getsockopt(output.socket_handle, SOL_SOCKET, SO_SNDTIMEO,
				&timeout, &timeout_len) == 0);
		CHECK("unix stall timeout disabled",
			timeout.tv_sec == 0 && timeout.tv_usec == 0);
	}

	/* Saturate the queue before sending the test frame. */
	{
		int flags = fcntl(output.socket_handle, F_GETFL, 0);

		(void)fcntl(output.socket_handle, F_SETFL, flags | O_NONBLOCK);
		while (sendto(output.socket_handle, payload, sizeof(payload), 0,
		    (const struct sockaddr *)&output.dst, output.dst_len) > 0)
			;
		(void)fcntl(output.socket_handle, F_SETFL, flags);
	}

	drain.socket_handle = recv_fd;
	thread_rc = pthread_create(&drain_thread, NULL, delayed_unix_drain, &drain);
	CHECK("unix stall drain thread", thread_rc == 0);
	if (thread_rc != 0) {
		star6e_output_teardown(&output);
		close(recv_fd);
		return failures;
	}

	started = wb_monotonic_us();
	star6e_output_begin_frame(&output);
	for (int i = 0; i < STAR6E_OUTPUT_BATCH_MAX * 4; i++) {
		(void)star6e_output_send_rtp_parts(&output,
			hdr, sizeof(hdr), payload, sizeof(payload), NULL, 0);
	}
	(void)star6e_output_end_frame(&output);
	elapsed = wb_monotonic_us() - started;
	__atomic_store_n(&drain.stop, 1, __ATOMIC_RELEASE);
	pthread_join(drain_thread, NULL);

	CHECK("unix stall waited for consumer", elapsed >= 10000);
	CHECK("unix stall resumed promptly", elapsed < 1000000);
	CHECK("unix stall batch policy selected",
		output.batch.allow_unix_encoder_stall == 1);
	CHECK("unix stall frame kept", output.batch.discard_remaining == 0);
	CHECK("unix stall no transport drops",
		__atomic_load_n(&output.socket_drops, __ATOMIC_RELAXED) == 0);
	CHECK("unix stall no send errors", output.send_errors == 0);
	CHECK("unix stall sent whole frame",
		__atomic_load_n(&output.socket_writes, __ATOMIC_RELAXED) ==
		STAR6E_OUTPUT_BATCH_MAX * 4);
	CHECK("unix stall consumer drained", drain.packets_read > 0);
	/* The blocking send never fails, so only the non-blocking first try
	 * can see the full queue that calibrates the fill denominator. */
	CHECK("unix stall calibrated capacity",
		output.send_queue.unix_capacity > 0);

	star6e_output_teardown(&output);
	close(recv_fd);
	return failures;
}

/* The same for a datagram sent outside a frame batch (the fallback for a
 * packet too big for a batch slot): it waits for the consumer, is not
 * dropped, and calibrates. */
static int test_star6e_output_unix_stall_single_send_calibrates(void)
{
	char abstract_name[64];
	char uri[80];
	Star6eOutputSetup setup;
	Star6eOutput output;
	UnixDrainThread drain = {0};
	pthread_t drain_thread;
	int recv_fd;
	int failures = 0;
	uint8_t hdr[12] = {0x80};
	uint8_t payload[1400];

	memset(payload, 'T', sizeof(payload));
	snprintf(abstract_name, sizeof(abstract_name),
		"test_unix_stall1_%ld", (long)getpid());
	recv_fd = create_unix_receiver(abstract_name);
	CHECK("unix stall single recv socket", recv_fd >= 0);
	snprintf(uri, sizeof(uri), "unix://%s", abstract_name);
	CHECK("unix stall single prepare",
		star6e_output_prepare(&setup, uri, 0) == 0);
	setup.allow_unix_encoder_stall = 1;
	CHECK("unix stall single init",
		star6e_output_init(&output, &setup) == 0);
	{
		int flags = fcntl(output.socket_handle, F_GETFL, 0);

		(void)fcntl(output.socket_handle, F_SETFL, flags | O_NONBLOCK);
		while (sendto(output.socket_handle, payload, sizeof(payload), 0,
		    (const struct sockaddr *)&output.dst, output.dst_len) > 0)
			;
		(void)fcntl(output.socket_handle, F_SETFL, flags);
	}
	drain.socket_handle = recv_fd;
	if (pthread_create(&drain_thread, NULL, delayed_unix_drain, &drain) != 0) {
		CHECK("unix stall single drain thread", 0);
		star6e_output_teardown(&output);
		close(recv_fd);
		return failures;
	}

	/* No begin_frame: the batch is inactive, so this is the direct send. */
	CHECK("unix stall single sent",
		star6e_output_send_rtp_parts(&output, hdr, sizeof(hdr),
			payload, sizeof(payload), NULL, 0) == 0);
	__atomic_store_n(&drain.stop, 1, __ATOMIC_RELEASE);
	pthread_join(drain_thread, NULL);

	CHECK("unix stall single no drop",
		__atomic_load_n(&output.socket_drops, __ATOMIC_RELAXED) == 0 &&
		output.send_errors == 0);
	CHECK("unix stall single calibrated capacity",
		output.send_queue.unix_capacity > 0);

	star6e_output_teardown(&output);
	close(recv_fd);
	return failures;
}

/* Regression guard for the v0.9.2 rollback: post-encode frame-skip
 * was removed because it broke the H.264/H.265 reference chain.  This
 * test saturates a unix:// peer queue, observes pressure to assert the
 * flag flips, then writes a packet via star6e_output_send_rtp_parts
 * and confirms the packet actually reaches the peer (i.e. the producer
 * NEVER bails out on the basis of in_pressure).  If a future change
 * re-introduces a skip-on-pressure shortcut anywhere in the send path,
 * this assertion fails immediately. */
static int test_star6e_output_always_sends_under_pressure(void)
{
	char name[64];
	char uri[80];
	Star6eOutputSetup setup;
	Star6eOutput output;
	int failures = 0;
	int recv_fd;
	int flags;
	uint32_t writes_before;
	uint8_t sink[2048];
	ssize_t n, last_len = -1;
	uint8_t last[32];
	const uint8_t hdr[12] = { 0x80, 0x97, 0x00, 0x00 };
	const uint8_t pay[8] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22 };

	snprintf(name, sizeof(name), "test_star6e_always_send_%ld",
		(long)getpid());
	recv_fd = create_unix_receiver(name);
	CHECK("always-send recv socket", recv_fd >= 0);
	snprintf(uri, sizeof(uri), "unix://%s", name);
	CHECK("always-send prepare",
		star6e_output_prepare(&setup, uri, 0) == 0);
	CHECK("always-send init", star6e_output_init(&output, &setup) == 0);

	/* Saturate the peer queue so observe_pressure asserts. */
	memset(sink, 'X', 1400);
	flags = fcntl(output.socket_handle, F_GETFL, 0);
	(void)fcntl(output.socket_handle, F_SETFL, flags | O_NONBLOCK);
	for (int i = 0; i < 4096; i++) {
		if (sendto(output.socket_handle, sink, 1400, 0,
		    (const struct sockaddr *)&output.dst, output.dst_len) <= 0)
			break;
	}
	(void)fcntl(output.socket_handle, F_SETFL, flags);
	output_socket_note_saturation(output.socket_handle, &output.send_queue);
	star6e_output_observe_pressure(&output);
	CHECK("always-send pressure asserted", output.pressure.in_pressure == 1);
	CHECK("always-send drop counted", output.pressure.pressure_drops > 0);

	/* Free a few datagrams of room; the cached flag stays set. */
	for (int i = 0; i < 4; i++)
		(void)recv(recv_fd, sink, sizeof(sink), MSG_DONTWAIT);
	CHECK("always-send still in pressure", output.pressure.in_pressure == 1);

	/* Send while in pressure and confirm it went out.  If a regression
	 * made the producer skip while in pressure, the write counter would
	 * not move and the peer would never see the packet. */
	writes_before = __atomic_load_n(&output.socket_writes, __ATOMIC_RELAXED);
	CHECK("always-send rtp send rc",
		star6e_output_send_rtp_parts(&output,
			hdr, sizeof(hdr),
			pay, sizeof(pay),
			NULL, 0) == 0);
	CHECK("always-send socket write happened",
		__atomic_load_n(&output.socket_writes, __ATOMIC_RELAXED) ==
			writes_before + 1);
	while ((n = recv(recv_fd, sink, sizeof(sink), MSG_DONTWAIT)) > 0) {
		last_len = n;
		if ((size_t)n <= sizeof(last))
			memcpy(last, sink, (size_t)n);
	}
	CHECK("always-send packet reached the peer",
		last_len == (ssize_t)(sizeof(hdr) + sizeof(pay)) &&
		memcmp(last, hdr, sizeof(hdr)) == 0 &&
		memcmp(last + sizeof(hdr), pay, sizeof(pay)) == 0);

	star6e_output_teardown(&output);
	if (recv_fd >= 0)
		close(recv_fd);
	return failures;
}

/* ── frame-ring full-drop paths ────────────────────────────────────────── */

static void test_ring_fill_p_frame(MI_VENC_Pack_t *pack,
	MI_VENC_Stream_t *stream, uint8_t *data, size_t len)
{
	memset(pack, 0, sizeof(*pack));
	pack->data = data;
	pack->length = (MI_U32)len;
	pack->packNum = 1;
	pack->packetInfo[0].offset = 0;
	pack->packetInfo[0].length = (MI_U32)len;
	pack->packetInfo[0].packType.h265Nalu = 1;  /* TRAIL_R: breaks chain */
	memset(stream, 0, sizeof(*stream));
	stream->count = 1;
	stream->packet = pack;
}

/* A ring-full drop must discard the frame, count it, and actuate NOTHING.
 * venc measures egress pressure and publishes it; the co-located rate
 * controller (waybeam-link) reads the ring and owns every response.
 *
 * Two separate reasons, and it is worth keeping them apart because only the
 * first is about the ring being full:
 *
 *   1. Categorically, venc no longer requests an IDR on its own -- for any
 *      reason, on any transport.  Recovery belongs to the operator-selected
 *      GOP cadence or to an explicit request (/request/idr, or waybeam-link's
 *      §3.9 RECOVERY_REQUEST from the receiver, which is the only party that
 *      can see whether the decoder is actually broken).
 *   2. In THIS path specifically the request was also futile: it fired when
 *      the ring was full, so the largest frame in the stream could not be
 *      delivered anyway -- measured on a SSC338Q with the consumer stopped,
 *      13 IDRs in 12 s, none of which reached anyone.
 *
 * Reason 2 does NOT extend to the sibling drop paths (a malformed packetInfo
 * table, or an oversize frame aborting mid-append).  Those fire with a ring
 * that has room, and on every transport including plain RTP, so an IDR there
 * would have been delivered.  They are removed under reason 1 alone, and the
 * damage they leave is bounded by GDR rather than by any venc action. */
static int test_star6e_output_frame_ring_full_drop_is_inert(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[8] = { 0, 0, 0, 1, 0x02, 0x01, 0xAA, 0xBB };
	int failures = 0;
	int i;

	CHECK("ring drop prepare", star6e_output_prepare(&setup,
		"frame-shm://test_full_drop", 0) == 0);
	CHECK("ring drop init", star6e_output_init(&output, &setup) == 0);
	test_ring_fill_p_frame(&pack, &stream, data, sizeof(data));

	for (i = 0; i < 8; ++i) {  /* fill all 8 slots */
		CHECK("ring drop fill slot",
			star6e_output_send_frame(&output, &stream, NULL, NULL) > 0);
	}
	CHECK("ring drop 9th drops",
		star6e_output_send_frame(&output, &stream, NULL, NULL) == 0);
	CHECK("ring drop counted",
		output.frame_ring->stats.full_drops == 1);

	/* A standing full ring keeps dropping and keeps counting -- no
	 * pacing state, because nothing is being paced. */
	for (i = 0; i < 5; ++i)
		CHECK("ring drop still drops",
			star6e_output_send_frame(&output, &stream, NULL, NULL) == 0);
	CHECK("ring drop all counted",
		output.frame_ring->stats.full_drops == 6);
	CHECK("ring drop nothing extra written",
		output.frame_ring->stats.writes == 8);

	star6e_output_teardown(&output);
	return failures;
}

/* The IDR flag a frame-shm consumer reads must not depend on how the SDK
 * shaped the keyframe: a pack that is one NAL (packNum == 0) names its type
 * in naluType, and packetInfo[] is not filled then. */
static int test_star6e_output_frame_ring_single_nal_idr(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[8] = { 0, 0, 0, 1, 0, 0x01, 0xAA, 0xBB };
	uint8_t slot[64];
	uint32_t len = 0;
	const VencFrameMeta *meta = (const VencFrameMeta *)slot;
	static const struct { unsigned int packnum, type; int idr; } c[] = {
		{ 0, 19, 1 },  /* one NAL, IDR_W_RADL */
		{ 0, 20, 1 },  /* one NAL, IDR_N_LP */
		{ 0, 1, 0 },   /* one NAL, TRAIL_R */
		{ 1, 19, 1 },  /* packetInfo[] path, unchanged */
	};
	int failures = 0;
	int read_ok;
	unsigned int i;

	CHECK("ring idr prepare", star6e_output_prepare(&setup,
		"frame-shm://test_single_nal_idr", 0) == 0);
	CHECK("ring idr init", star6e_output_init(&output, &setup) == 0);
	for (i = 0; i < sizeof(c) / sizeof(c[0]); ++i) {
		data[4] = (uint8_t)(c[i].type << 1);  /* bytes agree with the metadata */
		test_ring_fill_p_frame(&pack, &stream, data, sizeof(data));
		pack.packNum = c[i].packnum;
		if (c[i].packnum == 0) {
			memset(pack.packetInfo, 0, sizeof(pack.packetInfo));
			pack.naluType.h265Nalu = c[i].type;
		} else {
			pack.packetInfo[0].packType.h265Nalu = c[i].type;
		}
		CHECK("ring idr written",
			star6e_output_send_frame(&output, &stream,
				NULL, NULL) == sizeof(data));
		memset(slot, 0, sizeof(slot));
		read_ok = venc_frame_ring_read(output.frame_ring, slot,
			sizeof(slot), &len) == 0 &&
			len == VENC_FRAME_META_SIZE + sizeof(data);
		CHECK("ring idr read", read_ok);
		CHECK("ring idr flag matches the NAL type", read_ok &&
			!!(meta->flags & VENC_FRAME_FLAG_IDR) == c[i].idr);
	}
	star6e_output_teardown(&output);
	return failures;
}

/* A live fps change shrinks or grows the GDR cycle between two frames: the
 * position wraps into the new cycle and never reaches its length. */
static int test_star6e_output_frame_ring_gdr_resize(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[8] = { 0, 0, 0, 1, 0x02, 0x01, 0xAA, 0xBB };
	uint8_t slot[64];
	uint32_t len = 0;
	const VencFrameMeta *meta = (const VencFrameMeta *)slot;
	static const struct { uint8_t len, pos; } c[] = {
		{ 4, 0 }, { 4, 1 }, { 4, 2 }, { 2, 0 }, { 2, 1 }, { 2, 0 },
		{ 4, 1 }, { 4, 2 }, { 4, 3 }, { 4, 0 },
	};
	int failures = 0;
	unsigned int i;

	CHECK("ring gdr prepare", star6e_output_prepare(&setup,
		"frame-shm://test_gdr_resize", 0) == 0);
	CHECK("ring gdr init", star6e_output_init(&output, &setup) == 0);
	output.gdr_active = 1;
	for (i = 0; i < sizeof(c) / sizeof(c[0]); ++i) {
		output.gdr_cycle_len = c[i].len;
		test_ring_fill_p_frame(&pack, &stream, data, sizeof(data));
		CHECK("ring gdr written",
			star6e_output_send_frame(&output, &stream,
				NULL, NULL) == sizeof(data));
		memset(slot, 0, sizeof(slot));
		CHECK("ring gdr position follows the cycle length",
			venc_frame_ring_read(output.frame_ring, slot,
				sizeof(slot), &len) == 0 &&
			(meta->flags & VENC_FRAME_FLAG_GDR) &&
			meta->gdr_len == c[i].len && meta->gdr_pos == c[i].pos);
	}
	star6e_output_teardown(&output);
	return failures;
}

/* A pack reporting more NALs than packetInfo holds must abort the frame —
 * never ship it truncated — and leave the ring usable. */
static int test_star6e_output_frame_ring_truncation_abort(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[64] = { 0 };
	size_t sent;
	int failures = 0;
	unsigned int k;

	CHECK("ring trunc prepare", star6e_output_prepare(&setup,
		"frame-shm://test_trunc_abort", 0) == 0);
	CHECK("ring trunc init", star6e_output_init(&output, &setup) == 0);

	memset(&pack, 0, sizeof(pack));
	pack.data = data;
	pack.length = sizeof(data);
	pack.packNum = 9;  /* one more than the 8-entry packetInfo table */
	for (k = 0; k < 8; ++k) {
		pack.packetInfo[k].offset = k * 4;
		pack.packetInfo[k].length = 4;
		pack.packetInfo[k].packType.h265Nalu = 1;
	}
	memset(&stream, 0, sizeof(stream));
	stream.count = 1;
	stream.packet = &pack;

	sent = star6e_output_send_frame(&output, &stream, NULL, NULL);
	CHECK("ring trunc aborted", sent == 0);
	CHECK("ring trunc warned once", output.trunc_warned == 1);
	CHECK("ring trunc nothing committed",
		output.frame_ring->stats.writes == 0);
	/* The frame is gone; the consumer must be able to SEE that it is gone.
	 * Before other_drops existed this discard left no trace anywhere in
	 * the shared header. */
	CHECK("ring trunc counted locally", output.bad_au_drops == 1);
	CHECK("ring trunc published to consumer",
		output.frame_ring->hdr->other_drops == 1);
	CHECK("ring trunc not conflated with congestion",
		output.frame_ring->hdr->full_drops == 0);

	/* The abort must leave the ring writable. */
	test_ring_fill_p_frame(&pack, &stream, data, 8);
	CHECK("ring trunc ring still usable",
		star6e_output_send_frame(&output, &stream, NULL, NULL) > 0);

	star6e_output_teardown(&output);
	return failures;
}

static int test_star6e_output_packet_info_validation(void)
{
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[16] = { 0 };
	int failures = 0;

	memset(&pack, 0, sizeof(pack));
	memset(&stream, 0, sizeof(stream));
	CHECK("star packetInfo null stream rejected",
		!star6e_output_stream_packet_info_complete(NULL));
	CHECK("star packetInfo empty stream rejected",
		!star6e_output_stream_packet_info_complete(&stream));

	stream.count = 1;
	stream.packet = &pack;
	CHECK("star packetInfo null data rejected",
		!star6e_output_stream_packet_info_complete(&stream));
	pack.data = data;
	pack.length = sizeof(data);
	CHECK("star packetInfo fallback accepted",
		star6e_output_stream_packet_info_complete(&stream));
	pack.offset = pack.length;
	CHECK("star packetInfo empty fallback rejected",
		!star6e_output_stream_packet_info_complete(&stream));

	pack.offset = 0;
	pack.packNum = 1;
	pack.packetInfo[0].length = 0;
	CHECK("star packetInfo zero descriptor rejected",
		!star6e_output_stream_packet_info_complete(&stream));
	pack.packetInfo[0].offset = pack.length;
	pack.packetInfo[0].length = 1;
	CHECK("star packetInfo offset rejected",
		!star6e_output_stream_packet_info_complete(&stream));
	pack.packetInfo[0].offset = 8;
	pack.packetInfo[0].length = 9;
	CHECK("star packetInfo overrun rejected",
		!star6e_output_stream_packet_info_complete(&stream));
	pack.packetInfo[0].offset = 4;
	pack.packetInfo[0].length = 8;
	CHECK("star packetInfo descriptor accepted",
		star6e_output_stream_packet_info_complete(&stream));

	return failures;
}

/* ── star6e_output_stream_flatten: the async recorder's copy ──────────── */

static int test_star6e_flatten_concatenates_nals_in_order(void)
{
	MI_VENC_Pack_t packs[2];
	MI_VENC_Stream_t stream;
	uint8_t d0[16], d1[8];
	uint8_t *out;
	size_t len = 0;
	int is_idr = -1;
	int failures = 0;
	int i;

	for (i = 0; i < 16; i++) d0[i] = (uint8_t)(0x10 + i);
	for (i = 0; i < 8; i++)  d1[i] = (uint8_t)(0xA0 + i);

	memset(packs, 0, sizeof(packs));
	memset(&stream, 0, sizeof(stream));
	/* pack 0: two descriptors, deliberately not covering the whole pack */
	packs[0].data = d0;
	packs[0].length = 16;
	packs[0].packNum = 2;
	packs[0].packetInfo[0].offset = 0;  packs[0].packetInfo[0].length = 4;
	packs[0].packetInfo[1].offset = 8;  packs[0].packetInfo[1].length = 4;
	/* pack 1: the packNum == 0 fallback, honouring offset */
	packs[1].data = d1;
	packs[1].length = 8;
	packs[1].offset = 2;
	packs[1].packNum = 0;
	stream.packet = packs;
	stream.count = 2;

	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten returned a buffer", out != NULL);
	CHECK("flatten length is the sum of the spans", len == 4 + 4 + 6);
	if (out && len == 14) {
		CHECK("flatten span 1 verbatim", memcmp(out, d0, 4) == 0);
		CHECK("flatten span 2 verbatim", memcmp(out + 4, d0 + 8, 4) == 0);
		CHECK("flatten fallback honours offset",
			memcmp(out + 8, d1 + 2, 6) == 0);
	} else {
		CHECK("flatten payload check reachable", 0);
	}
	CHECK("flatten no IRAP here", is_idr == 0);
	free(out);
	return failures;
}

static int test_star6e_flatten_detects_idr(void)
{
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[16] = { 0 };
	uint8_t *out;
	size_t len = 0;
	int is_idr = 0;
	int failures = 0;

	memset(&pack, 0, sizeof(pack));
	memset(&stream, 0, sizeof(stream));
	pack.data = data; pack.length = 16; pack.packNum = 1;
	pack.packetInfo[0].offset = 0; pack.packetInfo[0].length = 16;
	stream.packet = &pack; stream.count = 1;

	/* 19 = IDR_W_RADL */
	pack.packetInfo[0].packType.h265Nalu = 19;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten idr_w_radl detected", out && is_idr == 1);
	free(out);

	/* 20 = IDR_N_LP */
	is_idr = 0;
	pack.packetInfo[0].packType.h265Nalu = 20;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten idr_n_lp detected", out && is_idr == 1);
	free(out);

	/* 1 = TRAIL_R, not an IRAP */
	is_idr = 1;
	pack.packetInfo[0].packType.h265Nalu = 1;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten trail is not an IRAP", out && is_idr == 0);
	free(out);

	/* A pack that is one NAL (packNum == 0) names its type itself. */
	pack.packNum = 0;
	pack.naluType.h265Nalu = 19;
	is_idr = 0;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten single-NAL idr_w_radl detected", out && is_idr == 1);
	free(out);

	is_idr = 0;
	pack.naluType.h265Nalu = 20;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten single-NAL idr_n_lp detected", out && is_idr == 1);
	free(out);

	is_idr = 1;
	pack.naluType.h265Nalu = 1;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten single-NAL trail is not an IRAP", out && is_idr == 0);
	free(out);

	/* An empty single-NAL pack carries nothing, whatever type it names. */
	pack.naluType.h265Nalu = 19;
	pack.offset = 16;
	is_idr = 1;
	out = star6e_output_stream_flatten(&stream, &len, &is_idr);
	CHECK("flatten empty single-NAL pack is no IRAP", !out && is_idr == 0);
	free(out);
	return failures;
}

/* The synchronous writer holds a 512 KB automatic and DROPS anything larger.
 * Sizing from the stream removes that cliff — at 19 Mbps an IRAP can exceed
 * it, and a silently dropped keyframe is the worst frame to lose. */
static int test_star6e_flatten_handles_a_frame_over_512k(void)
{
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	size_t big = 700u * 1024u;
	uint8_t *data = malloc(big);
	uint8_t *out;
	size_t len = 0;
	int failures = 0;

	CHECK("flatten big alloc", data != NULL);
	if (!data)
		return failures;
	memset(data, 0x5A, big);

	memset(&pack, 0, sizeof(pack));
	memset(&stream, 0, sizeof(stream));
	pack.data = data; pack.length = (MI_U32)big; pack.packNum = 0;
	stream.packet = &pack; stream.count = 1;

	out = star6e_output_stream_flatten(&stream, &len, NULL);
	CHECK("flatten accepts a 700 KB access unit", out != NULL);
	CHECK("flatten big length exact", len == big);
	if (out)
		CHECK("flatten big payload intact", memcmp(out, data, big) == 0);
	free(out);
	free(data);
	return failures;
}

static int test_star6e_flatten_refuses_what_the_writers_refuse(void)
{
	MI_VENC_Pack_t pack;
	MI_VENC_Stream_t stream;
	uint8_t data[16] = { 0 };
	size_t len = 99;
	int is_idr = 9;
	int failures = 0;

	memset(&pack, 0, sizeof(pack));
	memset(&stream, 0, sizeof(stream));
	CHECK("flatten NULL stream", star6e_output_stream_flatten(NULL, &len,
		&is_idr) == NULL);
	CHECK("flatten NULL clears outputs", len == 0 && is_idr == 0);

	stream.count = 1; stream.packet = &pack;
	CHECK("flatten null pack data refused",
		star6e_output_stream_flatten(&stream, &len, &is_idr) == NULL);

	/* packNum beyond the descriptor table — the incomplete-table case */
	pack.data = data; pack.length = 16;
	pack.packNum = (MI_U32)(sizeof(pack.packetInfo) /
		sizeof(pack.packetInfo[0])) + 1;
	CHECK("flatten incomplete packetInfo refused",
		star6e_output_stream_flatten(&stream, &len, &is_idr) == NULL);

	/* Valid table but every descriptor empty -> nothing to record */
	pack.packNum = 1;
	pack.packetInfo[0].offset = 0;
	pack.packetInfo[0].length = 0;
	CHECK("flatten zero-length descriptor refused",
		star6e_output_stream_flatten(&stream, &len, &is_idr) == NULL);

	/* The discriminating case: a FIRST pack that is perfectly valid and
	 * would flatten to real bytes, followed by one with an over-long
	 * packNum.  Without the whole-stream validation this returns a buffer
	 * holding pack 0 only — a silently truncated access unit that looks
	 * successful.  With it, the stream is refused outright, which is what
	 * the synchronous writers do. */
	{
		MI_VENC_Pack_t two[2];
		MI_VENC_Stream_t st2;
		uint8_t good[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

		memset(two, 0, sizeof(two));
		memset(&st2, 0, sizeof(st2));
		two[0].data = good; two[0].length = 8; two[0].packNum = 1;
		two[0].packetInfo[0].offset = 0;
		two[0].packetInfo[0].length = 8;
		two[1].data = good; two[1].length = 8;
		two[1].packNum = (MI_U32)(sizeof(two[1].packetInfo) /
			sizeof(two[1].packetInfo[0])) + 1;
		st2.packet = two; st2.count = 2;
		CHECK("flatten refuses a partly-valid stream outright",
			star6e_output_stream_flatten(&st2, &len, &is_idr) == NULL);
	}
	return failures;
}

/* An access unit larger than the writer queue's byte cap is refused here
 * rather than copied, because push() would reject it at the cap anyway.  The
 * refusal has to be counted by the caller, which is why it is safe — but an
 * absent guard is invisible without this: it just means a doomed
 * multi-megabyte malloc+memcpy per oversized frame on a 64 MB SoC. */
static int test_flatten_refuses_an_access_unit_over_the_queue_cap(void)
{
	MI_VENC_Stream_t stream;
	MI_VENC_Pack_t pack;
	size_t oversized = VENC_REC_WRITER_MAX_BYTES + 1;
	uint8_t *big = malloc(oversized);
	size_t len = 0;
	int is_idr = -1;
	int failures = 0;

	CHECK("cap test allocated its stimulus", big != NULL);
	if (!big)
		return failures;
	memset(big, 0x5A, oversized);

	memset(&pack, 0, sizeof(pack));
	memset(&stream, 0, sizeof(stream));
	pack.data = big;
	pack.length = (MI_U32)oversized;
	pack.packNum = 0;
	stream.packet = &pack;
	stream.count = 1;

	CHECK("flatten refuses an AU over the queue cap",
		star6e_output_stream_flatten(&stream, &len, &is_idr) == NULL);
	CHECK("refused AU reports no length", len == 0);

	/* Control: one byte under the cap is accepted, so the refusal is the
	 * cap and not simply "large streams fail". */
	pack.length = (MI_U32)(VENC_REC_WRITER_MAX_BYTES - 1);
	{
		uint8_t *out = star6e_output_stream_flatten(&stream, &len,
			&is_idr);

		CHECK("flatten accepts an AU just under the cap", out != NULL);
		CHECK("accepted AU reports its length",
			len == VENC_REC_WRITER_MAX_BYTES - 1);
		free(out);
	}
	free(big);
	return failures;
}

/* output_socket_configure() is shared by all three backends.  It used to fill
 * the destination AFTER opening or reusing the socket, and closed the fd when
 * that fill failed -- including on the REUSE path, where the type was
 * unchanged and the socket was working.  Since nothing resolves names, a
 * hostname URI destroyed a live output on every backend that calls this.
 *
 * These arms pin the whole contract, not just the fix: the reorder has to keep
 * fresh-open, same-type reuse and the close+reopen type change working, and it
 * has to leave the destination untouched when it refuses -- otherwise a caller
 * could be left sending to a destination it never committed to. */
static int test_output_socket_configure_is_all_or_nothing(void)
{
	int failures = 0;
	int handle = -1, connected = 0;
	struct sockaddr_storage dst, kept;
	socklen_t dst_len = 0, kept_len;
	VencOutputUriType transport = VENC_OUTPUT_URI_UDP;
	VencOutputUri first, second, unix_uri, bad;
	int first_fd;

	CHECK("cfg_parse_first",
		venc_config_parse_output_uri("udp://127.0.0.1:5600", &first) == 0);
	CHECK("cfg_parse_second",
		venc_config_parse_output_uri("udp://127.0.0.2:5700", &second) == 0);
	CHECK("cfg_parse_unix",
		venc_config_parse_output_uri("unix:///tmp/test_output_socket.sock",
			&unix_uri) == 0);
	/* Not resolvable and never will be: the fill is inet_pton only. */
	CHECK("cfg_parse_bad",
		venc_config_parse_output_uri("udp://somehost:5600", &bad) == 0);

	CHECK("cfg_fresh_udp", output_socket_configure(&handle, &dst, &dst_len,
		&transport, &first, 1, 0, &connected) == 0);
	CHECK("cfg_fresh_fd_open", handle >= 0);
	first_fd = handle;

	/* Same type: the socket must be reused, not churned. */
	CHECK("cfg_reuse_same_type", output_socket_configure(&handle, &dst,
		&dst_len, &transport, &second, 1, 0, &connected) == 0);
	CHECK("cfg_reuse_kept_fd", handle == first_fd);

	/* The regression: a bad destination must not take the socket down, and
	 * must not half-apply either. */
	kept = dst;
	kept_len = dst_len;
	CHECK("cfg_bad_uri_refused", output_socket_configure(&handle, &dst,
		&dst_len, &transport, &bad, 1, 0, &connected) == -1);
	CHECK("cfg_bad_uri_kept_handle", handle == first_fd);
	CHECK("cfg_bad_uri_fd_still_open", fcntl(handle, F_GETFD) != -1);
	CHECK("cfg_bad_uri_dst_untouched",
		dst_len == kept_len && memcmp(&kept, &dst, sizeof(kept)) == 0);

	/* Type change still closes and reopens. */
	CHECK("cfg_type_change", output_socket_configure(&handle, &dst, &dst_len,
		&transport, &unix_uri, 1, 0, &connected) == 0);
	CHECK("cfg_type_change_transport", transport == VENC_OUTPUT_URI_UNIX);
	CHECK("cfg_type_change_fd_open", handle >= 0 && fcntl(handle, F_GETFD) != -1);

	if (handle >= 0)
		close(handle);

	/* The helper answers the same question without touching anything, for
	 * callers that commit or respawn on a URI without reaching configure(). */
	CHECK("usable_good_udp", output_socket_destination_is_usable(&first) == 1);
	CHECK("usable_good_unix",
		output_socket_destination_is_usable(&unix_uri) == 1);
	CHECK("usable_rejects_bad_host",
		output_socket_destination_is_usable(&bad) == 0);
	CHECK("usable_rejects_null", output_socket_destination_is_usable(NULL) == 0);
	{
		VencOutputUri ring;

		/* Ring URIs carry no sockaddr; validity belongs to whoever creates
		 * the ring, so the helper must not claim them. */
		CHECK("cfg_parse_ring",
			venc_config_parse_output_uri("frame-shm://venc_frame", &ring) == 0);
		CHECK("usable_rejects_ring",
			output_socket_destination_is_usable(&ring) == 0);
	}

	/* A bad URI on a fresh context leaves nothing open. */
	{
		int fresh = -1, fresh_connected = 0;
		struct sockaddr_storage fresh_dst;
		socklen_t fresh_len = 0;
		VencOutputUriType fresh_transport = VENC_OUTPUT_URI_UDP;

		CHECK("cfg_bad_uri_fresh_refused",
			output_socket_configure(&fresh, &fresh_dst, &fresh_len,
				&fresh_transport, &bad, 1, 0, &fresh_connected) == -1);
		CHECK("cfg_bad_uri_fresh_no_handle", fresh == -1);
	}
	return failures;
}

/* A startup that cannot bring the destination up leaves the output inert so
 * the craft stays reachable, and the operator recovers by setting a working
 * outgoing.server live.  star6e_output_teardown() resets transport POLICY
 * along with transport state, and the live retarget reads that policy back
 * out of the output -- so an inert start that forgets it would silently apply
 * unconnected UDP, and no Unix stall allowance, to whatever the operator
 * recovers to.  The pipeline re-seeds both; this pins that it must. */
static int test_star6e_output_inert_start_keeps_policy(void)
{
	Star6eOutputSetup setup;
	Star6eOutput output;
	int failures = 0;

	/* A hostname: prepare accepts it, init cannot resolve it. */
	CHECK("inert_prepare",
		star6e_output_prepare(&setup, "udp://localhost:5600", 0) == 0);
	setup.requested_connected_udp = 1;
	setup.allow_unix_encoder_stall = 1;

	CHECK("inert_init_refuses", star6e_output_init(&output, &setup) == -1);

	/* What the pipeline does on that failure. */
	star6e_output_teardown(&output);
	CHECK("inert_teardown_clears_connected",
		output.requested_connected_udp == 0);
	CHECK("inert_teardown_clears_stall",
		output.allow_unix_encoder_stall == 0);

	output.requested_connected_udp = setup.requested_connected_udp;
	output.allow_unix_encoder_stall = setup.allow_unix_encoder_stall;
	CHECK("inert_policy_restored_connected",
		output.requested_connected_udp == 1);
	CHECK("inert_policy_restored_stall",
		output.allow_unix_encoder_stall == 1);
	CHECK("inert_socket_closed", output.socket_handle < 0);

	star6e_output_teardown(&output);
	return failures;
}

int test_star6e_output(void)
{
	int failures = 0;

	failures += test_output_socket_configure_is_all_or_nothing();
	failures += test_star6e_output_inert_start_keeps_policy();
	failures += test_star6e_output_reset_state();
	failures += test_star6e_output_udp_init();
	failures += test_star6e_output_udp_invalid_host_rejected();
	failures += test_star6e_output_udp_apply_server();
	failures += test_star6e_output_udp_send_rtp();
	failures += test_star6e_output_fec();
	failures += test_star6e_output_fec_live();
	failures += test_star6e_output_fec_parity_drops();
	failures += test_star6e_output_unix_send_rtp();
	failures += test_star6e_output_send_frame_rtp_dispatch();
	failures += test_star6e_output_empty_server_prepare();
	failures += test_star6e_audio_output_reset_state();
	failures += test_star6e_audio_output_send_rtp();
	failures += test_star6e_audio_output_shared_apply_server();
	failures += test_star6e_audio_output_shared_switch_udp_to_unix();
	failures += test_star6e_audio_output_dedicated_port();
	failures += test_star6e_audio_output_unix_dedicated_local_udp();
	failures += test_star6e_audio_output_shared_teardown_keeps_video_socket();
	failures += test_audio_target_cache_gen_tracks_transport();
	failures += test_audio_target_cache_hit_stable();
	failures += test_star6e_output_backpressure_hysteresis();
	failures += test_star6e_output_unix_backpressure();
	failures += test_star6e_output_observe_pressure_caches();
	failures += test_output_socket_dontwait_calibrates_a_blocking_socket();
	failures += test_star6e_output_unix_flush_is_bounded();
	failures += test_star6e_output_unix_stall_mode_resumes_without_drops();
	failures += test_star6e_output_unix_stall_single_send_calibrates();
	failures += test_star6e_output_always_sends_under_pressure();
	failures += test_star6e_output_frame_ring_full_drop_is_inert();
	failures += test_star6e_output_frame_ring_truncation_abort();
	failures += test_star6e_output_frame_ring_single_nal_idr();
	failures += test_star6e_output_frame_ring_gdr_resize();
	failures += test_star6e_output_packet_info_validation();
	failures += test_star6e_flatten_concatenates_nals_in_order();
	failures += test_flatten_refuses_an_access_unit_over_the_queue_cap();
	failures += test_star6e_flatten_detects_idr();
	failures += test_star6e_flatten_handles_a_frame_over_512k();
	failures += test_star6e_flatten_refuses_what_the_writers_refuse();
	return failures;
}
