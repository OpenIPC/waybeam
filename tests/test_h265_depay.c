/* test_h265_depay.c — unit tests for tools/liveview/h265_depay.c
 *
 * RTP packets as venc sends them (single NAL, Aggregation Packet,
 * Fragmentation Unit) go in; whole frames must come out, and nothing after
 * a lost packet until the next keyframe.
 */

#include "test_helpers.h"
#include "h265_depay.h"

#include <stdlib.h>
#include <string.h>

#define PT 97

static struct {
	int frames, keys;
	uint8_t last[512];
	size_t last_len;
	int last_key;
	uint32_t last_ts;
} got;

static void on_frame(void *ctx, uint8_t *au, size_t len, int key, uint32_t ts)
{
	(void)ctx;
	got.frames++;
	got.keys += key;
	got.last_len = len < sizeof(got.last) ? len : sizeof(got.last);
	memcpy(got.last, au, got.last_len);
	got.last_key = key;
	got.last_ts = ts;
	free(au);
}

static uint8_t ssrc_low = 4;   /* the SSRC's last byte */

/* One RTP packet: 12-byte header, then the payload. */
static void rtp(H265Depay *d, uint8_t pt, uint16_t seq, uint32_t ts, int marker,
	const uint8_t *payload, size_t len)
{
	uint8_t pkt[256] = { 0x80, (uint8_t)(pt | (marker ? 0x80 : 0)),
		(uint8_t)(seq >> 8), (uint8_t)seq,
		(uint8_t)(ts >> 24), (uint8_t)(ts >> 16), (uint8_t)(ts >> 8),
		(uint8_t)ts, 1, 2, 3, ssrc_low };

	memcpy(pkt + 12, payload, len);
	h265_depay_push(d, pkt, 12 + len, on_frame, NULL);
}

/* NAL headers: type << 1, then layer/temporal id. */
static const uint8_t vps[] = { 0x40, 0x01, 0xA0 };
static const uint8_t sps[] = { 0x42, 0x01, 0xA1 };
static const uint8_t pps[] = { 0x44, 0x01, 0xA2 };
static const uint8_t idr[] = { 0x26, 0x01, 0xB0, 0xB1 };
static const uint8_t p_slice[] = { 0x02, 0x01, 0xC0, 0xC1, 0xC2 };

/* A keyframe as Star6E sends it: each NAL in a packet of its own. */
static uint16_t send_key(H265Depay *d, uint16_t seq, uint32_t ts)
{
	rtp(d, PT, seq++, ts, 0, vps, sizeof(vps));
	rtp(d, PT, seq++, ts, 0, sps, sizeof(sps));
	rtp(d, PT, seq++, ts, 0, pps, sizeof(pps));
	rtp(d, PT, seq++, ts, 1, idr, sizeof(idr));
	return seq;
}

