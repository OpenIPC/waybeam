/* RS parity encoder benchmark: the shipped rs_fec_encode() against
 * candidate variants.  Every variant must be byte-identical to the shipped
 * encoder on every config, or the run prints MISMATCH and exits 1; then
 * each is timed (median and min of N runs, in microseconds).
 *
 * Build: ./build.sh (see plan.md).  Run on the camera:
 *   /tmp/rs_bench_star6e [runs per config, default 200]
 */
#define _GNU_SOURCE
#include "rs_fec.h"

void rs_fec_encode_o2(unsigned k, unsigned r, const uint8_t *src,
	size_t stride, size_t len, uint8_t *out, size_t out_stride);

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

static uint8_t g_log[256], g_exp[512];
static uint8_t g_lo[256][16], g_hi[256][16];

static uint8_t gmul(uint8_t a, uint8_t b)
{
	return (a && b) ? g_exp[g_log[a] + g_log[b]] : 0;
}

static void init(void)
{
	unsigned x = 1;

	for (int i = 0; i < 255; i++) {
		g_exp[i] = (uint8_t)x;
		g_log[x] = (uint8_t)i;
		x <<= 1;
		if (x & 0x100)
			x ^= 0x11D;
	}
	for (int i = 255; i < 512; i++)
		g_exp[i] = g_exp[i - 255];
	for (int c = 0; c < 256; c++)
		for (int n = 0; n < 16; n++) {
			g_lo[c][n] = gmul((uint8_t)c, (uint8_t)n);
			g_hi[c][n] = gmul((uint8_t)c, (uint8_t)(n << 4));
		}
}

static uint8_t coef(unsigned k, unsigned j, unsigned i)
{
	return g_exp[255 - g_log[(uint8_t)((k + j) ^ i)]];
}

/* ── Variant kernels ────────────────────────────────────────────────── */

/* out (=|^=) sum over g of c[g] * in[g], G sources, `store` = first group
 * (write without reading out: no memset needed). */
#if defined(__ARM_NEON)
#define MULQ(lo, hi, v, m) vcombine_u8( \
	veor_u8(vtbl2_u8(lo, vand_u8(vget_low_u8(v), m)), \
		vtbl2_u8(hi, vshr_n_u8(vget_low_u8(v), 4))), \
	veor_u8(vtbl2_u8(lo, vand_u8(vget_high_u8(v), m)), \
		vtbl2_u8(hi, vshr_n_u8(vget_high_u8(v), 4))))

static inline uint8x8x2_t tbl(const uint8_t *t)
{
	const uint8x8x2_t r = { { vld1_u8(t), vld1_u8(t + 8) } };
	return r;
}
#endif

static void scalar_tail(const uint8_t *c, const uint8_t *const *in,
	unsigned g, uint8_t *out, size_t i, size_t len, int store)
{
	for (; i < len; i++) {
		uint8_t acc = store ? 0 : out[i];

		for (unsigned q = 0; q < g; q++)
			if (in[q][i])
				acc ^= g_exp[g_log[c[q]] + g_log[in[q][i]]];
		out[i] = acc;
	}
}

static void kern1(const uint8_t *c, const uint8_t *const *in, uint8_t *out,
	size_t len, int store)
{
	size_t i = 0;
#if defined(__ARM_NEON)
	const uint8x8x2_t l0 = tbl(g_lo[c[0]]), h0 = tbl(g_hi[c[0]]);
	const uint8x8_t m = vdup_n_u8(0x0f);

	for (; i + 16 <= len; i += 16) {
		uint8x16_t a = MULQ(l0, h0, vld1q_u8(in[0] + i), m);

		if (!store)
			a = veorq_u8(a, vld1q_u8(out + i));
		vst1q_u8(out + i, a);
	}
#endif
	scalar_tail(c, in, 1, out, i, len, store);
}

