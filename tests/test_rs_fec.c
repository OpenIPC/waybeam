/* Normative vectors from protocols/venc-fec-vectors.txt (coordination repo),
 * generated with waybeam-link's own rlc_encode_repair.  Source payload byte j
 * of source i = (i*37 + j*11 + 5) & 0xFF; parity N is the full symbol. */
#include "rs_fec.h"
#include "test_helpers.h"
#include "venc_fec.h"

#include <stdio.h>
#include <string.h>

static const unsigned len0[] = { 7 };
static const uint8_t par0_0[] = { 0x00, 0x07, 0x05, 0x10, 0x1b, 0x26, 0x31, 0x3c, 0x47 };
static const uint8_t *const par0[] = { par0_0 };

static const unsigned len1[] = { 20, 25, 30, 35, 23, 28, 33, 21, 26, 31, 36, 24 };
static const uint8_t par1_0[] = { 0x00, 0x62, 0x2b, 0x8b, 0x05, 0x3e, 0xf7, 0xe5, 0x45, 0x03, 0x1c, 0x2d, 0xc9, 0xfe, 0x3f, 0x53, 0xb7, 0x25, 0x3d, 0x95, 0x16, 0x06, 0x43, 0x79, 0xdf, 0x8f, 0x36, 0xd5, 0x5a, 0x95, 0xd4, 0xc2, 0x15, 0x97, 0xce, 0x09, 0xd3, 0xdf };
static const uint8_t par1_1[] = { 0x00, 0xc2, 0x82, 0xa3, 0xa7, 0x7a, 0xfe, 0xa3, 0x01, 0xc0, 0x67, 0xa0, 0xad, 0x3e, 0x52, 0x59, 0x88, 0x15, 0x1e, 0x47, 0x82, 0x0e, 0xea, 0x70, 0x69, 0x7a, 0x45, 0x3d, 0x82, 0x36, 0xb9, 0x2a, 0x89, 0x4e, 0x43, 0xd3, 0x89, 0xf6 };
static const uint8_t par1_2[] = { 0x00, 0xfd, 0x67, 0x39, 0x66, 0x74, 0xd5, 0x2d, 0xc0, 0xe4, 0x83, 0xe8, 0xa5, 0xb6, 0x10, 0x1c, 0xf5, 0x79, 0x0e, 0xf0, 0xbc, 0x31, 0xb0, 0x1f, 0xd4, 0x3d, 0x4d, 0x98, 0xba, 0x50, 0xa7, 0x38, 0xc9, 0xc5, 0x9c, 0xee, 0x8a, 0x3e };
static const uint8_t *const par1[] = { par1_0, par1_1, par1_2 };

