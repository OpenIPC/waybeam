#include "star6e_output.h"

#include "venc_rec_writer.h"

#include "output_socket.h"
#include "timing.h"
#include "venc_config.h"

#include <arpa/inet.h>
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

/* STAR6E_REFTYPE_ENHANCE_P_NOTFORREF (=5) is defined in star6e.h. */

/* Walk the pack list once per pass: size, then copy.  Two passes rather than
 * a realloc loop because the sizes are already known and an IRAP can be
 * megabytes — a growing buffer would copy it repeatedly on the encode loop. */
static size_t stream_payload_bytes(const MI_VENC_Stream_t *stream,
	int *out_is_idr)
{
	size_t total = 0;
	unsigned int i;

	if (out_is_idr)
		*out_is_idr = 0;
	for (i = 0; i < stream->count; ++i) {
		const MI_VENC_Pack_t *pack = &stream->packet[i];
		unsigned int k;

		if (!pack->data)
			continue;
		if (pack->packNum == 0) {
			/* One NAL, described by the pack itself. */
			unsigned int nalu = (unsigned int)pack->naluType.h265Nalu;

			if (pack->length <= pack->offset)
				continue;
			if ((nalu == 19 || nalu == 20) && out_is_idr)
				*out_is_idr = 1;
			total += pack->length - pack->offset;
			continue;
		}
		for (k = 0; k < (unsigned int)pack->packNum; ++k) {
			MI_U32 off = pack->packetInfo[k].offset;
			MI_U32 len = pack->packetInfo[k].length;
			unsigned int nalu;

			if (len == 0 || off >= pack->length ||
			    len > (pack->length - off))
				continue;
			/* IDR_W_RADL (19) and IDR_N_LP (20), matching the
			 * synchronous writer's test exactly. */
			nalu = (unsigned int)pack->packetInfo[k].packType.h265Nalu;
			if ((nalu == 19 || nalu == 20) && out_is_idr)
				*out_is_idr = 1;
			total += len;
		}
	}
	return total;
}

uint8_t *star6e_output_stream_flatten(const MI_VENC_Stream_t *stream,
	size_t *out_len, int *out_is_idr)
{
	uint8_t *buf;
	size_t total;
	size_t off_out = 0;
	unsigned int i;
	int is_idr = 0;

	if (out_len)
		*out_len = 0;
	if (out_is_idr)
		*out_is_idr = 0;
	/* Same refusal as the synchronous writers: an incomplete packetInfo
	 * table means the pack boundaries are unknown, and half an access unit
	 * is worse than none. */
	if (!star6e_output_stream_packet_info_complete(stream))
		return NULL;

	total = stream_payload_bytes(stream, &is_idr);
	/* An access unit larger than the whole queue can never be recorded:
	 * push() would reject it at the cap and free it again.  Refusing here
	 * skips a multi-megabyte malloc+memcpy that exists only to be thrown
	 * away — and on a 64 MB SoC that allocation is not free. */
	if (total == 0 || total > VENC_REC_WRITER_MAX_BYTES)
		return NULL;
	buf = malloc(total);
	if (!buf)
		return NULL;

	for (i = 0; i < stream->count; ++i) {
		const MI_VENC_Pack_t *pack = &stream->packet[i];
		unsigned int k;

		if (!pack->data)
			continue;
		if (pack->packNum == 0) {
			if (pack->length > pack->offset) {
				size_t len = pack->length - pack->offset;

				memcpy(buf + off_out, pack->data + pack->offset,
					len);
				off_out += len;
			}
			continue;
		}
		for (k = 0; k < (unsigned int)pack->packNum; ++k) {
			MI_U32 off = pack->packetInfo[k].offset;
			MI_U32 len = pack->packetInfo[k].length;

			if (len == 0 || off >= pack->length ||
			    len > (pack->length - off))
				continue;
			memcpy(buf + off_out, pack->data + off, len);
			off_out += len;
		}
	}

	if (out_len)
		*out_len = off_out;
	if (out_is_idr)
		*out_is_idr = is_idr;
	return buf;
}

int star6e_output_stream_packet_info_complete(
	const MI_VENC_Stream_t *stream)
{
	unsigned int i;

	if (!stream || stream->count == 0 || !stream->packet)
		return 0;
	for (i = 0; i < stream->count; ++i) {
		const MI_VENC_Pack_t *pack = &stream->packet[i];
		const unsigned int info_cap = (unsigned int)(
			sizeof(pack->packetInfo) / sizeof(pack->packetInfo[0]));
		unsigned int k;

		if (!pack->data || pack->packNum > info_cap)
			return 0;
		if (pack->packNum == 0) {
			if (pack->length <= pack->offset)
				return 0;
			continue;
		}
		for (k = 0; k < (unsigned int)pack->packNum; ++k) {
			MI_U32 offset = pack->packetInfo[k].offset;
			MI_U32 length = pack->packetInfo[k].length;

			if (length == 0 || offset >= pack->length ||
			    length > pack->length - offset)
				return 0;
		}
	}
	return 1;
}

