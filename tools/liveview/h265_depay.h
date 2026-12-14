/* h265_depay.h — RTP (RFC 7798) packets in, whole H.265 frames out.
 *
 * Takes the packets venc sends (udp:// or unix://): single NAL units,
 * Aggregation Packets (type 48) and Fragmentation Units (type 49).  A frame
 * ends at the marker bit, or when the timestamp changes.  Packets of another
 * payload type (audio, RS parity) are skipped; they have their own sequence
 * numbers.
 *
 * A lost packet spoils the frame it belonged to and every frame after it
 * until the next keyframe: those are dropped, and need_key says so.
 *
 * A new SSRC, or a sequence number more than H265_DEPAY_RESTART_GAP away in
 * either direction, is a new stream (venc restarted, with a random first
 * sequence number): it is taken up from its next keyframe, not dropped as
 * late and not counted as lost.
 *
 * No I/O and no threads: the caller feeds packets from one thread. */

#ifndef H265_DEPAY_H
#define H265_DEPAY_H

#include <stddef.h>
#include <stdint.h>

#define H265_DEPAY_SET_MAX 256
#define H265_DEPAY_RESTART_GAP 1024u

typedef struct {
	uint8_t payload_type;
	size_t max_frame;

	uint8_t *buf;          /* the frame being built: start code + NAL, ... */
	size_t len, cap;
	uint32_t ts;
	uint32_t ssrc;
	uint16_t seq;
	int have_seq;
	int in_frame;
	int broken;            /* this frame lost a packet */
	int fu_open;
	int key;               /* this frame holds a keyframe slice */
	unsigned sets_seen;    /* bit 0 VPS, 1 SPS, 2 PPS in this frame */
	int need_key;

	/* The last VPS, SPS and PPS seen, for a keyframe that came without. */
	uint8_t sets[3][H265_DEPAY_SET_MAX];
	size_t sets_len[3];

	uint64_t packets, lost, other, frames, spoiled, restarts;
} H265Depay;

/* The caller owns `au` (malloc'd; Annex-B with 4-byte start codes) and
 * frees it.  A keyframe always starts with VPS, SPS and PPS. */
typedef void (*H265DepayFrameFn)(void *ctx, uint8_t *au, size_t len, int key,
	uint32_t rtp_ts);

void h265_depay_init(H265Depay *d, uint8_t payload_type, size_t max_frame);
void h265_depay_free(H265Depay *d);

/* Forget the frame being built and wait for a keyframe: for a new viewer,
 * or after packets were thrown away unread. */
void h265_depay_reset(H265Depay *d);

void h265_depay_push(H265Depay *d, const uint8_t *pkt, size_t len,
	H265DepayFrameFn fn, void *ctx);

#endif /* H265_DEPAY_H */
