#include "hevc_rtp.h"

#include "h26x_util.h"

#include <string.h>

static void apply_stats(HevcRtpStats *stats, const RtpPacketizerResult *result)
{
	if (!stats || !result || result->packet_count == 0)
		return;

	if (result->fragmented)
		stats->fu_packets += result->packet_count;
	else
		stats->single_packets += result->packet_count;
	stats->rtp_packets += result->packet_count;
	stats->rtp_payload_bytes += result->payload_bytes;
}

size_t hevc_rtp_send_nal(const uint8_t *data, size_t len,
	RtpPacketizerState *rtp, RtpPacketizerWriteFn write_cb, void *opaque,
	int is_last, size_t max_payload, HevcRtpStats *stats)
{
	RtpPacketizerResult result;
	size_t total_bytes;

	if (!data || len == 0 || !rtp || !write_cb)
		return 0;

	if (stats)
		stats->total_nals++;

	total_bytes = rtp_packetizer_send_hevc_nal(rtp, write_cb, opaque, data,
		len, is_last, max_payload, stats ? &result : NULL);
	if (stats)
		apply_stats(stats, &result);
	return total_bytes;
}

size_t hevc_rtp_prepend_param_sets(const H26xParamSets *params, uint8_t nal_type,
	RtpPacketizerState *rtp, RtpPacketizerWriteFn write_cb, void *opaque,
	size_t max_payload, HevcRtpStats *stats)
{
	H26xParamSetRef refs[3];
	size_t count;
	size_t total_bytes = 0;
	size_t i;

	if (!params || !rtp)
		return 0;

	count = h26x_param_sets_get_prepend(params, PT_H265, nal_type, refs,
		sizeof(refs) / sizeof(refs[0]));
	for (i = 0; i < count; ++i) {
		total_bytes += hevc_rtp_send_nal(refs[i].data, refs[i].len,
			rtp, write_cb, opaque, 0, max_payload, stats);
	}

	return total_bytes;
}

size_t hevc_rtp_param_sets_before(H26xParamSets *params, uint8_t type,
	const uint8_t *nal, size_t nal_len, RtpPacketizerState *rtp,
	RtpPacketizerWriteFn write_cb, void *opaque, size_t max_payload,
	HevcRtpStats *stats)
{
	size_t total_bytes = 0;

	if (!params)
		return 0;
	h26x_param_sets_update(params, PT_H265, type, nal, nal_len);
	if (type < 32) {
		/* VPS/SPS/PPS once per IDR picture, before its first slice
		 * (first_slice_segment_in_pic_flag), unless the encoder has
		 * just sent all three. */
		if (params->inband != 7 && nal_len > 2 && (nal[2] & 0x80))
			total_bytes = hevc_rtp_prepend_param_sets(params, type,
				rtp, write_cb, opaque, max_payload, stats);
		params->inband = 0;
	}
	return total_bytes;
}

void hevc_rtp_param_sets_sent(H26xParamSets *params, uint8_t type)
{
	if (params && type >= 32 && type <= 34)
		params->inband |= (uint8_t)(1u << (type - 32));
}

int hevc_rtp_ap_add(HevcRtpAp *ap, const uint8_t *nal, size_t nal_len,
	size_t max_payload)
{
	size_t cap, at;
	uint8_t f, layer, tid;

	if (!ap || !nal || nal_len < 2)
		return 0;
	cap = max_payload < sizeof(ap->buf) ? max_payload : sizeof(ap->buf);
	at = ap->count ? ap->len : 2;
	if (at + 2 + nal_len > cap)
		return 0;

	/* The AP header: F set if any NAL's is, the lowest LayerId and the
	 * lowest TID of the NALs it carries (RFC 7798 4.4.2). */
	f = nal[0] & 0x80;
	layer = (uint8_t)(((nal[0] & 0x01) << 5) | (nal[1] >> 3));
	tid = nal[1] & 0x07;
	if (ap->count) {
		uint8_t ap_layer = (uint8_t)(((ap->buf[0] & 0x01) << 5) |
			(ap->buf[1] >> 3));

		f |= ap->buf[0] & 0x80;
		if (ap_layer < layer)
			layer = ap_layer;
		if ((ap->buf[1] & 0x07) < tid)
			tid = ap->buf[1] & 0x07;
	}
	ap->buf[0] = (uint8_t)(f | (48 << 1) | (layer >> 5));
	ap->buf[1] = (uint8_t)(((layer & 0x1F) << 3) | tid);

	ap->buf[at] = (uint8_t)(nal_len >> 8);
	ap->buf[at + 1] = (uint8_t)nal_len;
	memcpy(ap->buf + at + 2, nal, nal_len);
	ap->len = at + 2 + nal_len;
	ap->count++;
	return 1;
}

size_t hevc_rtp_ap_send(HevcRtpAp *ap, RtpPacketizerState *rtp,
	RtpPacketizerWriteFn write_cb, void *opaque, size_t max_payload,
	HevcRtpStats *stats)
{
	size_t len;
	unsigned count;

	if (!ap || ap->count == 0)
		return 0;
	len = ap->len;
	count = ap->count;
	ap->len = 0;
	ap->count = 0;
	if (count == 1)  /* buf: AP header, NAL size, then the NAL */
		return hevc_rtp_send_nal(ap->buf + 4, len - 4, rtp, write_cb,
			opaque, 0, max_payload, stats);
	if (rtp_packetizer_send_packet(rtp, write_cb, opaque, ap->buf, len,
		NULL, 0, 0) != 0)
		return 0;
	if (stats) {
		stats->total_nals += count;
		stats->rtp_packets++;
		stats->rtp_payload_bytes += (uint32_t)len;
	}
	return len;
}

size_t hevc_rtp_send_annexb(const uint8_t *data, size_t len,
	H26xParamSets *params, RtpPacketizerState *rtp,
	RtpPacketizerWriteFn write_cb, void *opaque, int is_last,
	size_t max_payload, HevcRtpStats *stats)
{
	const uint8_t *nal, *next;
	size_t nal_len, next_len, cursor = 0, total_bytes = 0, sent;
	int more = 0;

	if (h26x_util_annexb_next(data, len, &cursor, &nal, &nal_len)) {
		more = h26x_util_annexb_next(data, len, &cursor, &next, &next_len);
	} else {
		/* No start code: one raw NAL (a raw NAL cannot contain one). */
		nal = data;
		nal_len = len;
		h26x_util_strip_start_code(&nal, &nal_len);
		if (!nal || nal_len == 0)
			return 0;
	}
	for (;;) {
		const uint8_t type = h26x_util_hevc_nalu_type(nal, nal_len);

		if (stats && type < 16) {
			stats->slices++;
			stats->slice_bytes += (uint32_t)nal_len;
		}

		if (params)
			total_bytes += hevc_rtp_param_sets_before(params, type,
				nal, nal_len, rtp, write_cb, opaque, max_payload,
				stats);
		sent = hevc_rtp_send_nal(nal, nal_len, rtp, write_cb, opaque,
			is_last && !more, max_payload, stats);
		total_bytes += sent;
		if (params && sent)
			hevc_rtp_param_sets_sent(params, type);
		if (!more)
			return total_bytes;
		nal = next;
		nal_len = next_len;
		more = h26x_util_annexb_next(data, len, &cursor, &next, &next_len);
	}
}