int star6e_output_reject_incomplete_access_unit(Star6eOutput *output,
	const MI_VENC_Stream_t *stream)
{
	if (star6e_output_stream_packet_info_complete(stream))
		return 0;
	if (output) {
		__atomic_add_fetch(&output->bad_au_drops, 1, __ATOMIC_RELAXED);
		/* No-op off frame-shm; the per-output counter above is the
		 * transport-independent record. */
		venc_frame_ring_note_other_drop(output->frame_ring);
		if (!output->trunc_warned) {
			output->trunc_warned = 1;
			fprintf(stderr,
				"WARN: Star6E packetInfo table is incomplete "
				"or invalid; dropping whole access unit\n");
		}
		/* Transport-independent: this runs before the frame_ring/RTP
		 * branch in star6e_output_send_frame(), because a malformed AU
		 * is an encoder fault, not ring pressure.  Skip only the
		 * droppable SVC-T top layer, which breaks no chain. */
		if (output->request_idr &&
		    !(output->svct_active &&
		      stream->h265Info.refType ==
			      STAR6E_REFTYPE_ENHANCE_P_NOTFORREF))
			output->request_idr(output->idr_ctx);
	}
	return 1;
}

/* Abort a partially written ring slot because the access unit does not fit.
 *
 * The drop is counted -- stats.oversize_drops, and separately mirrored into
 * the ring header's other_drops by venc_frame_ring_note_other_drop() -- but
 * until now nothing was logged, so the frame
 * simply vanished: 0.73.0 removed the frame-size caps that were supposed to
 * prevent it, and ring v2 removed the recovery IDR that used to heal the
 * chain afterwards.
 *
 * Deliberately does NOT request an IDR.  An access unit that overflows the
 * slot does so because the craft's bitrate genuinely exceeds it, which
 * repeats every GOP -- asking each time would be exactly the automatic
 * keyframing ring v2 removed. */
static void star6e_output_abort_oversize(Star6eOutput *output)
{
	venc_frame_ring_abort_write(output->frame_ring);
	if (output->oversize_warned)
		return;
	output->oversize_warned = 1;
	fprintf(stderr,
		"WARN: Star6E access unit exceeds the frame-shm slot "
		"(%u bytes of payload); dropping the whole frame\n",
		(unsigned)(output->frame_ring->slot_data_size -
			VENC_FRAME_META_SIZE));
}

/* Datagrams lost to congestion (socket_drops) or a real error
 * (send_errors), or parity lost either way: parity has its own counter, so
 * socket_drops (the sidecar's transport_drops) and the frame's fec_lost0
 * baseline count video only. */
static void star6e_count_lost(Star6eOutput *output, uint32_t packets,
	int as_error)
{
	if (output->batch.parity)
		__atomic_fetch_add(&output->fec.parity_drops, packets,
			__ATOMIC_RELAXED);
	else if (as_error)
		output->send_errors += packets;
	else
		__atomic_fetch_add(&output->socket_drops, packets,
			__ATOMIC_RELAXED);
}

/* Classify a failed send.  Congestion — the peer's datagram queue stayed
 * full for the whole SO_SNDTIMEO window, or the device queue is full — is a
 * transport drop, not a fault, and the EAGAIN case also calibrates the
 * unix:// fill denominator.  Everything else is a real error.  Reads the
 * errno set by the failed send, so call it immediately after. */
static void star6e_account_send_failure(Star6eOutput *output, int fd,
	uint32_t packets)
{
	const int congested = errno == EAGAIN || errno == EWOULDBLOCK ||
		errno == ENOBUFS;

	if (congested)
		output_socket_note_saturation(fd, &output->send_queue);
	star6e_count_lost(output, packets, !congested);
}

static int resolve_shared_audio_target(const Star6eAudioOutput *audio_output,
	Star6eAudioSendTarget *target)
{
	if (!audio_output || !audio_output->video_output || !target)
		return -1;

	if (audio_output->video_output->socket_handle < 0 ||
	    audio_output->video_output->dst_len == 0) {
		return -1;
	}

	target->socket_handle = audio_output->video_output->socket_handle;
	memcpy(&target->dst, &audio_output->video_output->dst, sizeof(target->dst));
	target->dst_len = audio_output->video_output->dst_len;
	return 0;
}

