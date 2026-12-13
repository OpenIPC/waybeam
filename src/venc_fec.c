#include "venc_fec.h"

#include "rs_fec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RTP_HEADER_BYTES 12
#define PAR_ROW (VENC_FEC_HDR + VENC_FEC_SYM_MAX) /* one parity datagram */
#define ARENA_SRC_BYTES ((size_t)VENC_FEC_MAX_SRC * VENC_FEC_SYM_MAX)

static uint16_t read_be16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] << 8 | (uint16_t)p[1]);
}

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void write_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xff);
}

int venc_fec_set(VencFec *fec, int on)
{
	if (on && !fec->arena) {
		/* The frame's sources, then one block's parity rows (r <= k). */
		fec->arena = malloc(ARENA_SRC_BYTES +
			(size_t)VENC_FEC_BLOCK_MAX * PAR_ROW);
		if (!fec->arena)
			return -1;
		fec->rtp.payload_type = VENC_FEC_PT;
	}
	if (on && !__atomic_load_n(&fec->percent, __ATOMIC_RELAXED))
		venc_fec_set_percent(fec, VENC_FEC_PERCENT_DEFAULT);
	/* An earlier session's measurement is no guide to this one (the
	 * producer restarts its own at the first frame with FEC on). */
	if (on && !__atomic_load_n(&fec->on, __ATOMIC_RELAXED))
		__atomic_store_n(&fec->measured, 0, __ATOMIC_RELAXED);
	/* Release: the producer acquires this at begin_frame before it
	 * touches the arena set up above. */
	__atomic_store_n(&fec->on, on ? 1 : 0, __ATOMIC_RELEASE);
	return 0;
}

void venc_fec_set_percent(VencFec *fec, unsigned percent)
{
	if (percent < VENC_FEC_PERCENT_MIN)
		percent = VENC_FEC_PERCENT_MIN;
	if (percent > VENC_FEC_PERCENT_MAX)
		percent = VENC_FEC_PERCENT_MAX;
	__atomic_store_n(&fec->percent, percent, __ATOMIC_RELAXED);
}

/* Packets of a typical frame before the stream has shown one: the slices,
 * each cut into as many packets as the payload size the frame will use. */
static uint32_t prior_packets(const VencConfig *cfg)
{
	const uint32_t fps = cfg->video0.fps ? cfg->video0.fps : 30;
	const uint32_t slices = cfg->video0.slice_count ?
		cfg->video0.slice_count : 1;
	const uint32_t slice = (uint32_t)((uint64_t)cfg->video0.bitrate * 125 /
		fps / slices);
	const uint16_t ceiling = cfg->outgoing.max_payload_size <
		VENC_FEC_MAX_PAYLOAD_BYTES ? cfg->outgoing.max_payload_size :
		VENC_FEC_MAX_PAYLOAD_BYTES;
	const uint32_t payload = venc_fec_payload_size(ceiling, slice);

	return slices * (slice > payload ? (slice + payload - 1) / payload : 1);
}

uint32_t venc_fec_split_pm(const VencFec *fec, unsigned percent,
	const VencConfig *cfg)
{
	const uint32_t m = fec ?
		__atomic_load_n(&fec->measured, __ATOMIC_RELAXED) : 0;
	uint32_t pm = percent * 10, floor_pm = 0;

	/* A measurement taken at this percent or below: the floor's cost does
	 * not depend on the percent, so it bounds the split from below.  One
	 * taken at a higher percent may be mostly that percent: not used. */
	if (m && m >> 16 <= percent)
		floor_pm = m & 0xFFFF;
	/* One parity per frame: its symbol is the longest packet, about 1.3x
	 * the mean with the payload at 3/2 of the mean slice.  Taken for the
	 * stream cfg sets now, it bounds a measurement made before a bitrate,
	 * payload or fps change: fewer packets a frame cost more. */
	if (cfg && 1300 / prior_packets(cfg) > floor_pm)
		floor_pm = 1300 / prior_packets(cfg);
	if (floor_pm > pm)
		pm = floor_pm;
	return pm > VENC_FEC_PERCENT_MAX * 10 ? VENC_FEC_PERCENT_MAX * 10 : pm;
}

uint32_t venc_fec_live_split_pm(const VencFec *fec, const VencConfig *cfg)
{
	if (!fec || !__atomic_load_n(&fec->on, __ATOMIC_RELAXED))
		return 0;
	return venc_fec_split_pm(fec,
		__atomic_load_n(&fec->percent, __ATOMIC_RELAXED), cfg);
}

