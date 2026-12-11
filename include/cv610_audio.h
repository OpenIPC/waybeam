#ifndef CV610_AUDIO_H
#define CV610_AUDIO_H

#include "audio_ring.h"
#include "venc_config.h"

#include <stddef.h>
#include <stdint.h>

typedef struct Cv610AudioState Cv610AudioState;

/* Start the hardware-proven CV610 inner-codec -> AI -> AENC/Opus path.
 * The encoded Opus access units are wrapped with the shared RTP packetizer
 * and sent beside the configured video transport. */
Cv610AudioState *cv610_audio_start(const VencConfig *config,
	const VencOutputUri *video_output);

void cv610_audio_stop(Cv610AudioState *state);

void cv610_audio_get_stats(Cv610AudioState *state, uint64_t *frames,
	uint64_t *bytes, uint64_t *packets, uint64_t *drops);

/** Tee encoded Opus access units into `ring` for the TS recorder, or stop
 *  teeing when `ring` is NULL.  Safe to call from another thread while the
 *  capture thread runs; a NULL state is a no-op.  The caller owns the ring
 *  and must not destroy it before clearing the tee. */
void cv610_audio_set_record_ring(Cv610AudioState *state, AudioRing *ring);

/** Non-zero while the capture thread is alive; clears when it exits. */
int cv610_audio_is_running(Cv610AudioState *state);

/** Re-derive the audio destination from `video_output` and repoint the socket,
 *  for a live `outgoing.server` change.  Safe to call from the httpd thread
 *  while the capture thread runs: the transport fields are seqlock-protected
 *  and the capture thread snapshots them once per frame.
 *
 *  Returns 0 when there was nothing to do (no state, audio disabled, or
 *  `audio_port < 0`) as well as on success; -1 only when a destination was
 *  wanted and could not be programmed. */
int cv610_audio_apply_server(Cv610AudioState *state, const VencConfig *config,
	const VencOutputUri *video_output);

/** Set the inner codec's I2S1 sample rate to 48 kHz.  acodec.ko powers the
 *  codec up in a kernel thread after insmod, and until it finishes the ioctl
 *  fails with EPERM; this tries 20 times, 100 ms apart (1.9 s).  Any other
 *  error fails at once.  Blocks, so call it from a worker thread.  Returns 0
 *  or -1 (error printed). */
int cv610_acodec_set_rate_48k(int acodec_fd);

/** The CV610 AENC Opus adapter prefixes each packet with a BE32 length and
 *  the 4-byte final range (the opus_demo layout); RTP and the TS recorder
 *  need the bare packet.  Returns 8 when that prefix is present (length
 *  field == len - 8), else 0. */
static inline size_t cv610_opus_packet_offset(const uint8_t *data, size_t len)
{
	if (len <= 8)
		return 0;
	return ((uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 |
		(uint32_t)data[2] << 8 | data[3]) == len - 8 ? 8 : 0;
}

#endif /* CV610_AUDIO_H */