static int resolve_dedicated_audio_target(const Star6eAudioOutput *audio_output,
	Star6eAudioSendTarget *target)
{
	struct sockaddr_in *udp_dst;

	if (!audio_output || !audio_output->video_output || !target ||
	    audio_output->socket_handle < 0) {
		return -1;
	}

	target->socket_handle = audio_output->socket_handle;
	if (audio_output->video_output->transport == VENC_OUTPUT_URI_UDP &&
	    audio_output->video_output->dst_len == sizeof(struct sockaddr_in)) {
		memcpy(&target->dst, &audio_output->video_output->dst,
			sizeof(target->dst));
		target->dst_len = audio_output->video_output->dst_len;
		udp_dst = (struct sockaddr_in *)&target->dst;
		udp_dst->sin_port = htons(audio_output->port_override);
		return 0;
	}

	memcpy(&target->dst, &audio_output->fallback_dst, sizeof(target->dst));
	target->dst_len = audio_output->fallback_dst_len;
	return 0;
}

static int resolve_audio_target(const Star6eAudioOutput *audio_output,
	Star6eAudioSendTarget *target)
{
	if (!audio_output || !target)
		return -1;
	if (audio_output->port_override == 0)
		return resolve_shared_audio_target(audio_output, target);
	return resolve_dedicated_audio_target(audio_output, target);
}

static int resolve_cached_audio_target(Star6eAudioOutput *ao,
	Star6eAudioSendTarget *target)
{
	uint32_t gen, gen_after;

	if (!ao || !target || !ao->video_output)
		return -1;

	gen = __atomic_load_n(&ao->video_output->transport_gen, __ATOMIC_ACQUIRE);
	if (ao->cache_valid && ao->cached_gen == gen && !(gen & 1)) {
		*target = ao->cached_target;
		return 0;
	}

	/* Cache miss or writer in progress — resolve from live state */
	if (resolve_audio_target(ao, target) != 0)
		return -1;

	/* Use and cache only a consistent read: no writer active and none
	 * finished in between.  A torn read may pair a just-closed fd with a
	 * stale address, so this send is dropped instead.  The fence keeps the plain target reads above ordered before the
	 * re-read of the generation (seqlock reader rule).  GCC rejects
	 * fences under -fsanitize=thread, which does not model them. */
#ifndef __SANITIZE_THREAD__
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	gen_after = __atomic_load_n(&ao->video_output->transport_gen,
		__ATOMIC_ACQUIRE);
	if (gen_after != gen || (gen & 1))
		return -1;
	ao->cached_target = *target;
	ao->cached_gen = gen;
	ao->cache_valid = 1;
	return 0;
}

static int send_audio_rtp(const uint8_t *header,
	size_t header_len, const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len, void *opaque)
{
	const Star6eAudioSendTarget *target = opaque;

	if (!target)
		return -1;

	return output_socket_send_parts(target->socket_handle, &target->dst,
		target->dst_len, 0 /* audio socket never connect()ed */,
		header, header_len, payload1, payload1_len, payload2, payload2_len);
}

static void star6e_output_setup_reset(Star6eOutputSetup *setup)
{
	if (!setup)
		return;

	memset(setup, 0, sizeof(*setup));
	setup->uri.type = VENC_OUTPUT_URI_UDP;
}

void star6e_output_reset(Star6eOutput *output)
{
	if (!output)
		return;

	memset(output, 0, sizeof(*output));
	output->socket_handle = -1;
	output->transport = VENC_OUTPUT_URI_UDP;
}

int star6e_output_prepare(Star6eOutputSetup *setup, const char *server_uri,
	int connected_udp)
{
	if (!setup)
		return -1;

	star6e_output_setup_reset(setup);
	setup->requested_connected_udp = connected_udp ? 1 : 0;

	if (!server_uri || !server_uri[0])
		return 0;

	setup->has_server = 1;
	if (venc_config_parse_output_uri(server_uri, &setup->uri) != 0)
		return -1;

	return 0;
}

int star6e_output_init(Star6eOutput *output, const Star6eOutputSetup *setup)
{
	if (!output)
		return -1;

	star6e_output_reset(output);
	if (!setup)
		return -1;

	output->requested_connected_udp = setup->requested_connected_udp;
	output->allow_unix_encoder_stall = setup->allow_unix_encoder_stall;
	/* RS parity rides the udp:// / unix:// RTP batch only; no server yet
	 * counts, since a live server change cannot leave those two. */
	if (setup->fec_percent)
		venc_fec_set_percent(&output->fec, setup->fec_percent);
	if (setup->fec && (setup->uri.type == VENC_OUTPUT_URI_UDP ||
	    setup->uri.type == VENC_OUTPUT_URI_UNIX) &&
	    star6e_output_set_fec(output, 1) != 0)
		return -1;
	if (!setup->has_server)
		return 0;

	if (setup->uri.type == VENC_OUTPUT_URI_FRAME_SHM) {
		output->frame_ring = venc_frame_ring_create(
			setup->uri.endpoint, 8, 384 * 1024);
		if (!output->frame_ring) {
			fprintf(stderr, "ERROR: venc_frame_ring_create(%s) failed\n",
				setup->uri.endpoint);
			return -1;
		}

		output->transport = VENC_OUTPUT_URI_FRAME_SHM;
		memset(&output->dst, 0, sizeof(output->dst));
		output->dst_len = 0;
		output->connected_udp = 0;
		__atomic_fetch_add(&output->transport_gen, 2, __ATOMIC_RELEASE);
		return 0;
	}

	if (output_socket_configure(&output->socket_handle, &output->dst,
	    &output->dst_len, &output->transport, &setup->uri,
	    output->requested_connected_udp, output->allow_unix_encoder_stall,
	    &output->connected_udp) != 0)
		return -1;
	(void)output_socket_capture_capacity(output->socket_handle,
		&output->send_queue);
	__atomic_fetch_add(&output->transport_gen, 2, __ATOMIC_RELEASE);
	return 0;
}