static const unsigned len2[] = { 1, 14, 27, 40, 13, 26, 39, 12, 25, 38, 11, 24, 37, 10, 23, 36, 9, 22, 35, 8, 21, 34, 7, 20, 33, 6 };
static const uint8_t par2_0[] = { 0x00, 0x11, 0xc8, 0x75, 0x79, 0xa1, 0x7c, 0xd5, 0x6e, 0xcd, 0x0a, 0x1f, 0xcd, 0x82, 0xa5, 0x53, 0x6e, 0x69, 0xdf, 0x6d, 0xe5, 0x91, 0xbb, 0x1e, 0xea, 0x3a, 0x14, 0x5f, 0xf0, 0x83, 0xba, 0x90, 0x61, 0x23, 0x4a, 0x8e, 0x05, 0x0f, 0x6f, 0x04, 0x5b, 0x1c };
static const uint8_t par2_1[] = { 0x00, 0x53, 0xc5, 0xb7, 0xd5, 0x83, 0x1e, 0x74, 0xb3, 0x63, 0x89, 0x37, 0x36, 0xbb, 0xbf, 0xaa, 0xbe, 0x3a, 0x06, 0xa8, 0x40, 0x8e, 0x97, 0xac, 0xbb, 0x77, 0xa6, 0xc7, 0x2c, 0x48, 0x85, 0xc6, 0xd0, 0x5f, 0x70, 0x3f, 0x0f, 0x19, 0xd2, 0x69, 0x89, 0x67 };
static const uint8_t par2_2[] = { 0x00, 0xe6, 0x4d, 0x7b, 0x18, 0x27, 0x48, 0x47, 0x40, 0x8a, 0x8d, 0x1a, 0x85, 0x18, 0xa3, 0xab, 0x40, 0x53, 0x59, 0x50, 0x78, 0xf0, 0xf8, 0xc6, 0xa4, 0x4a, 0x4c, 0xa7, 0x09, 0x9e, 0xe5, 0x2e, 0xa0, 0xdc, 0x07, 0xd2, 0xd9, 0x1c, 0x44, 0xa9, 0xaf, 0x03 };
static const uint8_t par2_3[] = { 0x00, 0x10, 0xe1, 0xdb, 0x68, 0x9e, 0x02, 0xca, 0xa6, 0x91, 0xb5, 0x21, 0x73, 0xd2, 0x79, 0x03, 0x67, 0x2d, 0xdb, 0xe3, 0x27, 0xc2, 0x85, 0xb2, 0xa3, 0x0e, 0x0d, 0x00, 0xb1, 0x85, 0x0b, 0x99, 0xb6, 0x2c, 0xb5, 0xb5, 0xb7, 0xba, 0x2c, 0x6d, 0xca, 0xde };
static const uint8_t par2_4[] = { 0x00, 0x21, 0xbb, 0x48, 0xca, 0x0d, 0x68, 0x97, 0x83, 0xba, 0x05, 0x51, 0x73, 0x9e, 0x14, 0x49, 0x4b, 0x39, 0xfb, 0x47, 0x4d, 0xdf, 0xb3, 0xd5, 0xcd, 0xab, 0xf5, 0xe0, 0x05, 0x9d, 0xd6, 0xad, 0xfe, 0xa1, 0x9a, 0x2c, 0x26, 0xa9, 0x61, 0x34, 0xe4, 0x2e };
static const uint8_t par2_5[] = { 0x00, 0x5c, 0xdb, 0xcf, 0x32, 0xa7, 0x54, 0xac, 0x50, 0x91, 0x69, 0xfb, 0x72, 0x3f, 0x2d, 0x13, 0xde, 0x60, 0xc3, 0x4f, 0x52, 0xbf, 0xcc, 0xc2, 0xa5, 0xd7, 0x8b, 0x7a, 0xc4, 0xce, 0xb0, 0xa6, 0xbe, 0x8c, 0x64, 0xbc, 0xc4, 0x67, 0xe1, 0xf1, 0x9b, 0x19 };
static const uint8_t par2_6[] = { 0x00, 0x3e, 0xe2, 0xad, 0x8a, 0x2f, 0x1e, 0x2a, 0xa1, 0xe6, 0x45, 0x5e, 0x86, 0xd2, 0xb0, 0x94, 0xba, 0x0c, 0x0f, 0x37, 0x15, 0xa8, 0xcf, 0x2a, 0xf3, 0x9c, 0x60, 0xc5, 0x30, 0x63, 0x5f, 0x4a, 0xd1, 0x03, 0x1d, 0x92, 0x51, 0x0c, 0xae, 0xfb, 0x9d, 0xa3 };
static const uint8_t *const par2[] = { par2_0, par2_1, par2_2, par2_3, par2_4, par2_5, par2_6 };

static const struct { unsigned k, r; const unsigned *len; const uint8_t *const *par; } g_cases[] = {
	{ 1, 1, len0, par0 },
	{ 12, 3, len1, par1 },
	{ 26, 7, len2, par2 },
};

/* Bytewise GF(256) reference, independent of rs_fec.c's tables and NEON
 * path: for symbols past one 1 KB tile, which the vectors above are not. */
static uint8_t ref_mul(uint8_t a, uint8_t b)
{
	uint8_t p = 0;

	while (b) {
		if (b & 1)
			p ^= a;
		a = (uint8_t)((a << 1) ^ (a & 0x80 ? 0x1D : 0));
		b >>= 1;
	}
	return p;
}

