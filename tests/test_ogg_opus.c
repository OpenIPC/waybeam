#include "ogg_opus.h"

#include "audio_opus_dec.h"
#include "test_helpers.h"
#include "test_ogg_opus.h"

#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ── Fixtures ────────────────────────────────────────────────────────── */

#define TEST_SERIAL 0x1234u

static void put_le(uint8_t *p, uint64_t v, int bytes)
{
	int i;

	for (i = 0; i < bytes; i++)
		p[i] = (uint8_t)(v >> (8 * i));
}

/* One page; the CRC is left 0, which the demuxer does not check. */
static void put_page(FILE *f, uint32_t serial, uint8_t flags, int64_t granule,
	const uint8_t *lacing, int nsegs, const uint8_t *body, size_t body_len)
{
	static uint32_t seq;
	uint8_t h[27] = "OggS";

	h[5] = flags;
	put_le(h + 6, (uint64_t)granule, 8);
	put_le(h + 14, serial, 4);
	put_le(h + 18, seq++, 4);
	h[26] = (uint8_t)nsegs;
	fwrite(h, 1, sizeof(h), f);
	fwrite(lacing, 1, (size_t)nsegs, f);
	fwrite(body, 1, body_len, f);
}

/* One page holding whole packets. */
static void put_packets(FILE *f, uint32_t serial, uint8_t flags,
	int64_t granule, const uint8_t *const *pkts, const int *lens, int n)
{
	static uint8_t body[65025];
	uint8_t lacing[255];
	size_t used = 0;
	int i, k = 0;

	for (i = 0; i < n; i++) {
		int l = lens[i];

		memcpy(body + used, pkts[i], (size_t)l);
		used += (size_t)l;
		for (; l >= 255; l -= 255)
			lacing[k++] = 255;
		lacing[k++] = (uint8_t)l;
	}
	put_page(f, serial, flags, granule, lacing, k, body, used);
}

static void put_one(FILE *f, uint32_t serial, uint8_t flags, int64_t granule,
	const uint8_t *pkt, int len)
{
	put_packets(f, serial, flags, granule, &pkt, &len, 1);
}

/* OpusHead + OpusTags, each on its own page as RFC 7845 asks.  tags_len pads
 * the tags packet, to make one larger than the demuxer's buffer. */
static void put_headers(FILE *f, int channels, int family, int tags_len)
{
	uint8_t head[19] = "OpusHead";
	uint8_t *tags = calloc(1, (size_t)tags_len);

	head[8] = 1;
	head[9] = (uint8_t)channels;
	put_le(head + 10, 312, 2);
	put_le(head + 12, 48000, 4);
	put_le(head + 16, 0x0100, 2);       /* +1 dB */
	head[18] = (uint8_t)family;
	memcpy(tags, "OpusTags", 8);
	put_one(f, TEST_SERIAL, 0x02, 0, head, sizeof(head));
	put_one(f, TEST_SERIAL, 0, 0, tags, tags_len);
	free(tags);
}

typedef void *(*EncCreateFn)(int32_t, int, int, int *);
typedef int32_t (*EncodeFn)(void *, const int16_t *, int, uint8_t *, int32_t);
typedef void (*EncDestroyFn)(void *);

int test_opus_encode_tone(int channels, int packets, uint8_t (*out)[400],
	int *len)
{
	void *lib = dlopen("libopus.so.0", RTLD_NOW);
	EncCreateFn create;
	EncodeFn encode;
	EncDestroyFn destroy;
	int16_t pcm[960 * 2];
	void *enc = NULL;
	int err = -1, i, j, c;

	if (!lib)
		lib = dlopen("libopus.so", RTLD_NOW);
	if (!lib)
		return -1;
	create = (EncCreateFn)(uintptr_t)dlsym(lib, "opus_encoder_create");
	encode = (EncodeFn)(uintptr_t)dlsym(lib, "opus_encode");
	destroy = (EncDestroyFn)(uintptr_t)dlsym(lib, "opus_encoder_destroy");
	if (create && encode && destroy)
		enc = create(48000, channels, 2049, &err);
	if (!enc || err != 0) {
		dlclose(lib);
		return -1;
	}
	for (i = 0; i < packets; i++) {
		for (j = 0; j < 960; j++)
			for (c = 0; c < channels; c++)
				pcm[j * channels + c] = (int16_t)(8000.0 *
					sin(2.0 * M_PI * 440.0 * (i * 960 + j) / 48000.0));
		len[i] = encode(enc, pcm, 960, out[i], 400);
	}
	destroy(enc);
	dlclose(lib);
	return 0;
}

