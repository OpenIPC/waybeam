#ifndef TEST_OGG_OPUS_H
#define TEST_OGG_OPUS_H

/* Opus fixtures shared by test_ogg_opus.c and test_audio_out.c.  The encoder
 * is the host's libopus, loaded with dlopen; without one the decode tests
 * report SKIP instead of failing. */

#include <stddef.h>
#include <stdint.h>

/* Encodes `packets` 20 ms packets of a 440 Hz tone at 48 kHz.  out[i] gets
 * packet i (up to 400 bytes), len[i] its length.  Returns 0, or -1 when the
 * host has no libopus. */
int test_opus_encode_tone(int channels, int packets, uint8_t (*out)[400],
	int *len);

/* Writes an Ogg Opus file of `packets` 20 ms packets with a 312-sample
 * pre-skip and a final granule that trims 288 more, so it decodes to exactly
 * packets * 960 - 600 samples.  Returns 0, or -1 without libopus. */
int test_ogg_opus_write_file(const char *path, int channels, int packets);

/* Fills in a mkstemp() template: a fresh file name per run, so two test runs
 * at once do not share it.  Returns 0, or -1. */
int test_temp_path(char *path);

#endif /* TEST_OGG_OPUS_H */
