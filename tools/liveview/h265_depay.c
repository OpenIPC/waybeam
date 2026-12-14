/* h265_depay.c — RTP packets in, whole H.265 frames out: see h265_depay.h. */

#include "h265_depay.h"

#include <stdlib.h>
#include <string.h>

#define NAL_VPS 32
#define NAL_AP  48
#define NAL_FU  49

void h265_depay_init(H265Depay *d, uint8_t payload_type, size_t max_frame)
{
	memset(d, 0, sizeof(*d));
	d->payload_type = payload_type;
	d->max_frame = max_frame;
	d->need_key = 1;
}

void h265_depay_free(H265Depay *d)
{
	free(d->buf);
	d->buf = NULL;
	d->cap = 0;
}

static void depay_begin(H265Depay *d, uint32_t ts)
{
	d->len = 0;
	d->ts = ts;
	d->in_frame = 1;
	d->broken = 0;
	d->fu_open = 0;
	d->key = 0;
	d->sets_seen = 0;
}

void h265_depay_reset(H265Depay *d)
{
	d->in_frame = 0;
	d->have_seq = 0;
	d->need_key = 1;
}

static void depay_append(H265Depay *d, const uint8_t *a, size_t a_len,
	const uint8_t *b, size_t b_len)
{
	size_t need = d->len + a_len + b_len;

	if (d->broken)
		return;
	if (need > d->max_frame) {
		d->broken = 1;
		return;
	}
	if (need > d->cap) {
		size_t cap = d->cap ? d->cap : 64 * 1024;
		uint8_t *buf;

		while (cap < need)
			cap *= 2;
		buf = realloc(d->buf, cap);
		if (!buf) {
			d->broken = 1;
			return;
		}
		d->buf = buf;
		d->cap = cap;
	}
	memcpy(d->buf + d->len, a, a_len);
	if (b_len)
		memcpy(d->buf + d->len + a_len, b, b_len);
	d->len = need;
}

/* A NAL begins: its two header bytes, then what of its body is at hand
 * (all of it unless `whole` is 0: the first piece of a fragmented NAL). */
static void depay_nal(H265Depay *d, const uint8_t hdr[2], const uint8_t *body,
	size_t body_len, int whole)
{
	static const uint8_t start[4] = { 0, 0, 0, 1 };
	unsigned type = (hdr[0] >> 1) & 0x3f;

	if (type >= 16 && type <= 21)
		d->key = 1;
	if (type >= NAL_VPS && type <= NAL_VPS + 2) {
		unsigned i = type - NAL_VPS;

		d->sets_seen |= 1u << i;
		/* Kept for a keyframe that comes without them; one that is
		 * cut in pieces or too long is not kept (nor an older one). */
		if (whole && 2 + body_len <= H265_DEPAY_SET_MAX) {
			memcpy(d->sets[i], hdr, 2);
			memcpy(d->sets[i] + 2, body, body_len);
			d->sets_len[i] = 2 + body_len;
		} else {
			d->sets_len[i] = 0;
		}
	}
	depay_append(d, start, 4, hdr, 2);
	depay_append(d, body, body_len, NULL, 0);
}

static void depay_end(H265Depay *d, H265DepayFrameFn fn, void *ctx)
{
	static const uint8_t start[4] = { 0, 0, 0, 1 };
	size_t extra = 0, off = 0;
	uint8_t *au;

	if (!d->in_frame)
		return;
	d->in_frame = 0;
	if (d->broken || d->fu_open || d->len == 0) {
		d->spoiled++;
		d->need_key = 1;
		return;
	}
	if (d->need_key && !d->key)
		return;
	if (d->key && d->sets_seen != 7u) {
		if (!d->sets_len[0] || !d->sets_len[1] || !d->sets_len[2]) {
			d->need_key = 1;   /* nothing to start a decoder with */
			return;
		}
		extra = 12 + d->sets_len[0] + d->sets_len[1] + d->sets_len[2];
		if (d->len + extra > d->max_frame) {
			d->spoiled++;
			d->need_key = 1;
			return;
		}
	}
	au = malloc(d->len + extra);
	if (!au) {
		d->need_key = 1;
		return;
	}
	if (extra) {
		for (unsigned i = 0; i < 3; i++) {
			memcpy(au + off, start, 4);
			memcpy(au + off + 4, d->sets[i], d->sets_len[i]);
			off += 4 + d->sets_len[i];
		}
	}
	memcpy(au + off, d->buf, d->len);
	d->need_key = 0;
	d->frames++;
	fn(ctx, au, d->len + extra, d->key, d->ts);
}