int star6e_output_set_fec(Star6eOutput *output, int on)
{
	if (!output)
		return -1;
	if (on && !output->fec.arena &&
	    output->transport != VENC_OUTPUT_URI_UDP &&
	    output->transport != VENC_OUTPUT_URI_UNIX)
		return -1;
	return venc_fec_set(&output->fec, on);
}

int star6e_output_frame_ring_fill(
	const Star6eOutput *output, venc_frame_ring_fill_t *out)
{
	if (!output || !output->frame_ring || !out)
		return -1;
	return venc_frame_ring_get_fill(output->frame_ring, out);
}

void star6e_output_observe_pressure(Star6eOutput *output)
{
	if (!output)
		return;
	venc_pressure_observe(&output->pressure, output->frame_ring,
		output->transport, output->socket_handle, &output->send_queue,
		&output->socket_drops, &output->socket_writes);
}

uint32_t star6e_output_drain_send_errors(Star6eOutput *output)
{
	uint32_t n;
	if (!output)
		return 0;
	n = output->send_errors;
	output->send_errors = 0;
	return n;
}

/* Flush the accumulated batch via sendmmsg().
 *
 * On partial success (sendmmsg returns 0 < n < count) or EINTR, retry
 * from the first unsent message.
 *
 * Two distinct failure modes are accounted separately:
 *
 *   EAGAIN / a short write  — the peer's queue is full.  On unix:// this
 *     is the SO_SNDTIMEO window expiring; it is congestion, not a fault,
 *     and it calibrates the fill_pct denominator (output_socket_note_
 *     saturation).  Counted into output->socket_drops, which reaches the
 *     sidecar trailer as transport_drops.
 *
 *   anything else — a real error (peer gone, bad address).  Counted into
 *     output->send_errors as before.
 *
 * Either way the remaining packets are abandoned rather than retried
 * indefinitely: an over-budget frame is already undecodable at the
 * receiver (the H.265 reference chain is broken by the first lost packet),
 * so continuing to block only propagates the stall into capture.
 *
 * Returns number of messages successfully sent. Always resets
 * batch->count to 0. */
static int star6e_batch_flush(Star6eOutput *output)
{
	Star6eOutputBatch *b = &output->batch;
	size_t sent_total = 0;
	uint64_t started;
	uint64_t deadline;
	uint64_t elapsed;
	int flags;
	int fd;

	if (b->count == 0)
		return 0;
	if (b->discard_remaining) {
		star6e_count_lost(output, (uint32_t)b->count,
			b->discard_as_error);
		b->count = 0;
		return 0;
	}

	/* Use the batch-snapshotted socket — output->socket_handle can be
	 * mutated by a concurrent apply_server() on the HTTP thread between
	 * begin_frame and here. */
	fd = b->socket_handle;
	if (fd < 0) {
		star6e_count_lost(output, (uint32_t)b->count, 1);
		b->discard_remaining = 1;
		b->discard_as_error = 1;
		b->count = 0;
		return 0;
	}

	started = 0;
	deadline = 0;
	if (!b->allow_unix_encoder_stall) {
		started = wb_monotonic_us();
		deadline = started + b->flush_budget_us;
	}
	/* Stall mode has no send timeout, so a blocking send never sees the
	 * full queue that calibrates the fill denominator.  Send without
	 * waiting until the queue first fills, calibrate, then block. */
	flags = b->allow_unix_encoder_stall ? MSG_DONTWAIT : 0;

	while (sent_total < b->count) {
		int n = sendmmsg(fd, b->msgs + sent_total,
			(unsigned int)(b->count - sent_total), flags);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				/* unix:// only — udp:// carries no send
				 * timeout and so never reports EAGAIN.  Each
				 * retry has already cost a SO_SNDTIMEO sleep
				 * in the kernel, so looping to the deadline
				 * costs ~2 iterations, not a busy-spin.  In
				 * stall mode this is the MSG_DONTWAIT try. */
				output_socket_note_saturation(fd,
					&output->send_queue);
				if (b->allow_unix_encoder_stall) {
					flags = 0;
					continue;
				}
				if (wb_monotonic_us() < deadline)
					continue;
				star6e_count_lost(output,
					(uint32_t)(b->count - sent_total), 0);
				b->discard_remaining = 1;
				break;
			}
			if (errno == ENOBUFS) {
				/* Device/qdisc queue full, typically udp:// on
				 * a congested link.  Returned immediately with
				 * no sleep, so retrying here would spin the
				 * encode thread for the whole budget.  Count
				 * as congestion and move on. */
				star6e_count_lost(output,
					(uint32_t)(b->count - sent_total), 0);
				b->discard_remaining = 1;
				break;
			}
			/* Permanent error on the next unsent message:
			 * account remaining as drops and bail. */
			star6e_count_lost(output,
				(uint32_t)(b->count - sent_total), 1);
			b->discard_remaining = 1;
			b->discard_as_error = 1;
			break;
		}
		if (n == 0) {
			/* Defensive: sendmmsg returning 0 should not happen,
			 * but treat as permanent to avoid a spin. */
			star6e_count_lost(output,
				(uint32_t)(b->count - sent_total), 1);
			b->discard_remaining = 1;
			b->discard_as_error = 1;
			break;
		}
		sent_total += (size_t)n;
		/* A short write means the queue filled mid-batch: an exact
		 * capacity reading for the unix:// fill denominator. */
		if (sent_total < b->count) {
			output_socket_note_saturation(fd, &output->send_queue);
			if (b->allow_unix_encoder_stall) {
				flags = 0;
				continue;
			}
			if (wb_monotonic_us() >= deadline) {
				star6e_count_lost(output,
					(uint32_t)(b->count - sent_total), 0);
				b->discard_remaining = 1;
				break;
			}
		}
	}

	__atomic_fetch_add(&output->socket_writes, (uint32_t)sent_total,
		__ATOMIC_RELAXED);
	if (!b->allow_unix_encoder_stall) {
		elapsed = wb_monotonic_us() - started;
		if (elapsed >= b->flush_budget_us) {
			b->flush_budget_us = 0;
			b->discard_remaining = 1;
		} else {
			b->flush_budget_us -= (uint32_t)elapsed;
		}
	}
	b->count = 0;
	return (int)sent_total;
}

