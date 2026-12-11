#ifndef HEVC_RTP_H
#define HEVC_RTP_H

#include "h26x_param_sets.h"
#include "rtp_packetizer.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint32_t total_nals;
	uint32_t single_packets;
	uint32_t fu_packets;
	uint32_t rtp_packets;
	uint32_t rtp_payload_bytes;
	uint32_t slices;       /* non-IRAP slice NALs, for FEC payload sizing */
	uint32_t slice_bytes;
} HevcRtpStats;

/** Send one HEVC NAL: single-NAL packet when it fits, else FU-A fragments.
 *  This never aggregates; only CV610 builds Aggregation Packets, with
 *  hevc_rtp_ap_add() below.
 *  If is_last is non-zero, the final packet carries the RTP marker bit. */
size_t hevc_rtp_send_nal(const uint8_t *data, size_t len,
	RtpPacketizerState *rtp, RtpPacketizerWriteFn write_cb, void *opaque,
	int is_last, size_t max_payload, HevcRtpStats *stats);

/** Send VPS/SPS/PPS prepend NALs for an IDR NAL type, each as its own packet.
 *  No-op for non-IDR types. */
size_t hevc_rtp_prepend_param_sets(const H26xParamSets *params, uint8_t nal_type,
	RtpPacketizerState *rtp, RtpPacketizerWriteFn write_cb, void *opaque,
	size_t max_payload, HevcRtpStats *stats);

/** The shared VPS/SPS/PPS rule, for a sender that walks NALs itself:
 *  call _before() ahead of each NAL (it updates params and prepends the
 *  sets once per IDR picture, before its first slice, unless the encoder
 *  sent all three since the last slice; returns the bytes it sent), and
 *  _sent() after the NAL went out (the encoder's own set counts only
 *  then). */
size_t hevc_rtp_param_sets_before(H26xParamSets *params, uint8_t type,
	const uint8_t *nal, size_t nal_len, RtpPacketizerState *rtp,
	RtpPacketizerWriteFn write_cb, void *opaque, size_t max_payload,
	HevcRtpStats *stats);
void hevc_rtp_param_sets_sent(H26xParamSets *params, uint8_t type);

/** Send one encoder pack region as one RTP NAL (single or FU) per Annex-B
 *  NAL: every slice segment travels on its own, so a lost packet costs one
 *  slice instead of the picture.  A region with no start code is one raw
 *  NAL.  With params, every NAL updates the parameter sets and VPS/SPS/PPS
 *  go out once, before an IRAP picture's first slice.  is_last puts the
 *  marker on the region's final packet only. */
size_t hevc_rtp_send_annexb(const uint8_t *data, size_t len,
	H26xParamSets *params, RtpPacketizerState *rtp,
	RtpPacketizerWriteFn write_cb, void *opaque, int is_last,
	size_t max_payload, HevcRtpStats *stats);

/** An RFC 7798 Aggregation Packet (NAL type 48) being filled: buf holds the
 *  two-byte AP header, then each NAL as a 16-bit size and the NAL.  len and
 *  count start at 0. */
typedef struct {
	size_t len;
	unsigned count;
	uint8_t buf[RTP_BUFFER_MAX];
} HevcRtpAp;

/** Add one NAL to ap.  Returns 0, ap unchanged, when the AP would no longer
 *  fit in max_payload. */
int hevc_rtp_ap_add(HevcRtpAp *ap, const uint8_t *nal, size_t nal_len,
	size_t max_payload);

/** Send what ap holds, without the marker, and empty it: one NAL as a
 *  single-NAL packet, two or more as one Aggregation Packet.  Returns the
 *  bytes sent; 0 when ap was empty or the write failed. */
size_t hevc_rtp_ap_send(HevcRtpAp *ap, RtpPacketizerState *rtp,
	RtpPacketizerWriteFn write_cb, void *opaque, size_t max_payload,
	HevcRtpStats *stats);

#endif /* HEVC_RTP_H */