static void depay_payload(H265Depay *d, const uint8_t *p, size_t len)
{
	unsigned type;

	if (len < 2) {
		d->broken = 1;
		return;
	}
	type = (p[0] >> 1) & 0x3f;
	if (type == NAL_FU) {
		uint8_t hdr[2];

		if (len < 3) {
			d->broken = 1;
			return;
		}
		if (p[2] & 0x80) {          /* first piece */
			if (d->fu_open)
				d->broken = 1;  /* the one before never ended */
			hdr[0] = (uint8_t)((p[0] & 0x81) | ((p[2] & 0x3f) << 1));
			hdr[1] = p[1];
			depay_nal(d, hdr, p + 3, len - 3, 0);
			d->fu_open = 1;
		} else if (!d->fu_open) {
			d->broken = 1;          /* its first piece was lost */
		} else {
			depay_append(d, p + 3, len - 3, NULL, 0);
		}
		if (p[2] & 0x40)            /* last piece */
			d->fu_open = 0;
		return;
	}
	if (d->fu_open) {
		d->broken = 1;                  /* a NAL was left unfinished */
		d->fu_open = 0;
	}
	if (type == NAL_AP) {
		size_t i = 2;

		while (i + 2 <= len) {
			size_t n = ((size_t)p[i] << 8) | p[i + 1];

			i += 2;
			if (n < 2 || i + n > len) {
				d->broken = 1;
				return;
			}
			depay_nal(d, p + i, p + i + 2, n - 2, 1);
			i += n;
		}
		if (i != len)
			d->broken = 1;          /* a length cut short */
		return;
	}
	depay_nal(d, p, p + 2, len - 2, 1);
}

void h265_depay_push(H265Depay *d, const uint8_t *pkt, size_t len,
	H265DepayFrameFn fn, void *ctx)
{
	size_t head;
	uint32_t ts, ssrc;
	uint16_t seq;
	int marker, gapped = 0;

	if (len < 12 || (pkt[0] >> 6) != 2)
		return;
	if ((pkt[1] & 0x7f) != d->payload_type) {
		d->other++;
		return;
	}
	marker = pkt[1] >> 7;
	seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
	ts = ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16) |
		((uint32_t)pkt[6] << 8) | pkt[7];
	ssrc = ((uint32_t)pkt[8] << 24) | ((uint32_t)pkt[9] << 16) |
		((uint32_t)pkt[10] << 8) | pkt[11];

	head = 12 + 4u * (pkt[0] & 0x0f);
	if (pkt[0] & 0x10) {                /* header extension */
		if (len < head + 4)
			return;
		head += 4 + 4u * (((size_t)pkt[head + 2] << 8) | pkt[head + 3]);
	}
	if (pkt[0] & 0x20) {                /* padding */
		if (len <= head || pkt[len - 1] == 0 ||
		    pkt[len - 1] > len - head)
			return;
		len -= pkt[len - 1];
	}
	if (len <= head)
		return;
	d->packets++;

	/* Another stream's sets are not this one's: also after a reset,
	 * when nobody watched while venc restarted. */
	if (ssrc != d->ssrc)
		memset(d->sets_len, 0, sizeof(d->sets_len));
	if (d->have_seq) {
		uint16_t gap = (uint16_t)(seq - d->seq - 1);
		uint16_t back = (uint16_t)(d->seq - seq);

		if (ssrc != d->ssrc || (gap >= 0x8000 ?
		    back > H265_DEPAY_RESTART_GAP : gap > H265_DEPAY_RESTART_GAP)) {
			h265_depay_reset(d);        /* a new stream */
			memset(d->sets_len, 0, sizeof(d->sets_len));
			d->restarts++;
			gap = 0;
		} else if (gap >= 0x8000) {
			return;                     /* late or twice: not used */
		}
		if (gap) {
			d->lost += gap;
			d->broken = 1;              /* the frame that is open */
			gapped = 1;
		}
	}
	d->seq = seq;
	d->ssrc = ssrc;
	d->have_seq = 1;

	/* A new timestamp ends the frame whose marker never came. */
	if (d->in_frame && ts != d->ts)
		depay_end(d, fn, ctx);
	if (!d->in_frame)
		depay_begin(d, ts);
	/* What was lost may have been this frame's beginning. */
	if (gapped)
		d->broken = 1;
	depay_payload(d, pkt + head, len - head);
	if (marker)
		depay_end(d, fn, ctx);
}