/* Video datagrams this output has failed to send, by any cause. */
static uint32_t star6e_output_lost(const Star6eOutput *output)
{
	return __atomic_load_n(&output->socket_drops, __ATOMIC_RELAXED) +
		output->send_errors;
}

void star6e_output_begin_frame(Star6eOutput *output)
{
	Star6eOutputBatch *b;
	uint32_t gen_before, gen_after;

	if (!output)
		return;
	b = &output->batch;
	b->count = 0;
	b->active = 0;
	venc_fec_begin_frame(&output->fec);
	output->fec_lost0 = star6e_output_lost(output);
	b->flush_budget_us = STAR6E_OUTPUT_FLUSH_BUDGET_US;
	b->discard_remaining = 0;
	b->discard_as_error = 0;

	/* Seqlock read of transport state: retry while apply_server() holds
	 * an odd generation. Matches the writer pattern in
	 * star6e_output_apply_server. */
	for (;;) {
		gen_before = __atomic_load_n(&output->transport_gen,
			__ATOMIC_ACQUIRE);
		if (gen_before & 1u) {
			/* Writer in progress.  apply_server() holds the odd
			 * generation across socket()/setsockopt()/connect()
			 * on the normal-priority HTTP thread.  Sleep rather
			 * than yield: this thread runs SCHED_FIFO pinned to
			 * CPU 0, and sched_yield() never hands the CPU to a
			 * lower-priority thread, so the writer could not
			 * finish while it shares that CPU. */
			usleep(100);
			continue;
		}
		b->socket_handle = output->socket_handle;
		b->dst = output->dst;
		b->dst_len = output->dst_len;
		b->connected_udp = output->connected_udp;
		b->allow_unix_encoder_stall =
			(output->transport == VENC_OUTPUT_URI_UNIX) &&
			output->allow_unix_encoder_stall;
		gen_after = __atomic_load_n(&output->transport_gen,
			__ATOMIC_ACQUIRE);
		if (gen_before == gen_after)
			break;
	}

	b->active = (b->socket_handle >= 0) ? 1 : 0;
}

static int star6e_output_send_parts(Star6eOutput *output,
	const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len);

static int star6e_fec_write(const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len, void *opaque)
{
	return star6e_output_send_parts(opaque, header, header_len,
		payload1, payload1_len, payload2, payload2_len);
}