static void kern1u(const uint8_t *c, const uint8_t *const *in, uint8_t *out,
	size_t len, int store)
{
	size_t i = 0;
#if defined(__ARM_NEON)
	const uint8x8x2_t l0 = tbl(g_lo[c[0]]), h0 = tbl(g_hi[c[0]]);
	const uint8x8_t m = vdup_n_u8(0x0f);

	for (; i + 32 <= len; i += 32) {
		uint8x16_t a = MULQ(l0, h0, vld1q_u8(in[0] + i), m);
		uint8x16_t b = MULQ(l0, h0, vld1q_u8(in[0] + i + 16), m);

		if (!store) {
			a = veorq_u8(a, vld1q_u8(out + i));
			b = veorq_u8(b, vld1q_u8(out + i + 16));
		}
		vst1q_u8(out + i, a);
		vst1q_u8(out + i + 16, b);
	}
	for (; i + 16 <= len; i += 16) {
		uint8x16_t a = MULQ(l0, h0, vld1q_u8(in[0] + i), m);

		if (!store)
			a = veorq_u8(a, vld1q_u8(out + i));
		vst1q_u8(out + i, a);
	}
#endif
	scalar_tail(c, in, 1, out, i, len, store);
}

static void kern2(const uint8_t *c, const uint8_t *const *in, uint8_t *out,
	size_t len, int store)
{
	size_t i = 0;
#if defined(__ARM_NEON)
	const uint8x8x2_t l0 = tbl(g_lo[c[0]]), h0 = tbl(g_hi[c[0]]);
	const uint8x8x2_t l1 = tbl(g_lo[c[1]]), h1 = tbl(g_hi[c[1]]);
	const uint8x8_t m = vdup_n_u8(0x0f);

	for (; i + 16 <= len; i += 16) {
		uint8x16_t a = veorq_u8(MULQ(l0, h0, vld1q_u8(in[0] + i), m),
			MULQ(l1, h1, vld1q_u8(in[1] + i), m));

		if (!store)
			a = veorq_u8(a, vld1q_u8(out + i));
		vst1q_u8(out + i, a);
	}
#endif
	scalar_tail(c, in, 2, out, i, len, store);
}

static void kern4(const uint8_t *c, const uint8_t *const *in, uint8_t *out,
	size_t len, int store)
{
	size_t i = 0;
#if defined(__ARM_NEON)
	const uint8x8x2_t l0 = tbl(g_lo[c[0]]), h0 = tbl(g_hi[c[0]]);
	const uint8x8x2_t l1 = tbl(g_lo[c[1]]), h1 = tbl(g_hi[c[1]]);
	const uint8x8x2_t l2 = tbl(g_lo[c[2]]), h2 = tbl(g_hi[c[2]]);
	const uint8x8x2_t l3 = tbl(g_lo[c[3]]), h3 = tbl(g_hi[c[3]]);
	const uint8x8_t m = vdup_n_u8(0x0f);

	for (; i + 16 <= len; i += 16) {
		uint8x16_t a = veorq_u8(
			veorq_u8(MULQ(l0, h0, vld1q_u8(in[0] + i), m),
				MULQ(l1, h1, vld1q_u8(in[1] + i), m)),
			veorq_u8(MULQ(l2, h2, vld1q_u8(in[2] + i), m),
				MULQ(l3, h3, vld1q_u8(in[3] + i), m)));

		if (!store)
			a = veorq_u8(a, vld1q_u8(out + i));
		vst1q_u8(out + i, a);
	}
#endif
	scalar_tail(c, in, 4, out, i, len, store);
}

/* Generic tiled encoder: tile bytes per pass, G sources per kernel call
 * (falls back to smaller groups for the remainder of k). */
static void enc_var(unsigned k, unsigned r, const uint8_t *src, size_t stride,
	size_t len, uint8_t *out, size_t ostride, size_t tile_fixed, unsigned G)
{
	size_t tile = tile_fixed;

	if (!tile) { /* adaptive: (k + r) tiles within ~16 KB, 256..1024 */
		tile = (16384 / (k + r)) & ~(size_t)15;
		if (tile < 256)
			tile = 256;
		if (tile > 1024)
			tile = 1024;
	}
	for (size_t t = 0; t < len; t += tile) {
		const size_t n = len - t < tile ? len - t : tile;

		for (unsigned i = 0; i < k;) {
			const unsigned g = G == 5 ? 1 : (k - i >= G) ? G :
				(k - i >= 2 && G >= 2) ? 2 : 1;
			const uint8_t *in[4];

			for (unsigned q = 0; q < g; q++)
				in[q] = src + (i + q) * stride + t;
			for (unsigned j = 0; j < r; j++) {
				uint8_t c[4];

				for (unsigned q = 0; q < g; q++)
					c[q] = coef(k, j, i + q);
				if (g == 4)
					kern4(c, in, out + j * ostride + t, n, i == 0);
				else if (g == 2)
					kern2(c, in, out + j * ostride + t, n, i == 0);
				else if (G == 5)
					kern1u(c, in, out + j * ostride + t, n, i == 0);
				else
					kern1(c, in, out + j * ostride + t, n, i == 0);
			}
			i += g;
		}
	}
}

