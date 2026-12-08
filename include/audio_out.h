#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H

/* Speaker playback: WAV clips and tones, triggered over HTTP.
 *
 * src/audio_out.c is SoC-neutral (WAV reader, tone generator, playback thread,
 * amplifier pin, routes).  The SDK lives behind the three audio_out_hw_*()
 * hooks below, implemented once per SoC in src/<soc>_audio_out.c and resolved
 * at link time -- the same arrangement as venc_jpeg_backend_*().
 *
 * Routes (all GET), registered by audio_out_start():
 *   /api/v1/audio/play?file=<path>[&volume=0..100]   mono 16-bit PCM WAV
 *   /api/v1/audio/play?tone=<hz>[&ms=<n>][&volume=]  sine tone
 *   /api/v1/audio/stop
 *   /api/v1/audio/playback                           state
 * One clip at a time: a new play request replaces the current clip. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "venc_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AudioOut AudioOut;

/* Starts the playback thread and registers the routes.  Call before
 * venc_httpd_start().  hw_ctx is handed to the hooks untouched; what it means
 * is the SoC file's business.  Returns NULL when audio.speaker is false or on
 * error. */
AudioOut *audio_out_start(const VencConfig *config, void *hw_ctx);

/* Cuts the current clip, joins the thread and parks the amplifier pin.  Call
 * after venc_httpd_pause(): the routes dereference the state.  NULL is a no-op. */
void audio_out_stop(AudioOut *out);

/* What the play and stop routes call; usable from other code too.  Give a file
 * path, or NULL/"" with a tone.  A new clip replaces the current one.  Returns
 * NULL once the clip is handed to the playback thread, else a static message
 * (bad file, bad range).  Neither call blocks on the audio. */
const char *audio_out_play(AudioOut *out, const char *file, uint32_t tone_hz,
	uint32_t tone_ms, int volume);
void audio_out_cancel(AudioOut *out);

/* ── Per-SoC hooks ───────────────────────────────────────────────────── */

/* All PCM is mono, 16-bit, native endian.  The hooks are only ever called from
 * the one playback thread, in open -> write* -> close order. */

/* Opens the output device.  volume_pct is 0..100.  Returns 0, or -1 when the
 * device cannot be opened or does not take this sample rate. */
int audio_out_hw_open(void *hw_ctx, uint32_t sample_rate, int volume_pct);

/* Queues one chunk; samples is always sample_rate / 50 (20 ms).  Blocks until
 * the device has room.  Returns 0 on success, -1 on error. */
int audio_out_hw_write(void *hw_ctx, const int16_t *pcm, size_t samples);

/* Closes the device.  drain=1 waits for the queued audio to play out first;
 * drain=0 drops it (stop, or a clip being replaced). */
void audio_out_hw_close(void *hw_ctx, int drain);

/* ── Exposed for the unit tests ──────────────────────────────────────── */

/* Reads a WAV header and leaves f at the first sample.  Accepts mono 16-bit
 * PCM only.  data_bytes is 0 when the header does not give a usable length
 * (play to end of file).  Returns NULL on success, else a static message. */
const char *audio_out_wav_parse(FILE *f, uint32_t *sample_rate,
	uint32_t *data_bytes);

/* Fills one tone chunk starting at sample `pos` of `total`, with a short fade
 * at both ends so the tone does not click. */
void audio_out_tone_fill(int16_t *pcm, size_t samples, uint32_t sample_rate,
	uint32_t hz, uint32_t pos, uint32_t total);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_OUT_H */
