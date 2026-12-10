/* Opus decoder for speaker playback.  See include/audio_opus_dec.h. */

#include "audio_opus_dec.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#define OPUS_MAX_FRAME       5760u   /* 120 ms at 48 kHz, the longest packet */
#define OPUS_SET_GAIN_REQUEST 4034
/* Room for one longest packet, plus up to 120 ms kept between pulls.  A live
 * stream that arrives faster than the device plays loses its oldest samples
 * here instead of drifting later and later. */
#define OPUS_BUF_SAMPLES     (2u * OPUS_MAX_FRAME)

typedef void *(*OpusCreateFn)(int32_t rate, int channels, int *error);
typedef int (*OpusDecodeFn)(void *dec, const uint8_t *data, int32_t len,
	int16_t *pcm, int frame_size, int decode_fec);
typedef void (*OpusDestroyFn)(void *dec);
typedef int (*OpusCtlFn)(void *dec, int request, ...);

struct AudioOpusDec {
	void *lib;
	void *dec;
	OpusDecodeFn decode;
	OpusDestroyFn destroy;
	int64_t decoded;         /* samples out of the decoder, the Ogg granule */
	uint32_t pre_skip;
	int last_frame;          /* length of the last packet, for concealment */
	size_t head, tail;       /* buffered samples are buf[head..tail) */
	int16_t buf[OPUS_BUF_SAMPLES];
};

AudioOpusDec *audio_opus_dec_open(int16_t gain_q8, uint32_t pre_skip,
	const char **err)
{
	AudioOpusDec *d = calloc(1, sizeof(*d));
	OpusCreateFn create;
	OpusCtlFn ctl;
	int rc = -1;

	if (!d) {
		*err = "out of memory";
		return NULL;
	}
	/* The firmware's libopus has no SONAME; a distribution's is .so.0. */
	d->lib = dlopen("libopus.so", RTLD_NOW);
	if (!d->lib)
		d->lib = dlopen("libopus.so.0", RTLD_NOW);
	if (!d->lib) {
		*err = "libopus is not available";
		free(d);
		return NULL;
	}
	create = (OpusCreateFn)(uintptr_t)dlsym(d->lib, "opus_decoder_create");
	ctl = (OpusCtlFn)(uintptr_t)dlsym(d->lib, "opus_decoder_ctl");
	d->decode = (OpusDecodeFn)(uintptr_t)dlsym(d->lib, "opus_decode");
	d->destroy = (OpusDestroyFn)(uintptr_t)dlsym(d->lib,
		"opus_decoder_destroy");
	if (create && ctl && d->decode && d->destroy)
		d->dec = create((int32_t)AUDIO_OPUS_DEC_RATE, 1, &rc);
	if (!d->dec || rc != 0) {
		*err = "libopus has no usable decoder";
		audio_opus_dec_close(d);
		return NULL;
	}
	if (gain_q8)
		(void)ctl(d->dec, OPUS_SET_GAIN_REQUEST, (int32_t)gain_q8);
	d->pre_skip = pre_skip;
	d->last_frame = (int)(AUDIO_OPUS_DEC_RATE / 50u);
	return d;
}

size_t audio_opus_dec_push(AudioOpusDec *d, const uint8_t *data, size_t len,
	int fec, int64_t end_granule)
{
	int64_t first = d->decoded;
	size_t keep = d->tail - d->head, skip = 0;
	int n;

	if (data && len == 0)    /* an empty packet carries nothing */
		return 0;

	if (keep > OPUS_BUF_SAMPLES - OPUS_MAX_FRAME) {
		d->head += keep - (OPUS_BUF_SAMPLES - OPUS_MAX_FRAME);
		keep = OPUS_BUF_SAMPLES - OPUS_MAX_FRAME;
	}
	/* Compact only when the longest packet would not fit after the tail. */
	if (d->tail + OPUS_MAX_FRAME > OPUS_BUF_SAMPLES) {
		memmove(d->buf, d->buf + d->head, keep * sizeof(d->buf[0]));
		d->head = 0;
		d->tail = keep;
	}
	/* A lost packet, concealed or rebuilt, is as long as the last one. */
	n = d->decode(d->dec, data, data ? (int32_t)len : 0, d->buf + d->tail,
		data && !fec ? (int)OPUS_MAX_FRAME : d->last_frame, fec);
	if (n <= 0)
		return 0;
	if (data && !fec)
		d->last_frame = n;
	d->decoded += n;
	if (end_granule >= 0 && d->decoded > end_granule) {
		int64_t over = d->decoded - end_granule;

		n = over >= n ? 0 : n - (int)over;
	}
	if (first < (int64_t)d->pre_skip)
		skip = (size_t)((int64_t)d->pre_skip - first);
	if (skip >= (size_t)n)
		return 0;
	if (skip)
		memmove(d->buf + d->tail, d->buf + d->tail + skip,
			((size_t)n - skip) * sizeof(d->buf[0]));
	d->tail += (size_t)n - skip;
	return (size_t)n - skip;
}

size_t audio_opus_dec_pull(AudioOpusDec *d, int16_t *pcm, size_t samples)
{
	size_t n = d->tail - d->head;

	if (n > samples)
		n = samples;
	memcpy(pcm, d->buf + d->head, n * sizeof(pcm[0]));
	d->head += n;
	return n;
}

size_t audio_opus_dec_buffered(const AudioOpusDec *d)
{
	return d->tail - d->head;
}

void audio_opus_dec_close(AudioOpusDec *d)
{
	if (!d)
		return;
	if (d->dec)
		d->destroy(d->dec);
	if (d->lib)
		dlclose(d->lib);
	free(d);
}
