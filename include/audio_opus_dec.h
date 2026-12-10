#ifndef AUDIO_OPUS_DEC_H
#define AUDIO_OPUS_DEC_H

/* Opus decoder for speaker playback: mono 48 kHz out, whatever the stream
 * carries, with a sample buffer between packets of any length (2.5..120 ms)
 * and the fixed 20 ms chunks the output device takes.  libopus is loaded with
 * dlopen, as audio_codec.c does for the encoder, so the code stays
 * SoC-neutral and a firmware without libopus only loses Opus playback. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_OPUS_DEC_RATE 48000u

typedef struct AudioOpusDec AudioOpusDec;

/* gain_q8 is the Ogg header's output gain (dB, Q7.8), pre_skip the samples to
 * drop at the start; both 0 for RTP.  Returns NULL and sets *err when libopus
 * is missing or the decoder cannot be made. */
AudioOpusDec *audio_opus_dec_open(int16_t gain_q8, uint32_t pre_skip,
	const char **err);

/* Decodes one packet onto the end of the buffer.  data NULL conceals one lost
 * packet of the last packet's length; fec 1 instead rebuilds the packet lost
 * just before `data` from the forward error correction data carries (libopus
 * falls back to concealment when it carries none).  end_granule >= 0 drops
 * what lies past that sample of the stream (Ogg end trimming).  When the
 * buffer is full the oldest samples go, which caps the delay a live stream
 * can build up.  An empty packet, or one the decoder rejects, adds nothing.
 * Returns the number of samples added. */
size_t audio_opus_dec_push(AudioOpusDec *d, const uint8_t *data, size_t len,
	int fec, int64_t end_granule);

/* Takes up to `samples` from the front of the buffer; returns how many. */
size_t audio_opus_dec_pull(AudioOpusDec *d, int16_t *pcm, size_t samples);

/* Samples waiting in the buffer. */
size_t audio_opus_dec_buffered(const AudioOpusDec *d);

/* NULL is a no-op. */
void audio_opus_dec_close(AudioOpusDec *d);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_OPUS_DEC_H */