static uint8_t ref_inv(uint8_t a)
{
	for (unsigned b = 1; b < 256; b++)
		if (ref_mul(a, (uint8_t)b) == 1)
			return (uint8_t)b;
	return 0;
}

static int test_rs_fec_long_symbols(void)
{
	enum { K = 40, R = 10, LEN = 3782 }; /* 3 full tiles + a 710 B tail */
	static uint8_t src[K][LEN], out[R][LEN], want[LEN];
	int failures = 0;

	for (unsigned i = 0; i < K; i++)
		for (unsigned j = 0; j < LEN; j++)
			src[i][j] = (uint8_t)((i * 131 + j * 7 + (j >> 9)) & 0xFF);
	rs_fec_encode(K, R, src[0], LEN, LEN, out[0], LEN);
	for (unsigned r = 0; r < R; r++) {
		memset(want, 0, sizeof(want));
		for (unsigned i = 0; i < K; i++) {
			const uint8_t c = ref_inv((uint8_t)((K + r) ^ i));

			for (unsigned j = 0; j < LEN; j++)
				want[j] ^= ref_mul(c, src[i][j]);
		}
		CHECK("rs_fec long symbols match the bytewise reference",
			memcmp(out[r], want, LEN) == 0);
	}
	return failures;
}

/* L (protocols/venc-fec.md byte 13, 0x10): exactly one per frame with
 * parity, on the last parity datagram sent; E on the last block's parity. */
typedef struct {
	uint8_t flags[512]; /* r <= k and k <= 256 sources a frame */
	unsigned n;
} FlagLog;

static int keep_flags(const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len, void *opaque)
{
	(void)header; (void)header_len; (void)payload1_len;
	(void)payload2; (void)payload2_len;
	FlagLog *fl = opaque;
	if (fl->n < sizeof(fl->flags))
		fl->flags[fl->n++] = payload1[1];
	return 0;
}

/* One frame through capture and emit on `fec` (its credit carries over):
 * `sources` packets of `len` bytes, packet `big` (if < sources) oversize,
 * which ends capture for the frame (frame = 2). */
static unsigned emit_frame(VencFec *fec, FlagLog *fl, unsigned sources, size_t len, unsigned big)
{
	static uint8_t payload[VENC_FEC_MAX_PAYLOAD_BYTES + 1];
	uint8_t hdr[12] = { 0x80, 96 };
	unsigned i;

	memset(payload, 0x5A, sizeof(payload));
	fl->n = 0;
	venc_fec_begin_frame(fec);
	for (i = 0; i < sources; i++) {
		hdr[2] = (uint8_t)(i >> 8);
		hdr[3] = (uint8_t)i;
		venc_fec_capture(fec, hdr, payload,
			i == big ? sizeof(payload) : len, NULL, 0);
	}
	venc_fec_emit(fec, keep_flags, fl);
	return fl->n;
}

/* The floor stays within VENC_FEC_PERCENT_MAX of the video over a long
 * run, also when the block size keeps changing: a 1400-byte and a
 * 400-byte one-packet frame in turn, at the lowest percent, where every
 * parity datagram is a floor one. */
static int test_venc_fec_cap_alternating(void)
{
	VencFec fec;
	FlagLog fl;
	uint64_t parity = 0, video = 0;
	unsigned f;
	int failures = 0;

	memset(&fec, 0, sizeof(fec));
	if (venc_fec_set(&fec, 1) != 0)
		return 1;
	venc_fec_set_percent(&fec, VENC_FEC_PERCENT_MIN);
	for (f = 0; f < 2000; f++) {
		const size_t len = f & 1 ? 400 : 1400;

		parity += (uint64_t)emit_frame(&fec, &fl, 1, len, 1) *
			(12 + VENC_FEC_HDR + 2 + len);
		video += 12 + len;
	}
	CHECK("fec cap: alternating sizes stay within 60 %",
		parity * 100 <= video * VENC_FEC_PERCENT_MAX + 4 * 1500 * 100);
	venc_fec_free(&fec);
	return failures;
}