int test_h265_depay(void)
{
	static const uint8_t key_au[] = {
		0, 0, 0, 1, 0x40, 0x01, 0xA0, 0, 0, 0, 1, 0x42, 0x01, 0xA1,
		0, 0, 0, 1, 0x44, 0x01, 0xA2, 0, 0, 0, 1, 0x26, 0x01, 0xB0, 0xB1 };
	static const uint8_t p_au[] = { 0, 0, 0, 1, 0x02, 0x01, 0xC0, 0xC1, 0xC2 };
	H265Depay d;
	int failures = 0;
	uint16_t seq = 65530;   /* wraps on the way */

	memset(&got, 0, sizeof(got));
	h265_depay_init(&d, PT, 1024 * 1024);

	/* ── nothing before a keyframe ── */
	rtp(&d, PT, seq++, 1000, 1, p_slice, sizeof(p_slice));
	CHECK("a P frame before any keyframe is not given", got.frames == 0);
	CHECK("and a keyframe is needed", d.need_key);

	/* ── single NAL packets ── */
	seq = send_key(&d, seq, 4000);
	CHECK("keyframe of four packets is one frame", got.frames == 1 && got.keys == 1);
	CHECK("with start codes, in order", got.last_len == sizeof(key_au) &&
		memcmp(got.last, key_au, sizeof(key_au)) == 0);
	CHECK("timestamp passed on", got.last_ts == 4000);
	CHECK("no keyframe needed any more", !d.need_key);
	rtp(&d, PT, seq++, 7000, 1, p_slice, sizeof(p_slice));
	CHECK("P frame follows", got.frames == 2 && !got.last_key &&
		got.last_len == sizeof(p_au) && memcmp(got.last, p_au, sizeof(p_au)) == 0);

	/* ── other payload types have their own sequence numbers ── */
	rtp(&d, 100, 5, 7000, 0, p_slice, sizeof(p_slice));   /* RS parity */
	rtp(&d, 98, 9, 123, 1, p_slice, sizeof(p_slice));     /* audio */
	rtp(&d, PT, seq++, 10000, 1, p_slice, sizeof(p_slice));
	CHECK("parity and audio are skipped without harm",
		got.frames == 3 && d.other == 2 && d.lost == 0);

	/* ── Fragmentation Units ── */
	{
		/* p_slice in three pieces: header 49, then S/E + type 1. */
		const uint8_t f1[] = { 0x62, 0x01, 0x81, 0xC0 };
		const uint8_t f2[] = { 0x62, 0x01, 0x01, 0xC1 };
		const uint8_t f3[] = { 0x62, 0x01, 0x41, 0xC2 };

		rtp(&d, PT, seq++, 13000, 0, f1, sizeof(f1));
		rtp(&d, PT, seq++, 13000, 0, f2, sizeof(f2));
		CHECK("no frame before the last piece", got.frames == 3);
		rtp(&d, PT, seq++, 13000, 1, f3, sizeof(f3));
		CHECK("three pieces make the NAL again", got.frames == 4 &&
			got.last_len == sizeof(p_au) &&
			memcmp(got.last, p_au, sizeof(p_au)) == 0);

		/* The middle piece is lost. */
		rtp(&d, PT, seq++, 16000, 0, f1, sizeof(f1));
		seq++;
		rtp(&d, PT, seq++, 16000, 1, f3, sizeof(f3));
		CHECK("a frame with a lost piece is not given", got.frames == 4);
		CHECK("the loss is counted", d.lost == 1 && d.spoiled == 1);
		CHECK("and a keyframe is needed again", d.need_key);
		rtp(&d, PT, seq++, 19000, 1, p_slice, sizeof(p_slice));
		CHECK("whole P frames after it are not given either", got.frames == 4);
	}

	/* ── Aggregation Packet (CV610): VPS, SPS and PPS in one ── */
	{
		const uint8_t ap[] = { 0x60, 0x01,
			0, 3, 0x40, 0x01, 0xA0, 0, 3, 0x42, 0x01, 0xA1,
			0, 3, 0x44, 0x01, 0xA2 };

		rtp(&d, PT, seq++, 22000, 0, ap, sizeof(ap));
		rtp(&d, PT, seq++, 22000, 1, idr, sizeof(idr));
		CHECK("aggregated sets and the slice are one keyframe",
			got.frames == 5 && got.last_key &&
			got.last_len == sizeof(key_au) &&
			memcmp(got.last, key_au, sizeof(key_au)) == 0);
	}

	/* ── a keyframe without its sets gets the last ones seen ── */
	rtp(&d, PT, seq++, 25000, 1, idr, sizeof(idr));
	CHECK("bare keyframe is given with VPS, SPS and PPS in front",
		got.frames == 6 && got.last_key && got.last_len == sizeof(key_au) &&
		memcmp(got.last, key_au, sizeof(key_au)) == 0);

	/* ── the marker is lost with the frame's last packet ── */
	rtp(&d, PT, seq++, 28000, 0, p_slice, sizeof(p_slice));
	seq++;                                  /* its second slice, marked */
	rtp(&d, PT, seq++, 31000, 1, p_slice, sizeof(p_slice));
	CHECK("neither that frame nor the next is given", got.frames == 6 &&
		d.need_key);
	seq = send_key(&d, seq, 34000);
	CHECK("the next keyframe starts it again", got.frames == 7 && !d.need_key);

	/* ── a frame ends at a new timestamp when no marker came ── */
	rtp(&d, PT, seq++, 37000, 0, p_slice, sizeof(p_slice));
	CHECK("no marker, no frame yet", got.frames == 7);
	rtp(&d, PT, seq++, 40000, 1, p_slice, sizeof(p_slice));
	CHECK("the new timestamp ended it", got.frames == 9);

	/* ── a packet twice, or late, is not used ── */
	rtp(&d, PT, (uint16_t)(seq - 1), 40000, 1, p_slice, sizeof(p_slice));
	CHECK("a repeated packet makes no frame and no loss",
		got.frames == 9 && d.lost == 2);

	/* ── header extension and padding ── */
	{
		uint8_t pkt[64] = { 0xB0, 0x80 | PT, (uint8_t)(seq >> 8), (uint8_t)seq,
			0, 0, 0xA7, 0xF8, 1, 2, 3, 4,
			0xBE, 0xDE, 0, 1, 9, 9, 9, 9 };   /* one extension word */

		memcpy(pkt + 20, p_slice, sizeof(p_slice));
		pkt[20 + sizeof(p_slice) + 2] = 3;        /* three bytes of padding */
		h265_depay_push(&d, pkt, 20 + sizeof(p_slice) + 3, on_frame, NULL);
		seq++;
		CHECK("extension and padding are stepped over", got.frames == 10 &&
			got.last_len == sizeof(p_au) &&
			memcmp(got.last, p_au, sizeof(p_au)) == 0);
	}

	/* ── bad input ── */
	{
		const uint8_t junk[] = { 0x00, 0x61, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2 };
		const uint8_t bad_ap[] = { 0x60, 0x01, 0, 200, 0x02, 0x01 };

		h265_depay_push(&d, junk, sizeof(junk), on_frame, NULL);
		h265_depay_push(&d, junk, 5, on_frame, NULL);
		CHECK("not RTP: ignored", got.frames == 10);
		rtp(&d, PT, seq++, 46000, 1, bad_ap, sizeof(bad_ap));
		CHECK("an aggregation packet that overruns spoils the frame",
			got.frames == 10 && d.need_key);
	}

	/* ── a frame larger than allowed ── */
	h265_depay_free(&d);
	h265_depay_init(&d, PT, 16);
	seq = send_key(&d, 100, 1000);
	CHECK("too large a frame is not given", got.frames == 10 && d.need_key);

	/* ── reset: a new viewer starts at a keyframe ── */
	h265_depay_free(&d);
	h265_depay_init(&d, PT, 1024 * 1024);
	seq = send_key(&d, 200, 1000);
	rtp(&d, PT, seq++, 4000, 1, p_slice, sizeof(p_slice));
	CHECK("running again", got.frames == 12);
	h265_depay_reset(&d);
	rtp(&d, PT, (uint16_t)(seq + 500), 90000, 1, p_slice, sizeof(p_slice));
	CHECK("after a reset a P frame is not given", got.frames == 12);
	CHECK("and the jump in sequence numbers is no loss", d.lost == 0);
	seq = send_key(&d, (uint16_t)(seq + 501), 93000);
	CHECK("the keyframe is", got.frames == 13 && got.last_key);

	/* ── venc restarts under a viewer: a new random sequence number ── */
	seq = send_key(&d, (uint16_t)(seq - 5000), 200000);   /* behind */
	CHECK("a restart behind the old sequence is taken up at its keyframe",
		got.frames == 14 && got.last_key && d.restarts == 1);
	rtp(&d, PT, seq++, 203000, 1, p_slice, sizeof(p_slice));
	CHECK("and runs on", got.frames == 15 && d.lost == 0);
	rtp(&d, PT, (uint16_t)(seq + 20000), 206000, 1, p_slice, sizeof(p_slice));
	CHECK("a restart ahead is no loss, and waits for a keyframe",
		got.frames == 15 && d.lost == 0 && d.restarts == 2 && d.need_key);
	seq = send_key(&d, (uint16_t)(seq + 20001), 209000);
	CHECK("its keyframe is given", got.frames == 16 && got.last_key);
	ssrc_low = 5;
	seq = send_key(&d, (uint16_t)(seq + 3), 212000);
	CHECK("a new SSRC is a new stream", got.frames == 17 &&
		d.restarts == 3 && d.lost == 0);
	rtp(&d, PT, (uint16_t)(seq - 2), 212000, 0, p_slice, sizeof(p_slice));
	CHECK("a late packet is still dropped", got.frames == 17 &&
		d.restarts == 3);

	/* Nobody watched while venc restarted: a reset, then another SSRC.
	 * Its bare keyframe must not get the old stream's sets. */
	h265_depay_reset(&d);
	ssrc_low = 6;
	rtp(&d, PT, 9000, 300000, 1, idr, sizeof(idr));
	CHECK("after a reset, another stream's sets are not used",
		got.frames == 17 && d.need_key);
	seq = send_key(&d, 9001, 303000);
	CHECK("its own keyframe starts it", got.frames == 18 && got.last_key);

	{
		/* Padding bit with a count of 0: malformed, not counted. */
		uint8_t pkt[32] = { 0xA0, PT | 0x80, (uint8_t)(seq >> 8),
			(uint8_t)seq, 0, 4, 0x9d, 0x08, 1, 2, 3, 6 };
		unsigned long before = d.packets;

		memcpy(pkt + 12, p_slice, sizeof(p_slice));
		pkt[12 + sizeof(p_slice)] = 0;
		h265_depay_push(&d, pkt, 13 + sizeof(p_slice), on_frame, NULL);
		CHECK("a padding count of 0 is refused", d.packets == before &&
			got.frames == 18);
	}
	{
		/* An aggregation packet with one byte left over. */
		static const uint8_t ap[] = { 0x60, 0x01, 0x00, 0x05,
			0x02, 0x01, 0xC0, 0xC1, 0xC2, 0x00 };
		unsigned long spoiled = d.spoiled;

		rtp(&d, PT, seq++, 306000, 1, ap, sizeof(ap));
		CHECK("a length cut short spoils the frame",
			got.frames == 18 && d.spoiled == spoiled + 1);
	}
	seq = send_key(&d, seq, 309000);
	{
		/* An SPS in two pieces is used in its frame, not kept. */
		static const uint8_t fu1[] = { 0x62, 0x01, 0x80 | 33, 0xA1 };
		static const uint8_t fu2[] = { 0x62, 0x01, 0x40 | 33, 0xA9 };

		rtp(&d, PT, seq++, 312000, 0, vps, sizeof(vps));
		rtp(&d, PT, seq++, 312000, 0, fu1, sizeof(fu1));
		rtp(&d, PT, seq++, 312000, 0, fu2, sizeof(fu2));
		rtp(&d, PT, seq++, 312000, 0, pps, sizeof(pps));
		rtp(&d, PT, seq++, 312000, 1, idr, sizeof(idr));
		CHECK("a set in pieces is used in its own keyframe",
			got.frames == 20 && got.last_key);
		CHECK("but not kept for a later one", d.sets_len[1] == 0);
	}
	{
		/* A second first piece while one NAL is still open. */
		static const uint8_t fs[] = { 0x62, 0x01, 0x80 | 1, 0xD0 };
		static const uint8_t fe[] = { 0x62, 0x01, 0x40 | 1, 0xD1 };
		unsigned long spoiled = d.spoiled;

		rtp(&d, PT, seq++, 315000, 0, fs, sizeof(fs));
		rtp(&d, PT, seq++, 315000, 0, fs, sizeof(fs));
		rtp(&d, PT, seq++, 315000, 1, fe, sizeof(fe));
		CHECK("a piece that starts again inside an open NAL spoils the frame",
			got.frames == 20 && d.spoiled == spoiled + 1);
	}
	h265_depay_free(&d);

	{
		/* Kept sets in front must not take a frame over the limit. */
		H265Depay e;
		unsigned long spoiled;

		h265_depay_init(&e, PT, 20);
		ssrc_low = 7;
		(void)send_key(&e, 100, 1000);   /* too large, sets kept */
		spoiled = e.spoiled;
		rtp(&e, PT, 104, 4000, 1, idr, sizeof(idr));
		CHECK("a bare keyframe that the sets take over the limit is not given",
			e.spoiled == spoiled + 1 && e.need_key);
		h265_depay_free(&e);
	}
	return failures;
}