int star6e_output_end_frame(Star6eOutput *output)
{
	int sent;

	if (!output || !output->batch.active)
		return 0;
	/* Video first, so the frame never waits on its parity encode.  No
	 * parity once the frame's budget is spent or the socket gave up; the
	 * frame counts as unprotected only if its video all went out, since a
	 * refused packet is already a transport drop.  fec.count is 0 unless
	 * fec.frame latched on.  Parity is counted as it reaches the socket,
	 * and a parity datagram that does not as fec.parity_drops. */
	sent = star6e_batch_flush(output);
	if (output->fec.count && output->batch.discard_remaining) {
		if (star6e_output_lost(output) == output->fec_lost0)
			__atomic_fetch_add(&output->fec.unprotected,
				output->fec.count, __ATOMIC_RELAXED);
	} else if (output->fec.count) {
		const uint32_t w0 = __atomic_load_n(&output->socket_writes,
			__ATOMIC_RELAXED);

		output->batch.parity = 1;
		venc_fec_emit(&output->fec, star6e_fec_write, output);
		sent += star6e_batch_flush(output);
		output->batch.parity = 0;
		__atomic_fetch_add(&output->fec.parity_pkts,
			__atomic_load_n(&output->socket_writes, __ATOMIC_RELAXED) - w0,
			__ATOMIC_RELAXED);
	}
	output->batch.active = 0;
	return sent;
}

/* Queue one RTP packet into the active batch. Returns 0 on success,
 * -1 if the packet cannot fit the scratch slot (caller falls back to
 * immediate send).
 *
 * Both the header and payload1 are copied into scratch because both live
 * on the caller's stack and are reused between packets (rtp header is
 * built in rtp_packetizer_send_packet; payload1 is either a 3-byte FU-A
 * header or a single NAL unit). payload2, when present, is a slice of the
 * VENC stream buffer
 * which remains valid until MI_VENC_ReleaseStream is called in the
 * pipeline after end_frame(), so we keep it as a zero-copy iovec. */
static int star6e_batch_enqueue(Star6eOutput *output,
	const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len)
{
	Star6eOutputBatch *b = &output->batch;
	size_t slot;
	size_t scratch_len = header_len + payload1_len;
	struct iovec *iov;
	struct msghdr *hdr;

	if (scratch_len > STAR6E_OUTPUT_BATCH_SLOT_SCRATCH)
		return -1;
	if (b->discard_remaining) {
		star6e_count_lost(output, 1, b->discard_as_error);
		return 0;
	}

	if (b->count >= STAR6E_OUTPUT_BATCH_MAX) {
		star6e_batch_flush(output);
		if (b->discard_remaining) {
			star6e_count_lost(output, 1, b->discard_as_error);
			return 0;
		}
	}

	slot = b->count;
	iov = &b->iov[slot * 2];
	hdr = &b->msgs[slot].msg_hdr;

	/* Copy header + payload1 into owned scratch so the caller can reuse
	 * both stack buffers for the next packet before we flush. */
	memcpy(b->scratch[slot], header, header_len);
	memcpy(b->scratch[slot] + header_len, payload1, payload1_len);
	iov[0].iov_base = b->scratch[slot];
	iov[0].iov_len = scratch_len;

	if (payload2 && payload2_len > 0) {
		iov[1].iov_base = (void *)payload2;
		iov[1].iov_len = payload2_len;
	}

	memset(hdr, 0, sizeof(*hdr));
	/* Use the transport snapshot taken at begin_frame(), not the live
	 * output fields — those may be mutated by apply_server() on the
	 * HTTP thread. */
	if (b->connected_udp) {
		hdr->msg_name = NULL;
		hdr->msg_namelen = 0;
	} else {
		hdr->msg_name = (void *)&b->dst;
		hdr->msg_namelen = b->dst_len;
	}
	hdr->msg_iov = iov;
	hdr->msg_iovlen = (payload2 && payload2_len > 0) ? 2 : 1;
	b->msgs[slot].msg_len = 0;

	b->count++;
	return 0;
}

int star6e_output_send_rtp_parts(Star6eOutput *output,
	const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len)
{
	if (star6e_output_send_parts(output, header, header_len,
	    payload1, payload1_len, payload2, payload2_len) != 0)
		return -1;
	/* After a successful send only: the packetizer advances seq only
	 * then, so source i is always seq base_seq + i. */
	if (output->fec.frame)
		venc_fec_capture(&output->fec, header, payload1, payload1_len,
			payload2, payload2_len);
	return 0;
}

static int star6e_output_send_parts(Star6eOutput *output,
	const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len)
{
	if (!output || !header || !payload1 || header_len == 0 || payload1_len == 0)
		return -1;

	if (output->batch.active) {
		if (star6e_batch_enqueue(output, header, header_len,
		    payload1, payload1_len, payload2, payload2_len) == 0)
			return 0;
		/* Scratch slot too small for this packet — flush anything
		 * we already have (to preserve ordering), then fall through
		 * to immediate send for this one packet. */
		star6e_batch_flush(output);
	}

	/* Fallback: either batching inactive (probe/audio paths) or
	 * a packet too big for scratch — send immediately. */
	if (output_socket_send_parts_stall(output->socket_handle, &output->dst,
	    output->dst_len, output->connected_udp,
	    header, header_len, payload1, payload1_len,
	    payload2, payload2_len,
	    output->transport == VENC_OUTPUT_URI_UNIX &&
	    output->allow_unix_encoder_stall, &output->send_queue) != 0) {
		star6e_account_send_failure(output, output->socket_handle, 1);
		return -1;
	}
	__atomic_fetch_add(&output->socket_writes, 1, __ATOMIC_RELAXED);
	return 0;
}