int venc_fec_apply(VencFec *fec, int on, unsigned percent,
	const VencConfig *cfg, int (*program)(void *ctx, uint32_t split_pm),
	int (*set_on)(void *ctx, int on), void *ctx)
{
	const int was_on = __atomic_load_n(&fec->on, __ATOMIC_RELAXED);
	const unsigned old_pct = __atomic_load_n(&fec->percent, __ATOMIC_RELAXED);
	uint32_t split;

	on = on ? 1 : 0;
	if (was_on == on && (!on || old_pct == percent))
		return 0;
	if (!on) {
		if (set_on(ctx, 0) != 0)
			return -1;
		if (program(ctx, 0) != 0) {
			(void)set_on(ctx, 1);
			return -1;
		}
		fprintf(stderr, "> outgoing.fec off (live)\n");
		return 0;
	}
	/* Off before: its measurement is from an earlier session. */
	split = venc_fec_split_pm(was_on ? fec : NULL, percent, cfg);
	if (percent < old_pct)  /* parity shrinks before the video grows */
		venc_fec_set_percent(fec, percent);
	if (program(ctx, split) != 0) {
		venc_fec_set_percent(fec, old_pct);
		return -1;
	}
	venc_fec_set_percent(fec, percent);
	if (!was_on && set_on(ctx, 1) != 0) {
		venc_fec_set_percent(fec, old_pct);
		(void)program(ctx, 0);
		return -1;
	}
	fprintf(stderr, "> outgoing.fec on, %u %% (live)\n", percent);
	return 0;
}

void venc_fec_begin_frame(VencFec *fec)
{
	const int was = fec->frame;
	unsigned percent;

	fec->count = 0;
	/* Latched per frame so a live change never splits one. */
	fec->frame = __atomic_load_n(&fec->on, __ATOMIC_ACQUIRE);
	percent = __atomic_load_n(&fec->percent, __ATOMIC_RELAXED);
	/* A new percent, or FEC back on: measure afresh, not a blend. */
	if (fec->frame && (!was || percent != fec->frame_percent)) {
		fec->frames = 0;
		fec->parity_ew = 0;
		fec->video_ew = 0;
	}
	fec->frame_percent = percent;
}

/* Keep a packet's payload as a source symbol: 2 B length, then the payload
 * (emit pads it to the block's longest).  The first packet that cannot be
 * kept ends capture for the frame (frame = 2): later ones would break the
 * base + i pairing, and no block may then claim to end the frame. */
void venc_fec_capture(VencFec *fec, const uint8_t *header,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len)
{
	const size_t len = payload1_len + payload2_len;
	uint8_t *sym;

	if (fec->frame != 1 || fec->count >= VENC_FEC_MAX_SRC ||
	    len > VENC_FEC_MAX_PAYLOAD_BYTES) {
		fec->frame = 2;
		__atomic_fetch_add(&fec->unprotected, 1, __ATOMIC_RELAXED);
		return;
	}
	if (fec->count == 0) {
		fec->base_seq = read_be16(header + 2);
		fec->rtp.timestamp = read_be32(header + 4);
		fec->rtp.ssrc = read_be32(header + 8) ^ VENC_FEC_SSRC_XOR;
	}
	sym = fec->arena + (size_t)fec->count * VENC_FEC_SYM_MAX;
	write_be16(sym, (uint16_t)len);
	memcpy(sym + 2, payload1, payload1_len);
	if (payload2_len)
		memcpy(sym + 2 + payload1_len, payload2, payload2_len);
	fec->count++;
}

/* Blocks of at most VENC_FEC_BLOCK_MAX sources; r per block from a byte
 * credit worth frame_percent of the source datagrams, carried between
 * frames.  Every block gets at least one parity datagram: one the credit
 * cannot pay for is borrowed, up to VENC_FEC_DEBT_ROWS, and later blocks
 * repay it, so the average stays at frame_percent.  Past that debt (frames
 * of a few packets, whose single parity costs more than the percent) the
 * floor still holds while parity stays within VENC_FEC_PERCENT_MAX of the
 * video.  The cap's own balance is never forgiven, so a floor taken on
 * the percent's debt counts against it too: a run of blocks that shrink
 * and grow cannot borrow past 60 %.  The encoder split follows the cost
 * (venc_fec_split_pm), so
 * video0.bitrate stays the wire total.  Every block's r first, so the
 * frame's last parity datagram can carry L (0x10 in byte 13): no more
 * parity for this frame, and a receiver gives up the frame's gaps at it
 * instead of at the next frame. */
#define VENC_FEC_DEBT_ROWS 4

/* EWMA of 1/16, about a quarter second at 60 fps. */
static uint32_t ewma(uint32_t avg, uint32_t sample)
{
	return avg ? (uint32_t)(((uint64_t)avg * 15 + sample) / 16) : sample;
}

/* Parity datagrams for one block of k sources (src_bytes with headers),
 * each plen long, from the carried credit. */