/* ── Harness ────────────────────────────────────────────────────────── */

typedef struct {
	const char *name;
	size_t tile;  /* 0 = adaptive */
	unsigned G;
} Variant;

static const Variant g_var[] = {
	{ "shipped (1KB, 1 src, memset)", 0, 0 },
	{ "1KB  1src  no-memset", 1024, 1 },
	{ "512  1src  no-memset", 512, 1 },
	{ "1KB  2src", 1024, 2 },
	{ "1KB  4src", 1024, 4 },
	{ "512  4src", 512, 4 },
	{ "adapt 2src", 0, 2 },
	{ "adapt 4src", 0, 4 },
	{ "1KB  1src  x2 unroll no-memset", 1024, 5 },
	{ "shipped code built -O2 -funroll", 0, 9 },
};
#define NVAR (sizeof(g_var) / sizeof(g_var[0]))

static double now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int cmp_d(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
	static const struct { unsigned k, r; size_t len; } cfg[] = {
		{ 6, 1, 1402 }, { 6, 2, 3002 }, { 12, 2, 1402 }, { 12, 3, 3782 },
		{ 20, 5, 3782 }, { 40, 10, 1402 }, { 40, 10, 3782 },
		{ 40, 40, 3782 },
	};
	const int reps = argc > 1 ? atoi(argv[1]) : 200;
	const size_t stride = 3782, ostride = 3788;
	uint8_t *src, *ref, *out;
	double *t;
	int bad = 0;

	if (reps < 1 || reps > 1000000) {
		fprintf(stderr, "usage: rs_bench [repeats, 1..1000000]\n");
		return 2;
	}
	src = malloc(256 * stride);
	ref = malloc(40 * ostride);
	out = malloc(40 * ostride);
	t = malloc(sizeof(double) * (size_t)reps);
	if (!src || !ref || !out || !t)
		return 1;

	init();
	srand(1);
	for (size_t i = 0; i < 256 * stride; i++)
		src[i] = (uint8_t)rand();
	printf("%-30s", "k+r len");
	for (size_t v = 0; v < NVAR; v++)
		printf(" | v%zu", v);
	printf("   (median us; min in [])\n");
	for (size_t v = 0; v < NVAR; v++)
		printf("  v%zu = %s\n", v, g_var[v].name);
	for (size_t c = 0; c < sizeof(cfg) / sizeof(cfg[0]); c++) {
		const unsigned k = cfg[c].k, r = cfg[c].r;
		const size_t len = cfg[c].len;

		rs_fec_encode(k, r, src, stride, len, ref, ostride);
		printf("%2u+%-2u %4zu B %20s", k, r, len, "");
		for (size_t v = 0; v < NVAR; v++) {
			/* No bytes left from the variant before: a row this one
			 * skips must fail the compare. */
			memset(out, 0xA5, 40 * ostride);
			for (int n = 0; n < reps; n++) {
				const double t0 = now_us();

				if (g_var[v].G == 9)
					rs_fec_encode_o2(k, r, src, stride, len, out,
						ostride);
				else if (g_var[v].G == 0)
					rs_fec_encode(k, r, src, stride, len, out,
						ostride);
				else
					enc_var(k, r, src, stride, len, out, ostride,
						g_var[v].tile, g_var[v].G);
				t[n] = now_us() - t0;
			}
			for (unsigned j = 0; j < r; j++)
				if (memcmp(out + j * ostride, ref + j * ostride, len)) {
					printf("\nMISMATCH v%zu k%u r%u len%zu row%u\n",
						v, k, r, len, j);
					bad = 1;
					break;
				}
			qsort(t, (size_t)reps, sizeof(double), cmp_d);
			printf(" | %6.0f [%6.0f]", t[reps / 2], t[0]);
		}
		printf("\n");
	}
	printf(bad ? "RESULT: MISMATCH\n" : "RESULT: all variants byte-identical\n");
	return bad;
}