int test_ogg_opus_write_file(const char *path, int channels, int packets)
{
	uint8_t (*pkt)[400] = calloc((size_t)packets, sizeof(*pkt));
	int *len = calloc((size_t)packets, sizeof(*len));
	FILE *f = NULL;
	int i, rc = -1;

	if (pkt && len && test_opus_encode_tone(channels, packets, pkt, len) == 0)
		f = fopen(path, "wb");
	if (f) {
		put_headers(f, channels, 0, 16);
		/* Ten packets a page.  The last page ends the stream with a
		 * granule 288 short of what was coded, so the decoder output is
		 * packets * 960 - 312 (pre-skip) - 288 (end trim). */
		for (i = 0; i < packets; i += 10) {
			const uint8_t *p[10];
			int n = packets - i < 10 ? packets - i : 10, k;
			int last = i + n == packets;

			for (k = 0; k < n; k++)
				p[k] = pkt[i + k];
			put_packets(f, TEST_SERIAL, last ? 0x04 : 0,
				last ? (int64_t)packets * 960 - 288 :
					(int64_t)(i + n) * 960,
				p, len + i, n);
		}
		fclose(f);
		rc = 0;
	}
	free(pkt);
	free(len);
	return rc;
}

/* ── Demuxer ─────────────────────────────────────────────────────────── */

static const char *open_err(FILE *f, OggOpusHead *head)
{
	OggOpus *o = NULL;
	const char *err;

	rewind(f);
	err = ogg_opus_open(f, &o, head);
	ogg_opus_close(o);
	return err;
}

static int test_demux(void)
{
	int failures = 0;
	OggOpusHead head = { 0 };
	OggOpus *o = NULL;
	uint8_t big[600], lacing[2] = { 255, 255 }, tail_lace = 90;
	const uint8_t *data;
	size_t len;
	int64_t end;
	FILE *f;
	int i;

	f = tmpfile();
	fputs("RIFF....WAVE", f);
	CHECK("ogg_not_ogg", open_err(f, &head) != NULL);
	fclose(f);

	f = tmpfile();
	put_one(f, TEST_SERIAL, 0x02, 0, (const uint8_t *)"OpusHeaX0123456789ab",
		19);
	CHECK("ogg_no_opushead", open_err(f, &head) != NULL);
	fclose(f);

	f = tmpfile();
	put_headers(f, 6, 1, 16);
	CHECK("ogg_surround_refused", open_err(f, &head) != NULL);
	fclose(f);

	/* A full stream: tags larger than the packet buffer, a page from a
	 * second logical stream, a packet spanning two pages, a final page. */
	f = tmpfile();
	put_headers(f, 1, 0, 20000);
	put_one(f, TEST_SERIAL, 0, 960, (const uint8_t *)"\x01\x02\x03", 3);
	put_one(f, 0x9999u, 0x02, 0, (const uint8_t *)"other", 5);
	for (i = 0; i < (int)sizeof(big); i++)
		big[i] = (uint8_t)i;
	put_page(f, TEST_SERIAL, 0, -1, lacing, 2, big, 510);
	put_page(f, TEST_SERIAL, 0x01 | 0x04, 2000, &tail_lace, 1, big + 510, 90);
	rewind(f);
	CHECK("ogg_open", ogg_opus_open(f, &o, &head) == NULL && o);
	if (!o) {
		fclose(f);
		return failures;
	}
	CHECK("ogg_head_fields", head.channels == 1 && head.pre_skip == 312 &&
		head.gain_q8 == 0x0100);
	CHECK("ogg_first_packet", ogg_opus_next(o, &data, &len, &end) == 1 &&
		len == 3 && data[2] == 3 && end == -1);
	CHECK("ogg_spanning_packet", ogg_opus_next(o, &data, &len, &end) == 1 &&
		len == sizeof(big) && memcmp(data, big, sizeof(big)) == 0);
	CHECK("ogg_end_granule", end == 2000);
	CHECK("ogg_end", ogg_opus_next(o, &data, &len, &end) == 0);
	ogg_opus_close(o);
	fclose(f);

	/* Cut off in the middle of a page. */
	f = tmpfile();
	put_headers(f, 1, 0, 16);
	put_page(f, TEST_SERIAL, 0, -1, lacing, 2, big, 100);
	rewind(f);
	CHECK("ogg_truncated_open", ogg_opus_open(f, &o, &head) == NULL);
	CHECK("ogg_truncated", o && ogg_opus_next(o, &data, &len, &end) == -1);
	ogg_opus_close(o);
	fclose(f);
	return failures;
}

