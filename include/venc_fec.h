#ifndef VENC_FEC_H
#define VENC_FEC_H

#include "rtp_packetizer.h"
#include "venc_config.h"

#include <stddef.h>
#include <stdint.h>

/* RS parity after each frame, protocols/venc-fec.md.  Shared by every
 * backend: each one captures the video packets it sends and emits the
 * parity through its own socket path. */
#define VENC_FEC_PT 100
#define VENC_FEC_SSRC_XOR 0x52534643u
#define VENC_FEC_MAX_SRC 256    /* source packets protected per frame */
#define VENC_FEC_BLOCK_MAX 40   /* sources per block (encode-time cap) */
#define VENC_FEC_SYM_MAX (2 + VENC_FEC_MAX_PAYLOAD_BYTES) /* length + payload */
#define VENC_FEC_HDR 6

/* Producer thread only, except `on` and `percent` (set by the control
 * thread, latched into `frame` / `frame_percent` at begin_frame) and the
 * three counters (atomic relaxed, read by the API). */
typedef struct {
	int on;
	unsigned percent; /* parity, % of the video (venc_fec_set_percent) */
	int frame;      /* this frame: 0 off, 1 capturing, 2 capture ended */
	unsigned frame_percent;
	uint8_t *arena; /* allocated on first enable, kept until venc_fec_free */
	uint16_t count;
	uint16_t base_seq;
	RtpPacketizerState rtp;
	int64_t credit;     /* parity budget at frame_percent, bytes x 100 */
	int64_t cap_credit; /* at VENC_FEC_PERCENT_MAX, bounds the floor */
	uint32_t parity_ew, video_ew; /* bytes per frame, EWMA */
	uint32_t frames;     /* measured since the last restart */
	/* parity_ew per mille of video_ew (low 16 bits), with the percent it
	 * was measured at (high 16); 0 until measured.  It restarts when the
	 * percent changes or FEC turns on. */
	uint32_t measured;
	uint32_t parity_pkts; /* counted by the backend as parity reaches the socket */
	uint32_t parity_drops; /* parity the socket refused, never in video drops */
	uint32_t unprotected;
} VencFec;

/* Live toggle.  The arena is allocated on the first enable; the producer
 * picks the flag up at its next begin_frame.  -1 if the allocation fails.
 * An enable sets VENC_FEC_PERCENT_DEFAULT if no percent was set. */
int venc_fec_set(VencFec *fec, int on);
/* Parity as % of the video, clamped to VENC_FEC_PERCENT_MIN..MAX; the
 * producer picks it up at its next begin_frame. */
void venc_fec_set_percent(VencFec *fec, unsigned percent);
/* The parity share the encoder split is worked out from, per mille of the
 * video: `percent`, or what the one-parity floor costs when that is more
 * (the larger of its cost measured on this stream at this percent or
 * below, and its estimate from cfg: bitrate, fps, slice count, payload
 * size), at most VENC_FEC_PERCENT_MAX.
 * fec may be NULL (before the output exists). */
uint32_t venc_fec_split_pm(const VencFec *fec, unsigned percent,
	const VencConfig *cfg);
/* The split for the stream as it runs now: 0 with fec NULL or off. */
uint32_t venc_fec_live_split_pm(const VencFec *fec, const VencConfig *cfg);
/* A live outgoing.fec / fecPercent change, shared by the backends.
 * program(ctx, split_pm) re-programs the encoder for the wire total at
 * that parity split (0: no parity); set_on(ctx, on) toggles the output's
 * FEC.  The side that shrinks goes first, so the wire never carries more
 * than the total; each failure rolls back.  0, or -1 on failure. */
int venc_fec_apply(VencFec *fec, int on, unsigned percent,
	const VencConfig *cfg, int (*program)(void *ctx, uint32_t split_pm),
	int (*set_on)(void *ctx, int on), void *ctx);
void venc_fec_begin_frame(VencFec *fec);
/* Keep a video packet that went out (or was counted as dropped) with its
 * sequence number used: source i must be seq base_seq + i.  Call only while
 * fec->frame is set. */
void venc_fec_capture(VencFec *fec, const uint8_t *header,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len);
/* Send this frame's parity through `write`. */
void venc_fec_emit(VencFec *fec, RtpPacketizerWriteFn write, void *opaque);
void venc_fec_free(VencFec *fec);

#endif /* VENC_FEC_H */