static int test_venc_fec_last_parity(void)
{
	VencFec fec;
	FlagLog fl;
	uint32_t x = 12345;
	unsigned f, bad_l = 0, bad_bits = 0, with = 0, multi = 0;
	int failures = 0;

	memset(&fec, 0, sizeof(fec));
	if (venc_fec_set(&fec, 1) != 0)
		return 1;
	/* Varied frames, credit carried: small ones without parity, multi-block
	 * ones, over 256 sources, a last block at r = 0, capture ended early. */
	for (f = 0; f < 2000; f++) {
		unsigned n, i, l = 0, sources;
		size_t len;

		x = x * 1103515245u + 12345u;
		sources = 1 + (x >> 8) % 300;
		len = 1 + (x >> 4) % 1400;
		n = emit_frame(&fec, &fl, sources, len, (x & 7) == 0 ? (x >> 16) % sources : sources);
		for (i = 0; i < n; i++) {
			l += (fl.flags[i] & 0x10) != 0;
			bad_bits += (fl.flags[i] & 0xC7) != 0x01;
		}
		bad_l += n ? !(l == 1 && (fl.flags[n - 1] & 0x10)) : l != 0;
		with += n > 0;
		multi += sources > VENC_FEC_BLOCK_MAX && n > 0;
	}
	venc_fec_free(&fec);
	CHECK("venc_fec: L on exactly the last parity datagram of each frame", bad_l == 0);
	CHECK("venc_fec: detection bits kept with L", bad_bits == 0);
	CHECK("venc_fec: the run covered frames with and without parity", with > 100 && with < 2000);
	CHECK("venc_fec: the run covered multi-block frames", multi > 100);
	return failures;
}

/* The encoder split: fecPercent, or the one-parity floor's cost when that
 * is more (estimated from the config until the stream has been measured),
 * at most 60 %. */
/* venc_fec_apply's callbacks: log each call with the percent in force. */
typedef struct {
	VencFec *fec;
	char log[64];
	int fail_program;
} ApplyLog;

static int apply_program(void *ctx, uint32_t split_pm)
{
	ApplyLog *a = ctx;
	char *e = a->log + strlen(a->log);

	snprintf(e, sizeof(a->log) - (size_t)(e - a->log), "p%u@%u ",
		(unsigned)split_pm, a->fec->percent);
	return a->fail_program ? -1 : 0;
}

static int apply_set_on(void *ctx, int on)
{
	ApplyLog *a = ctx;
	char *e = a->log + strlen(a->log);

	snprintf(e, sizeof(a->log) - (size_t)(e - a->log), "s%d ", on);
	return venc_fec_set(a->fec, on);
}

