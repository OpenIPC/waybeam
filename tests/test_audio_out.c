#include "audio_out.h"
#include "test_helpers.h"
#include "venc_api.h"

#include <string.h>
#include <unistd.h>

/* Fake SoC hooks: count what the neutral code asks the device to do. */
static int g_opens, g_closes, g_last_drain, g_open_fails, g_write_sleep_us;
static uint32_t g_rate, g_samples;
static int g_volume;

int audio_out_hw_open(void *hw_ctx, uint32_t sample_rate, int volume_pct)
{
	(void)hw_ctx;
	if (g_open_fails)
		return -1;
	g_rate = sample_rate;
	g_volume = volume_pct;
	__atomic_add_fetch(&g_opens, 1, __ATOMIC_RELEASE);
	return 0;
}

int audio_out_hw_write(void *hw_ctx, const int16_t *pcm, size_t samples)
{
	(void)hw_ctx;
	(void)pcm;
	if (g_write_sleep_us)
		usleep((useconds_t)g_write_sleep_us);
	__atomic_add_fetch(&g_samples, (uint32_t)samples, __ATOMIC_RELEASE);
	return 0;
}

void audio_out_hw_close(void *hw_ctx, int drain)
{
	(void)hw_ctx;
	g_last_drain = drain;
	__atomic_add_fetch(&g_closes, 1, __ATOMIC_RELEASE);
}

static int wait_closes(int want)
{
	int i;

	for (i = 0; i < 400; i++) {
		if (__atomic_load_n(&g_closes, __ATOMIC_ACQUIRE) >= want)
			return 1;
		usleep(5000);
	}
	return 0;
}

/* A WAV with an extra chunk before the data, as ffmpeg writes it. */
static FILE *make_wav(const char *path, uint16_t tag, uint16_t channels,
	uint32_t rate, uint16_t bits, uint32_t samples)
{
	uint8_t h[56] = "RIFF\0\0\0\0WAVEfmt \x10\0\0\0";
	uint32_t data = samples * channels * (bits / 8u), i;
	FILE *f = path ? fopen(path, "wb+") : tmpfile();

	if (!f)
		return NULL;
	h[20] = (uint8_t)tag; h[21] = (uint8_t)(tag >> 8);
	h[22] = (uint8_t)channels;
	h[24] = (uint8_t)rate; h[25] = (uint8_t)(rate >> 8);
	h[26] = (uint8_t)(rate >> 16);
	h[34] = (uint8_t)bits;
	memcpy(h + 36, "LIST\x03\0\0\0abc\0data", 16);
	h[52] = (uint8_t)data; h[53] = (uint8_t)(data >> 8);
	h[54] = (uint8_t)(data >> 16);
	fwrite(h, 1, sizeof(h), f);
	for (i = 0; i < data; i++)
		fputc(0, f);
	fflush(f);
	rewind(f);
	return f;
}

static const char *parse_made(uint16_t tag, uint16_t channels, uint32_t rate,
	uint16_t bits, uint32_t *out_rate, uint32_t *out_bytes)
{
	FILE *f = make_wav(NULL, tag, channels, rate, bits, 100);
	const char *err = f ? audio_out_wav_parse(f, out_rate, out_bytes) : "tmp";

	if (f)
		fclose(f);
	return err;
}

static int test_wav_parse(void)
{
	int failures = 0;
	uint32_t rate = 0, bytes = 0;
	FILE *f;

	CHECK("wav_good", parse_made(1, 1, 48000, 16, &rate, &bytes) == NULL);
	CHECK("wav_good_rate", rate == 48000);
	CHECK("wav_good_bytes", bytes == 200);
	CHECK("wav_16k", parse_made(1, 1, 16000, 16, &rate, &bytes) == NULL &&
		rate == 16000);
	CHECK("wav_stereo_refused", parse_made(1, 2, 48000, 16, &rate, &bytes));
	CHECK("wav_8bit_refused", parse_made(1, 1, 48000, 8, &rate, &bytes));
	CHECK("wav_compressed_refused",
		parse_made(85, 1, 48000, 16, &rate, &bytes));

	f = tmpfile();
	fputs("not a wav file at all", f);
	rewind(f);
	CHECK("wav_not_riff", audio_out_wav_parse(f, &rate, &bytes) != NULL);
	fclose(f);

	f = tmpfile();
	fwrite("RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x01\0", 1, 22, f);
	rewind(f);
	CHECK("wav_truncated", audio_out_wav_parse(f, &rate, &bytes) != NULL);
	fclose(f);

	/* The file is left at the first sample: 200 bytes remain. */
	f = make_wav(NULL, 1, 1, 48000, 16, 100);
	(void)audio_out_wav_parse(f, &rate, &bytes);
	{
		char rest[256];
		CHECK("wav_positioned", fread(rest, 1, sizeof(rest), f) == 200);
	}
	fclose(f);
	return failures;
}