static size_t star6e_output_send_frame_ring(Star6eOutput *output,
	const MI_VENC_Stream_t *stream)
{
	VencFrameMeta meta;
	size_t total_bytes = 0;
	unsigned int i;
	int is_idr = 0;

	if (!output || !output->frame_ring || !stream)
		return 0;

	/* IDR detection (types 19, 20): per NAL from packetInfo[], or, for a
	 * pack that is one NAL (packNum == 0), from the pack's own naluType --
	 * packetInfo[] is not filled then.  The data/length test mirrors the
	 * write loop below; the completeness check before this already drops
	 * an access unit with such a pack. */
	for (i = 0; i < stream->count && !is_idr; ++i) {
		const MI_VENC_Pack_t *pack = &stream->packet[i];
		if (pack->packNum > 0) {
			unsigned int nal_count = (unsigned int)pack->packNum;
			unsigned int k;
			for (k = 0; k < nal_count; ++k) {
				uint8_t nt = (uint8_t)pack->packetInfo[k]
					.packType.h265Nalu;
				if (nt == 19 || nt == 20) {
					is_idr = 1;
					break;
				}
			}
		} else if (pack->data && pack->length > pack->offset) {
			unsigned int nt = (unsigned int)pack->naluType.h265Nalu;

			if (nt == 19 || nt == 20)
				is_idr = 1;
		}
	}

	memset(&meta, 0, sizeof(meta));
	meta.pts = (stream->count > 0 && stream->packet)
		? (uint32_t)stream->packet[0].timestamp : 0;
	meta.codec = VENC_FRAME_CODEC_H265;
	meta.flags = is_idr ? VENC_FRAME_FLAG_IDR : 0;
	if (!is_idr && output->gdr_active) {
		/* A live fps change re-sizes the cycle from the HTTP thread: one
		 * read a frame, and a position past a shrunk cycle wraps.  This
		 * thread alone moves the position. */
		const uint8_t len = __atomic_load_n(&output->gdr_cycle_len,
			__ATOMIC_RELAXED);

		if (output->gdr_counter >= len)
			output->gdr_counter = 0;
		meta.flags |= VENC_FRAME_FLAG_GDR;
		meta.gdr_pos = output->gdr_counter;
		meta.gdr_len = len;
		output->gdr_counter++;
		if (output->gdr_counter >= len)
			output->gdr_counter = 0;
	} else if (is_idr) {
		output->gdr_counter = 0;
	}
	if (output->svct_active &&
	    stream->h265Info.refType == STAR6E_REFTYPE_ENHANCE_P_NOTFORREF)
		meta.flags |= VENC_FRAME_FLAG_ENHANCE;

	if (venc_frame_ring_begin_write(output->frame_ring, &meta) != 0)
		return 0;

	for (i = 0; i < stream->count; ++i) {
		const MI_VENC_Pack_t *pack = &stream->packet[i];

		if (!pack->data)
			continue;

		if (pack->packNum > 0) {
			unsigned int nal_count = (unsigned int)pack->packNum;
			unsigned int k;

			for (k = 0; k < nal_count; ++k) {
				MI_U32 length = pack->packetInfo[k].length;
				MI_U32 offset = pack->packetInfo[k].offset;

				if (length == 0 || offset >= pack->length ||
				    length > (pack->length - offset))
					continue;

				if (venc_frame_ring_append(output->frame_ring,
				    pack->data + offset, length) != 0) {
					star6e_output_abort_oversize(output);
					return 0;
				}
				total_bytes += length;
			}
			continue;
		}

		if (pack->length > pack->offset) {
			MI_U32 length = pack->length - pack->offset;

			if (venc_frame_ring_append(output->frame_ring,
			    pack->data + pack->offset, length) != 0) {
				star6e_output_abort_oversize(output);
				return 0;
			}
			total_bytes += length;
		}
	}

	venc_frame_ring_commit_write(output->frame_ring);
	return total_bytes;
}

size_t star6e_output_send_frame(Star6eOutput *output,
	const MI_VENC_Stream_t *stream,
	Star6eOutputRtpSendFn rtp_send, void *opaque)
{
	size_t total;

	if (!output || !stream)
		return 0;
	if (star6e_output_reject_incomplete_access_unit(output, stream))
		return 0;

	if (output->frame_ring)
		return star6e_output_send_frame_ring(output, stream);

	if (!rtp_send)
		return 0;
	star6e_output_begin_frame(output);
	total = rtp_send(output, stream, opaque);
	star6e_output_end_frame(output);
	return total;
}