static int test_venc_fec_apply(void)
{
	VencConfig cfg;
	VencFec fec;
	ApplyLog a;
	int failures = 0;

	venc_config_defaults(&cfg);
	cfg.video0.bitrate = 8000;
	cfg.outgoing.max_payload_size = 1400;
	cfg.video0.fps = 60;
	cfg.video0.slice_count = 6;   /* estimate below every percent here */
	memset(&fec, 0, sizeof(fec));
	memset(&a, 0, sizeof(a));
	a.fec = &fec;
	CHECK("fec apply: enable programs, then turns on",
		venc_fec_apply(&fec, 1, 25, &cfg, apply_program, apply_set_on,
		&a) == 0 && !strcmp(a.log, "p250@0 s1 ") && fec.on &&
		fec.percent == 25);
	a.log[0] = '\0';
	CHECK("fec apply: same state is a no-op",
		venc_fec_apply(&fec, 1, 25, &cfg, apply_program, apply_set_on,
		&a) == 0 && !a.log[0]);
	CHECK("fec apply: growing programs the video down first",
		venc_fec_apply(&fec, 1, 40, &cfg, apply_program, apply_set_on,
		&a) == 0 && !strcmp(a.log, "p400@25 ") && fec.percent == 40);
	a.log[0] = '\0';
	CHECK("fec apply: shrinking lowers the parity first",
		venc_fec_apply(&fec, 1, 20, &cfg, apply_program, apply_set_on,
		&a) == 0 && !strcmp(a.log, "p200@20 ") && fec.percent == 20);
	a.log[0] = '\0';
	a.fail_program = 1;
	CHECK("fec apply: a failed program rolls the percent back",
		venc_fec_apply(&fec, 1, 50, &cfg, apply_program, apply_set_on,
		&a) == -1 && fec.percent == 20);
	a.log[0] = '\0';
	CHECK("fec apply: a failed disable program turns fec back on",
		venc_fec_apply(&fec, 0, 20, &cfg, apply_program, apply_set_on,
		&a) == -1 && !strcmp(a.log, "s0 p0@20 s1 ") && fec.on);
	a.fail_program = 0;
	a.log[0] = '\0';
	CHECK("fec apply: disable turns off, then programs the total",
		venc_fec_apply(&fec, 0, 20, &cfg, apply_program, apply_set_on,
		&a) == 0 && !strcmp(a.log, "s0 p0@20 ") && !fec.on);
	fec.measured = 20u << 16 | 550;
	a.log[0] = '\0';
	CHECK("fec apply: re-enable ignores the last session's cost",
		venc_fec_apply(&fec, 1, 20, &cfg, apply_program, apply_set_on,
		&a) == 0 && !strcmp(a.log, "p200@20 s1 ") && !fec.measured);
	venc_fec_free(&fec);
	return failures;
}

/* The producer measures afresh after a percent change or a re-enable. */
static int test_venc_fec_measure_restart(void)
{
	VencFec fec;
	int failures = 0;

	memset(&fec, 0, sizeof(fec));
	fec.on = 1;
	fec.percent = 25;
	venc_fec_begin_frame(&fec);
	fec.frames = 20;
	fec.parity_ew = 500;
	fec.video_ew = 2000;
	venc_fec_begin_frame(&fec);
	CHECK("fec measure: same percent keeps measuring",
		fec.frames == 20 && fec.parity_ew == 500);
	fec.percent = 40;
	venc_fec_begin_frame(&fec);
	CHECK("fec measure: a new percent restarts",
		fec.frames == 0 && !fec.parity_ew && !fec.video_ew);
	fec.frames = 20;
	fec.parity_ew = 500;
	fec.on = 0;
	venc_fec_begin_frame(&fec);
	fec.on = 1;
	venc_fec_begin_frame(&fec);
	CHECK("fec measure: back on restarts",
		fec.frames == 0 && !fec.parity_ew);
	return failures;
}