static unsigned block_rows(VencFec *fec, unsigned pct, unsigned k,
	size_t src_bytes, size_t plen)
{
	const int64_t cost = (int64_t)plen * 100;
	const int64_t debt = VENC_FEC_DEBT_ROWS * cost;
	unsigned r;

	fec->credit += (int64_t)src_bytes * pct;
	fec->cap_credit += (int64_t)src_bytes * VENC_FEC_PERCENT_MAX;
	r = fec->credit > 0 ? (unsigned)(fec->credit / cost) : 0;
	if (r > k) /* more is near-copies; also keeps k + idx <= 255 */
		r = k;
	if (!r && (fec->cap_credit >= cost ||
	    (fec->credit - cost >= -debt && fec->cap_credit - cost >= -debt)))
		r = 1; /* the floor */
	fec->credit -= (int64_t)r * cost;
	fec->cap_credit -= (int64_t)r * cost;
	if (fec->credit < -debt)
		fec->credit = -debt;
	if (fec->cap_credit > debt)
		fec->cap_credit = debt;
	return r;
}

void venc_fec_emit(VencFec *fec, RtpPacketizerWriteFn write, void *opaque)
{
	enum { NB_MAX = (VENC_FEC_MAX_SRC + VENC_FEC_BLOCK_MAX - 1) /
		VENC_FEC_BLOCK_MAX };
	const unsigned total = fec->count;
	const unsigned nb = (total + VENC_FEC_BLOCK_MAX - 1) / VENC_FEC_BLOCK_MAX;
	const unsigned pct = fec->frame_percent;
	uint8_t *const par = fec->arena + ARENA_SRC_BYTES;
	unsigned k[NB_MAX], r[NB_MAX], b, i, first = 0, last = nb;
	size_t maxlen[NB_MAX];
	uint64_t parity_bytes = 0, video_bytes = 0;

	for (b = 0; b < nb; first += k[b], b++) {
		const uint8_t *src = fec->arena +
			(size_t)first * VENC_FEC_SYM_MAX;
		size_t src_bytes = 0, plen;

		k[b] = total / nb + (b < total % nb);
		maxlen[b] = 0;
		for (i = 0; i < k[b]; i++) {
			const size_t len = read_be16(src +
				(size_t)i * VENC_FEC_SYM_MAX);

			if (len > maxlen[b])
				maxlen[b] = len;
			src_bytes += RTP_HEADER_BYTES + len;
		}
		plen = RTP_HEADER_BYTES + VENC_FEC_HDR + 2 + maxlen[b];
		r[b] = block_rows(fec, pct, k[b], src_bytes, plen);
		parity_bytes += (uint64_t)r[b] * plen;
		video_bytes += src_bytes;
		if (!r[b])
			__atomic_fetch_add(&fec->unprotected, k[b],
				__ATOMIC_RELAXED);
		else
			last = b;
	}
	/* What parity really costs, for the next encoder split. */
	fec->parity_ew = ewma(fec->parity_ew, (uint32_t)parity_bytes);
	fec->video_ew = ewma(fec->video_ew, (uint32_t)video_bytes);
	if (++fec->frames >= 16 && fec->video_ew) {
		const uint64_t pm = (uint64_t)fec->parity_ew * 1000 / fec->video_ew;

		__atomic_store_n(&fec->measured, fec->frame_percent << 16 |
			(uint32_t)(pm < 0xFFFF ? pm : 0xFFFF), __ATOMIC_RELAXED);
	}
	for (b = 0, first = 0; b < nb; first += k[b], b++) {
		const uint8_t *src = fec->arena +
			(size_t)first * VENC_FEC_SYM_MAX;

		if (!r[b])
			continue;
		/* Zero-pad to this block's longest only, not the 3780 cap. */
		for (i = 0; i < k[b]; i++) {
			uint8_t *s = fec->arena +
				(size_t)(first + i) * VENC_FEC_SYM_MAX;
			const size_t len = read_be16(s);

			memset(s + 2 + len, 0, maxlen[b] - len);
		}
		rs_fec_encode(k[b], r[b], src, VENC_FEC_SYM_MAX, 2 + maxlen[b],
			par + VENC_FEC_HDR, PAR_ROW);
		for (i = 0; i < r[b]; i++) {
			uint8_t *row = par + (size_t)i * PAR_ROW;

			row[0] = 0x7E; /* H.265 NAL type 63: decoders ignore it */
			row[1] = (uint8_t)((b == nb - 1 && fec->frame == 1 ?
				0x20 : 0) | (b == last && i == r[b] - 1 ? 0x10 : 0) |
				0x01);
			row[2] = (uint8_t)k[b];
			row[3] = (uint8_t)i;
			write_be16(row + 4, (uint16_t)(fec->base_seq + first));
			(void)rtp_packetizer_send_packet(&fec->rtp, write,
				opaque, row, VENC_FEC_HDR + 2 + maxlen[b],
				NULL, 0, 0);
		}
	}
}

/* Keeps `percent`; the budget and the measurement start over. */
void venc_fec_free(VencFec *fec)
{
	fec->on = 0;
	fec->frame = 0;
	free(fec->arena);
	fec->arena = NULL;
	fec->credit = 0;
	fec->cap_credit = 0;
	fec->parity_ew = 0;
	fec->video_ew = 0;
	fec->frames = 0;
	__atomic_store_n(&fec->measured, 0, __ATOMIC_RELAXED);
}
