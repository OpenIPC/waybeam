#ifndef OGG_OPUS_H
#define OGG_OPUS_H

/* Ogg Opus demuxer (RFC 7845): reads the Opus packets of the first logical
 * stream in an Ogg file, one at a time, without loading the file.  No libopus
 * here; decoding is audio_opus_dec.c's job.  The page CRC is not checked: a
 * damaged packet is the decoder's to reject. */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OggOpus OggOpus;

typedef struct {
	uint8_t channels;
	uint16_t pre_skip;      /* 48 kHz samples to drop at the start */
	int16_t gain_q8;        /* output gain, dB in Q7.8 */
} OggOpusHead;

/* Reads the OpusHead and OpusTags packets from f, which must be at the start
 * of the file and stays the caller's.  Mapping family 0 (mono or stereo)
 * only.  Returns NULL and sets *out, else a static message. */
const char *ogg_opus_open(FILE *f, OggOpus **out, OggOpusHead *head);

/* Next audio packet; *data stays valid until the next call.  *end_granule is
 * the stream's last sample (48 kHz, counting the pre-skip) once the final
 * page has been reached, else -1.  An empty packet comes back with *len 0.
 * Returns 1, 0 at the end of the stream, or -1 when the file is damaged. */
int ogg_opus_next(OggOpus *o, const uint8_t **data, size_t *len,
	int64_t *end_granule);

/* Frees the demuxer; does not close the file.  NULL is a no-op. */
void ogg_opus_close(OggOpus *o);

#ifdef __cplusplus
}
#endif

#endif /* OGG_OPUS_H */