/* ── Decoder ─────────────────────────────────────────────────────────── */

static int decode_file(const char *path, long *samples, double *rms)
{
	OggOpusHead head;
	OggOpus *o = NULL;
	AudioOpusDec *d = NULL;
	const char *err = NULL;
	const uint8_t *data;
	int16_t pcm[960];
	double sum = 0;
	size_t len, n, i;
	int64_t end;
	FILE *f = fopen(path, "rb");

	*samples = 0;
	if (!f || ogg_opus_open(f, &o, &head) ||
		!(d = audio_opus_dec_open(head.gain_q8, head.pre_skip, &err))) {
		ogg_opus_close(o);
		if (f)
			fclose(f);
		return -1;
	}
	while (ogg_opus_next(o, &data, &len, &end) == 1) {
		audio_opus_dec_push(d, data, len, 0, end);
		while ((n = audio_opus_dec_pull(d, pcm, 960)) > 0) {
			for (i = 0; i < n; i++)
				sum += (double)pcm[i] * pcm[i];
			*samples += (long)n;
		}
	}
	*rms = *samples ? sqrt(sum / (double)*samples) : 0;
	audio_opus_dec_close(d);
	ogg_opus_close(o);
	fclose(f);
	return 0;
}

/* A fresh file name per run, so two test runs at once do not share it. */
static int temp_path(char *path)
{
	int fd = mkstemp(path);

	if (fd < 0)
		return -1;
	close(fd);
	return 0;
}

static int test_decode(void)
{
	int failures = 0;
	char path[] = "/tmp/test_ogg_opus.XXXXXX";
	uint8_t pkt[20][400];
	int len[20], i;
	AudioOpusDec *d;
	const char *err = NULL;
	long samples = 0;
	double rms = 0;

	if (temp_path(path) != 0 || test_ogg_opus_write_file(path, 1, 50) != 0) {
		unlink(path);
		printf("  SKIP  opus decode tests: no libopus on this host\n");
		return 0;
	}
	CHECK("opus_mono_decodes", decode_file(path, &samples, &rms) == 0);
	CHECK("opus_mono_trimmed_length", samples == 48000 - 600);
	CHECK("opus_mono_has_signal", rms > 3000 && rms < 9000);
	CHECK("opus_stereo_file", test_ogg_opus_write_file(path, 2, 50) == 0);
	CHECK("opus_stereo_to_mono", decode_file(path, &samples, &rms) == 0 &&
		samples == 48000 - 600 && rms > 3000);
	unlink(path);

	d = audio_opus_dec_open(0, 0, &err);
	CHECK("opus_dec_opens", d != NULL);
	if (!d)
		return failures;
	(void)test_opus_encode_tone(1, 20, pkt, len);
	audio_opus_dec_push(d, pkt[0], (size_t)len[0], 0, -1);
	CHECK("opus_one_packet", audio_opus_dec_buffered(d) == 960);
	audio_opus_dec_push(d, NULL, 0, 0, -1);
	CHECK("opus_conceal_one", audio_opus_dec_buffered(d) == 1920);
	audio_opus_dec_push(d, (const uint8_t *)"\xff\xff\xff", 3, 0, -1);
	CHECK("opus_bad_packet_adds_nothing", audio_opus_dec_buffered(d) == 1920);
	/* Never pulled: the buffer keeps the newest 120 ms plus one packet. */
	for (i = 1; i < 20; i++)
		audio_opus_dec_push(d, pkt[i], (size_t)len[i], 0, -1);
	CHECK("opus_delay_capped", audio_opus_dec_buffered(d) <= 5760 + 960);
	audio_opus_dec_close(d);
	audio_opus_dec_close(NULL);
	return failures;
}

int test_ogg_opus(void)
{
	int failures = 0;

	failures += test_demux();
	failures += test_decode();
	return failures;
}