static int test_venc_fec_split(void)
{
	VencConfig cfg;
	VencFec fec;
	int failures = 0;

	venc_config_defaults(&cfg);
	cfg.video0.bitrate = 8000;
	cfg.outgoing.max_payload_size = 3780;
	cfg.video0.fps = 60;
	cfg.video0.slice_count = 6;   /* 6 packets: floor 1300/6 = 216 */
	CHECK("fec split: percent above the floor",
		venc_fec_split_pm(NULL, 25, &cfg) == 250);
	CHECK("fec split: floor above the percent",
		venc_fec_split_pm(NULL, 10, &cfg) == 216);
	cfg.video0.fps = 120;
	cfg.video0.slice_count = 1;   /* one 8333 B slice in 3 packets */
	CHECK("fec split: one slice, 3 packets -> 433",
		venc_fec_split_pm(NULL, 25, &cfg) == 433);
	cfg.video0.bitrate = 2000;    /* one 2083 B packet: floor 130 % */
	CHECK("fec split: capped at 60 %",
		venc_fec_split_pm(NULL, 25, &cfg) == 600);
	cfg.video0.bitrate = 8000;    /* back to 3 packets: estimate 433 */
	memset(&fec, 0, sizeof(fec));
	fec.percent = 25;
	fec.measured = 25u << 16 | 503;
	CHECK("fec split: a measured cost above the estimate wins",
		venc_fec_split_pm(&fec, 25, &cfg) == 503);
	fec.measured = 25u << 16 | 300;
	CHECK("fec split: a measured cost below the estimate does not lower it",
		venc_fec_split_pm(&fec, 25, &cfg) == 433);
	CHECK("fec split: a higher percent keeps the floor as a bound",
		venc_fec_split_pm(&fec, 50, &cfg) == 500 &&
		venc_fec_split_pm(&fec, 28, &cfg) == 433);
	CHECK("fec split: a lower percent uses the estimate, not the old cost",
		venc_fec_split_pm(&fec, 10, &cfg) == 433);
	fec.measured = 30u << 16 | 503;   /* a floor stream measured at 30 % */
	CHECK("fec split: growing to 40 % keeps the floor's 503, not 400",
		venc_fec_split_pm(&fec, 40, &cfg) == 503);
	fec.measured = 60u << 16 | 600;
	CHECK("fec split: shrinking 60 -> 10 % ignores the 60 % cost",
		venc_fec_split_pm(&fec, 10, &cfg) == 433);
	/* Measured on 12-packet frames, then a bitrate drop to one packet a
	 * frame: the old cost would leave the wire 28 % over the total. */
	fec.measured = 25u << 16 | 260;
	cfg.video0.bitrate = 2000;
	CHECK("fec split: a bitrate drop is not held to the old measured cost",
		venc_fec_split_pm(&fec, 25, &cfg) == 600);
	cfg.video0.bitrate = 8000;
	cfg.video0.fps = 60;
	cfg.video0.slice_count = 6;   /* estimate 216 again */
	fec.measured = 25u << 16 | 100;
	CHECK("fec split: never below the percent",
		venc_fec_split_pm(&fec, 25, &cfg) == 250);
	fec.on = 1;
	CHECK("fec split: live split follows on and percent",
		venc_fec_live_split_pm(&fec, &cfg) == 250 &&
		venc_fec_live_split_pm(NULL, &cfg) == 0);
	fec.on = 0;
	CHECK("fec split: live split is 0 with fec off",
		venc_fec_live_split_pm(&fec, &cfg) == 0);
	CHECK("fec split: the encoder gets 1000/(1000+split)",
		venc_fec_video_kbps(250, 8000) == 6400 &&
		venc_fec_video_kbps(0, 8000) == 8000);
	return failures;
}

int test_rs_fec(void)
{
	static uint8_t sym[26][2 + 40];
	static uint8_t out[26][2 + 40];
	int failures = 0;
	size_t c;

	for (c = 0; c < sizeof(g_cases) / sizeof(g_cases[0]); c++) {
		unsigned i, j, maxlen = 0;

		for (i = 0; i < g_cases[c].k; i++)
			if (g_cases[c].len[i] > maxlen)
				maxlen = g_cases[c].len[i];
		memset(sym, 0, sizeof(sym));
		for (i = 0; i < g_cases[c].k; i++) {
			sym[i][0] = (uint8_t)(g_cases[c].len[i] >> 8);
			sym[i][1] = (uint8_t)g_cases[c].len[i];
			for (j = 0; j < g_cases[c].len[i]; j++)
				sym[i][2 + j] = (uint8_t)((i * 37 + j * 11 + 5) & 0xFF);
		}
		rs_fec_encode(g_cases[c].k, g_cases[c].r, sym[0], sizeof(sym[0]),
			2 + maxlen, out[0], sizeof(out[0]));
		for (j = 0; j < g_cases[c].r; j++)
			CHECK("rs_fec matches the waybeam-link vector",
				memcmp(out[j], g_cases[c].par[j], 2 + maxlen) == 0);
	}
	failures += test_rs_fec_long_symbols();
	failures += test_venc_fec_last_parity();
	failures += test_venc_fec_cap_alternating();
	failures += test_venc_fec_split();
	failures += test_venc_fec_apply();
	failures += test_venc_fec_measure_restart();
	return failures;
}