static int test_tone_fill(void)
{
	int failures = 0;
	int16_t pcm[960];
	int i, peak = 0, tail = 0;

	audio_out_tone_fill(pcm, 960, 48000, 1000, 0, 1200);
	CHECK("tone_starts_silent", pcm[0] == 0);
	for (i = 240; i < 480; i++)
		if (pcm[i] > peak)
			peak = pcm[i];
	CHECK("tone_level", peak > 15000 && peak <= 16000);
	audio_out_tone_fill(pcm, 960, 48000, 1000, 960, 1200);
	for (i = 240; i < 960; i++)
		tail |= pcm[i];
	CHECK("tone_silent_after_end", tail == 0);
	CHECK("tone_fades_out", pcm[239] > -2000 && pcm[239] < 2000);
	return failures;
}

static int test_playback(void)
{
	int failures = 0;
	const char *wav = "/tmp/test_audio_out.wav";
	VencConfig cfg;
	AudioOut *out;
	FILE *f;

	venc_config_defaults(&cfg);
	CHECK("off_by_default", audio_out_start(&cfg, NULL) == NULL);
	cfg.audio.speaker = true;
	out = audio_out_start(&cfg, NULL);
	CHECK("starts", out != NULL);
	if (!out)
		return failures;

	CHECK("tone_accepted", audio_out_play(out, NULL, 1000, 100, 40) == NULL);
	CHECK("tone_closed", wait_closes(1));
	CHECK("tone_rate", g_rate == 48000);
	CHECK("tone_volume", g_volume == 40);
	CHECK("tone_samples", g_samples == 4800);
	CHECK("tone_drained", g_last_drain == 1);

	/* 800 samples at 16 kHz: three 20 ms chunks, the last one padded. */
	f = make_wav(wav, 1, 1, 16000, 16, 800);
	if (f)
		fclose(f);
	g_samples = 0;
	CHECK("file_accepted", audio_out_play(out, wav, 0, 0, 80) == NULL);
	CHECK("file_closed", wait_closes(2));
	CHECK("file_rate", g_rate == 16000);
	CHECK("file_samples", g_samples == 960);

	CHECK("refuses_missing_file",
		audio_out_play(out, "/nonexistent.wav", 0, 0, 80) != NULL);
	CHECK("refuses_low_tone", audio_out_play(out, NULL, 5, 100, 80) != NULL);
	CHECK("refuses_long_tone",
		audio_out_play(out, "", 1000, 600000, 80) != NULL);
	CHECK("refuses_volume", audio_out_play(out, NULL, 1000, 100, 200) != NULL);
	f = make_wav(wav, 1, 2, 48000, 16, 100);
	if (f)
		fclose(f);
	CHECK("refuses_stereo_file", audio_out_play(out, wav, 0, 0, 80) != NULL);
	unlink(wav);

	/* A new clip replaces a long one; stop cuts one off. */
	g_write_sleep_us = 2000;
	(void)audio_out_play(out, NULL, 440, 60000, 80);
	usleep(100000);
	(void)audio_out_play(out, NULL, 880, 100, 80);
	CHECK("replaced_clip_closed", wait_closes(3));
	CHECK("replaced_clip_not_drained", g_last_drain == 0 || g_closes > 3);
	CHECK("replacement_closed", wait_closes(4));
	CHECK("replacement_drained", g_last_drain == 1);
	(void)audio_out_play(out, NULL, 440, 60000, 80);
	usleep(100000);
	audio_out_cancel(out);
	CHECK("stopped_clip_closed", wait_closes(5));
	CHECK("stopped_clip_not_drained", g_last_drain == 0);
	g_write_sleep_us = 0;

	g_open_fails = 1;
	g_samples = 0;
	(void)audio_out_play(out, NULL, 440, 100, 80);
	usleep(150000);
	CHECK("open_failure_writes_nothing", g_samples == 0 && g_closes == 5);
	g_open_fails = 0;

	/* Stopping in the middle of a clip must not hang. */
	(void)audio_out_play(out, NULL, 440, 60000, 80);
	usleep(50000);
	audio_out_stop(out);
	CHECK("stop_mid_clip", g_closes == 6);
	audio_out_stop(NULL);
	return failures;
}

int test_audio_out(void)
{
	int failures = 0;

	CHECK("speaker_keys_cv610",
		venc_api_field_supported_for_backend("cv610", "audio.speakerGpio"));
	CHECK("speaker_keys_not_star6e",
		!venc_api_field_supported_for_backend("star6e", "audio.speaker"));
	CHECK("speaker_keys_not_maruko", !venc_api_field_supported_for_backend(
		"maruko", "audio.speaker_volume"));

	failures += test_wav_parse();
	failures += test_tone_fill();
	failures += test_playback();
	return failures;
}