int star6e_output_apply_server(Star6eOutput *output, const char *uri)
{
	VencOutputUri parsed;

	if (!output || !uri)
		return -1;
	if (output->frame_ring) {
		fprintf(stderr, "ERROR: live switch away from frame-shm:// is not "
			"supported (requires restart)\n");
		return -1;
	}
	if (venc_config_parse_output_uri(uri, &parsed) != 0)
		return -1;
	if (parsed.type == VENC_OUTPUT_URI_FRAME_SHM) {
		fprintf(stderr, "ERROR: live switch to frame-shm:// "
			"is not supported\n");
		return -1;
	}

	__atomic_fetch_add(&output->transport_gen, 1, __ATOMIC_RELEASE); /* odd = writing */
	if (output_socket_configure(&output->socket_handle, &output->dst,
	    &output->dst_len, &output->transport, &parsed,
	    output->requested_connected_udp, output->allow_unix_encoder_stall,
	    &output->connected_udp) != 0) {
		__atomic_fetch_add(&output->transport_gen, 1, __ATOMIC_RELEASE); /* restore even */
		return -1;
	}
	(void)output_socket_capture_capacity(output->socket_handle,
		&output->send_queue);
	__atomic_fetch_add(&output->transport_gen, 1, __ATOMIC_RELEASE); /* even = stable */
	return 0;
}

void star6e_output_teardown(Star6eOutput *output)
{
	if (!output)
		return;

	if (output->frame_ring) {
		venc_frame_ring_destroy(output->frame_ring);
		output->frame_ring = NULL;
	}
	if (output->socket_handle >= 0) {
		close(output->socket_handle);
		output->socket_handle = -1;
	}
	venc_fec_free(&output->fec);

	memset(&output->dst, 0, sizeof(output->dst));
	output->dst_len = 0;
	output->connected_udp = 0;
	output->requested_connected_udp = 0;
	output->allow_unix_encoder_stall = 0;
	output->transport = VENC_OUTPUT_URI_UDP;
}

void star6e_audio_output_reset(Star6eAudioOutput *audio_output)
{
	if (!audio_output)
		return;

	memset(audio_output, 0, sizeof(*audio_output));
	audio_output->socket_handle = -1;
}

int star6e_audio_output_init(Star6eAudioOutput *audio_output,
	const Star6eOutput *video_output, uint16_t port_override)
{
	if (!audio_output)
		return -1;

	star6e_audio_output_reset(audio_output);
	if (!video_output)
		return -1;

	audio_output->video_output = video_output;
	audio_output->port_override = port_override;
	if (port_override == 0) {
		return 0;
	}

	audio_output->socket_handle = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (audio_output->socket_handle < 0) {
		fprintf(stderr, "[audio] ERROR: cannot create audio UDP socket\n");
		return -1;
	}

	if (output_socket_fill_udp_destination("127.0.0.1", port_override,
	    &audio_output->fallback_dst, &audio_output->fallback_dst_len) != 0) {
		close(audio_output->socket_handle);
		audio_output->socket_handle = -1;
		return -1;
	}

	return 0;
}

uint16_t star6e_audio_output_port(const Star6eAudioOutput *audio_output)
{
	const struct sockaddr_in *dst;

	if (!audio_output)
		return 0;
	if (audio_output->port_override != 0)
		return audio_output->port_override;
	if (!audio_output->video_output ||
	    audio_output->video_output->transport != VENC_OUTPUT_URI_UDP ||
	    audio_output->video_output->dst_len != sizeof(*dst)) {
		return 0;
	}

	dst = (const struct sockaddr_in *)&audio_output->video_output->dst;
	return ntohs(dst->sin_port);
}

int star6e_audio_output_send_rtp(Star6eAudioOutput *audio_output,
	const uint8_t *data, size_t len, RtpPacketizerState *rtp_state,
	uint32_t frame_ticks)
{
	Star6eAudioSendTarget target;
	int ret = -1;

	if (!audio_output || !data || len == 0 || !rtp_state)
		return -1;
	/* RTP time follows capture cadence: a dropped frame (send failure, no
	 * target, or a retarget in progress) still advances the timestamp, and
	 * the sequence too, so the receiver sees a gap instead of later audio
	 * shifted against video.  Same rule as cv610_audio.c. */
	if (resolve_cached_audio_target(audio_output, &target) == 0)
		ret = rtp_packetizer_send_packet(rtp_state, send_audio_rtp,
			&target, data, len, NULL, 0, 0);
	if (ret != 0)
		rtp_state->seq++;
	rtp_state->timestamp += frame_ticks;
	return ret;
}

void star6e_audio_output_teardown(Star6eAudioOutput *audio_output)
{
	if (!audio_output)
		return;

	if (audio_output->socket_handle >= 0 &&
	    audio_output->port_override != 0) {
		close(audio_output->socket_handle);
	}
	star6e_audio_output_reset(audio_output);
}
