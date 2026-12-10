#include "audio_out.h"
#include "test_helpers.h"
#include "test_ogg_opus.h"
#include "timing.h"
#include "venc_api.h"

#include <arpa/inet.h>
#include <math.h>
#include <stdlib.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Fake SoC hooks: count what the neutral code asks the device to do. */
static int g_opens, g_closes, g_last_drain, g_open_fails, g_write_sleep_us;
static int g_open_attempts;
static uint32_t g_rate, g_samples;
static int g_volume;
/* Longest time between two writes while g_gap_track is set, in us. */
static int g_gap_track;
static uint64_t g_last_write_us, g_max_gap_us;
/* While g_queue_model is set, writes block like CV610's 8-frame (160 ms at
 * 48 kHz) queue: a write waits until the queue has room for its chunk. */
static int g_queue_model;
static uint64_t g_dev_until_us;
/* The fakes run on the playback thread; the checks read them here. */
#define LOAD(v)     __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
#define STORE(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELEASE)

int audio_out_hw_open(void *hw_ctx, uint32_t sample_rate, int volume_pct)
{
	(void)hw_ctx;
	__atomic_add_fetch(&g_open_attempts, 1, __ATOMIC_RELEASE);
	if (LOAD(g_open_fails))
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
	if (LOAD(g_queue_model)) {
		uint64_t now = wb_monotonic_us();
		uint64_t until = LOAD(g_dev_until_us);
		uint64_t len = (uint64_t)samples * 1000000u / 48000u;

		if (until < now)
			until = now;
		if (until + len > now + 160000u)
			usleep((useconds_t)(until + len - now - 160000u));
		STORE(g_dev_until_us, until + len);
	}
	if (__atomic_load_n(&g_gap_track, __ATOMIC_ACQUIRE)) {
		uint64_t now = wb_monotonic_us();

		uint64_t last = LOAD(g_last_write_us);

		if (last && now - last > LOAD(g_max_gap_us))
			STORE(g_max_gap_us, now - last);
		STORE(g_last_write_us, now);
	}
	__atomic_add_fetch(&g_samples, (uint32_t)samples, __ATOMIC_RELEASE);
	return 0;
}

void audio_out_hw_close(void *hw_ctx, int drain)
{
	(void)hw_ctx;
	STORE(g_last_drain, drain);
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

	/* 55 s into a 60 s tone the samples must still be the sine: a float
	 * angle of step * pos had drifted by hundreds of LSB here. */
	{
		const uint32_t pos = 55u * 48000u;
		int worst = 0;

		audio_out_tone_fill(pcm, 960, 48000, 1000, pos, 60u * 48000u);
		for (i = 0; i < 960; i++) {
			double want = 16000.0 * sin(2.0 * M_PI * 1000.0 *
				(double)(pos + (uint32_t)i) / 48000.0);
			int diff = abs(pcm[i] - (int)want);

			if (diff > worst)
				worst = diff;
		}
		CHECK("tone_phase_exact_late", worst <= 2);
	}
	return failures;
}

static int test_wav_huge_chunk(void)
{
	int failures = 0;
	uint32_t rate, bytes;
	FILE *f = tmpfile();

	/* A chunk claiming 4 GiB - 16: as a 32-bit long that was a seek back
	 * onto the same header, forever. */
	fwrite("RIFF\0\0\0\0WAVEJUNK\xf0\xff\xff\xff", 1, 20, f);
	rewind(f);
	CHECK("wav_huge_chunk_refused", audio_out_wav_parse(f, &rate, &bytes));
	fclose(f);
	return failures;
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

static int test_playback(void)
{
	int failures = 0;
	char wav[] = "/tmp/test_audio_out.XXXXXX";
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
	CHECK("wav_temp_path", temp_path(wav) == 0);

	CHECK("tone_accepted", audio_out_play(out, NULL, 1000, 100, 40) == NULL);
	CHECK("tone_closed", wait_closes(1));
	CHECK("tone_rate", g_rate == 48000);
	CHECK("tone_volume", g_volume == 40);
	CHECK("tone_samples", LOAD(g_samples) == 4800);
	CHECK("tone_drained", LOAD(g_last_drain) == 1);

	/* 800 samples at 16 kHz: three 20 ms chunks, the last one padded. */
	f = make_wav(wav, 1, 1, 16000, 16, 800);
	if (f)
		fclose(f);
	STORE(g_samples, 0u);
	CHECK("file_accepted", audio_out_play(out, wav, 0, 0, 80) == NULL);
	CHECK("file_closed", wait_closes(2));
	CHECK("file_rate", g_rate == 16000);
	CHECK("file_samples", LOAD(g_samples) == 960);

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
	/* A FIFO would block the HTTP handler in open() or read(). */
	CHECK("fifo_made", mkfifo(wav, 0600) == 0);
	CHECK("refuses_fifo", audio_out_play(out, wav, 0, 0, 80) != NULL);
	unlink(wav);

	/* A new clip replaces a long one; stop cuts one off. */
	g_write_sleep_us = 2000;
	(void)audio_out_play(out, NULL, 440, 60000, 80);
	usleep(100000);
	(void)audio_out_play(out, NULL, 880, 100, 80);
	CHECK("replaced_clip_closed", wait_closes(3));
	CHECK("replaced_clip_not_drained", LOAD(g_last_drain) == 0 || LOAD(g_closes) > 3);
	CHECK("replacement_closed", wait_closes(4));
	CHECK("replacement_drained", LOAD(g_last_drain) == 1);
	(void)audio_out_play(out, NULL, 440, 60000, 80);
	usleep(100000);
	audio_out_cancel(out);
	CHECK("stopped_clip_closed", wait_closes(5));
	CHECK("stopped_clip_not_drained", LOAD(g_last_drain) == 0);
	g_write_sleep_us = 0;

	STORE(g_open_fails, 1);
	STORE(g_samples, 0u);
	(void)audio_out_play(out, NULL, 440, 100, 80);
	usleep(150000);
	CHECK("open_failure_writes_nothing", LOAD(g_samples) == 0 && LOAD(g_closes) == 5);
	STORE(g_open_fails, 0);

	/* Stopping in the middle of a clip must not hang.  Wait until the
	 * thread has the clip, or quit would drop it unplayed. */
	{
		int opened = __atomic_load_n(&g_opens, __ATOMIC_ACQUIRE);

		(void)audio_out_play(out, NULL, 440, 60000, 80);
		for (int k = 0; k < 400 &&
			__atomic_load_n(&g_opens, __ATOMIC_ACQUIRE) == opened; k++)
			usleep(5000);
	}
	usleep(50000);
	audio_out_stop(out);
	CHECK("stop_mid_clip", LOAD(g_closes) == 6);
	audio_out_stop(NULL);
	return failures;
}

static int test_opus_file(void)
{
	int failures = 0;
	char path[] = "/tmp/test_audio_out.XXXXXX";
	int closes = __atomic_load_n(&g_closes, __ATOMIC_ACQUIRE);
	VencConfig cfg;
	AudioOut *out;

	if (temp_path(path) != 0 || test_ogg_opus_write_file(path, 1, 50) != 0) {
		unlink(path);
		printf("  SKIP  opus playback: no libopus on this host\n");
		return 0;
	}
	venc_config_defaults(&cfg);
	cfg.audio.speaker = true;
	out = audio_out_start(&cfg, NULL);
	CHECK("opus_starts", out != NULL);
	if (!out)
		return failures;
	STORE(g_samples, 0u);
	CHECK("opus_file_accepted", audio_out_play(out, path, 0, 0, 70) == NULL);
	CHECK("opus_file_closed", wait_closes(closes + 1));
	CHECK("opus_file_rate", g_rate == 48000);
	/* 47400 samples: 50 chunks, the last padded. */
	CHECK("opus_file_samples", LOAD(g_samples) == 48000);
	CHECK("opus_file_drained", LOAD(g_last_drain) == 1);
	audio_out_stop(out);
	unlink(path);
	return failures;
}

/* A free port per run, so two test runs at once do not share a socket. */
static uint16_t g_stream_port;

static uint16_t free_udp_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET,
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t alen = sizeof(a);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	uint16_t port = 0;

	if (fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
		getsockname(fd, (struct sockaddr *)&a, &alen) == 0)
		port = ntohs(a.sin_port);
	if (fd >= 0)
		close(fd);
	return port;
}

static uint32_t g_rtp_ssrc = 0x11111111u;
static uint16_t g_rtp_seq_base;
static unsigned g_rtp_interval_us = 20000u;

/* Sends packets [from, to) of pkt as an RTP stream, g_rtp_interval_us
 * (20 ms) apart, from SSRC
 * g_rtp_ssrc with sequence numbers g_rtp_seq_base + i.  Packets
 * [skip, skip + nskip) are not sent (skip -1: none). */
static void send_rtp(int fd, uint8_t (*pkt)[400], const int *len, int from,
	int to, int skip, int nskip)
{
	struct sockaddr_in to_addr = { .sin_family = AF_INET,
		.sin_port = htons(g_stream_port),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	uint8_t buf[412];
	int i;

	for (i = from; i < to; i++) {
		if (skip < 0 || i < skip || i >= skip + nskip) {
			memset(buf, 0, 12);
			buf[0] = 0x80;
			buf[1] = 96;
			buf[2] = (uint8_t)((g_rtp_seq_base + i) >> 8);
			buf[3] = (uint8_t)(g_rtp_seq_base + i);
			buf[8] = (uint8_t)(g_rtp_ssrc >> 24);
			buf[9] = (uint8_t)(g_rtp_ssrc >> 16);
			buf[10] = (uint8_t)(g_rtp_ssrc >> 8);
			buf[11] = (uint8_t)g_rtp_ssrc;
			memcpy(buf + 12, pkt[i % 50], (size_t)len[i % 50]);
			(void)sendto(fd, buf, 12u + (size_t)len[i % 50], 0,
				(struct sockaddr *)&to_addr, sizeof(to_addr));
		}
		usleep(g_rtp_interval_us);
	}
}

static int wait_opens(int want)
{
	int i;

	for (i = 0; i < 400; i++) {
		if (__atomic_load_n(&g_opens, __ATOMIC_ACQUIRE) >= want)
			return 1;
		usleep(5000);
	}
	return 0;
}

static int test_stream(void)
{
	int failures = 0;
	uint8_t pkt[50][400];
	int len[50], opens, closes, fd;
	VencConfig cfg;
	AudioOut *out;

	if (test_opus_encode_tone(1, 50, pkt, len) != 0) {
		printf("  SKIP  RTP stream: no libopus on this host\n");
		return 0;
	}
	venc_config_defaults(&cfg);
	cfg.audio.speaker = true;
	g_stream_port = free_udp_port();
	cfg.audio.speaker_port = g_stream_port;
	cfg.audio.speaker_volume = 65;
	out = audio_out_start(&cfg, NULL);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK("stream_starts", out != NULL && fd >= 0);
	if (!out || fd < 0)
		return failures;

	/* One second with packet 25 lost: concealment fills it in, so the
	 * device still gets the full 48000 samples, plus the AO_STREAM_CONCEAL
	 * (5) packets concealed on the clock after the last one; then the pause
	 * ends it. */
	closes = __atomic_load_n(&g_closes, __ATOMIC_ACQUIRE);
	STORE(g_samples, 0u);
	send_rtp(fd, pkt, len, 0, 50, 25, 1);
	CHECK("stream_ends_on_pause", wait_closes(closes + 1));
	CHECK("stream_rate_volume", g_rate == 48000 && g_volume == 65);
	CHECK("stream_samples", LOAD(g_samples) >= 48000u + 5u * 960u);
	CHECK("stream_drained", LOAD(g_last_drain) == 1);

	/* Four packets lost in a row: they are concealed on the device's clock,
	 * so the device keeps getting a chunk about every 20 ms instead of
	 * waiting 100 ms for the packet after the gap. */
	usleep(700000);
	STORE(g_max_gap_us, 0);
	STORE(g_last_write_us, 0);
	__atomic_store_n(&g_gap_track, 1, __ATOMIC_RELEASE);
	send_rtp(fd, pkt, len, 50, 100, 70, 4);
	__atomic_store_n(&g_gap_track, 0, __ATOMIC_RELEASE);
	CHECK("burst_concealed_on_time", LOAD(g_max_gap_us) > 0 &&
		LOAD(g_max_gap_us) < 60000u);
	usleep(700000);

	/* A delay spike longer than the 60 ms prebuffer: the device is kept fed
	 * by concealment, and the packets that were only late still play
	 * after it (the delay grows instead of the late ones being dropped).
	 * So more than the 50 packets plus the 5-packet tail reach the device. */
	STORE(g_samples, 0u);
	closes = LOAD(g_closes);
	send_rtp(fd, pkt, len, 150, 170, -1, 1);
	usleep(100000);
	send_rtp(fd, pkt, len, 170, 200, -1, 1);
	CHECK("late_packets_still_play", wait_closes(closes + 1) &&
		LOAD(g_samples) > (50u + 5u) * 960u);
	usleep(700000);

	/* A clip cuts in; the stream comes back after it. */
	opens = __atomic_load_n(&g_opens, __ATOMIC_ACQUIRE);
	send_rtp(fd, pkt, len, 100, 110, -1, 1);
	CHECK("clip_over_stream", audio_out_play(out, NULL, 1000, 50, 80) == NULL);
	send_rtp(fd, pkt, len, 110, 140, -1, 1);
	CHECK("stream_resumes_after_clip", wait_opens(opens + 3));
	usleep(700000);

	/* Stop mutes a running stream until it pauses. */
	send_rtp(fd, pkt, len, 200, 210, -1, 1);
	audio_out_cancel(out);
	usleep(50000);
	opens = __atomic_load_n(&g_opens, __ATOMIC_ACQUIRE);
	send_rtp(fd, pkt, len, 210, 240, -1, 1);
	CHECK("stop_mutes_stream",
		__atomic_load_n(&g_opens, __ATOMIC_ACQUIRE) == opens);
	usleep(700000);
	send_rtp(fd, pkt, len, 300, 310, -1, 1);
	CHECK("stream_back_after_pause", wait_opens(opens + 1));
	usleep(700000);

	/* The sender restarts with a new SSRC and a sequence half the range
	 * away, within the idle timeout: the old stream ends and the new one
	 * plays, instead of every packet being dropped as late. */
	closes = __atomic_load_n(&g_closes, __ATOMIC_ACQUIRE);
	opens = __atomic_load_n(&g_opens, __ATOMIC_ACQUIRE);
	send_rtp(fd, pkt, len, 400, 420, -1, 1);
	g_rtp_ssrc = 0x22222222u;
	g_rtp_seq_base = 0x8000u;
	STORE(g_samples, 0u);
	send_rtp(fd, pkt, len, 0, 60, -1, 1);
	CHECK("sender_restart_plays", wait_opens(opens + 2) &&
		wait_closes(closes + 2) && LOAD(g_samples) > 30u * 960u);

	/* Same sender, sequence jumping far ahead: picked up, not dropped. */
	usleep(700000);
	opens = __atomic_load_n(&g_opens, __ATOMIC_ACQUIRE);
	STORE(g_samples, 0u);
	send_rtp(fd, pkt, len, 0, 20, -1, 1);
	g_rtp_seq_base = 0x1000u;
	send_rtp(fd, pkt, len, 0, 30, -1, 1);
	CHECK("sequence_jump_resyncs", wait_closes(closes + 3) &&
		__atomic_load_n(&g_opens, __ATOMIC_ACQUIRE) == opens + 1 &&
		LOAD(g_samples) > 40u * 960u);

	/* A stream that cannot open is tried once, not once per packet. */
	usleep(700000);
	__atomic_store_n(&g_open_attempts, 0, __ATOMIC_RELEASE);
	STORE(g_open_fails, 1);
	send_rtp(fd, pkt, len, 500, 520, -1, 1);
	STORE(g_open_fails, 0);
	CHECK("failed_stream_not_retried_per_packet",
		__atomic_load_n(&g_open_attempts, __ATOMIC_ACQUIRE) == 1);
	usleep(700000);

	/* Datagrams that are not RTP do not open the device. */
	{
		struct sockaddr_in to_addr = { .sin_family = AF_INET,
			.sin_port = htons(g_stream_port),
			.sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		int k;

		opens = __atomic_load_n(&g_opens, __ATOMIC_ACQUIRE);
		for (k = 0; k < 20; k++) {
			(void)sendto(fd, "hello, not rtp", 14, 0,
				(struct sockaddr *)&to_addr, sizeof(to_addr));
			usleep(10000);
		}
		usleep(100000);
		CHECK("stray_datagrams_ignored",
			__atomic_load_n(&g_opens, __ATOMIC_ACQUIRE) == opens);
	}

	/* Stop right after a clip, with no stream playing, does not mute a
	 * stream that starts within the next 500 ms. */
	usleep(700000);
	closes = LOAD(g_closes);
	(void)audio_out_play(out, NULL, 1000, 40, 80);
	CHECK("idle_stop_clip_done", wait_closes(closes + 1));
	audio_out_cancel(out);
	usleep(150000);
	opens = LOAD(g_opens);
	send_rtp(fd, pkt, len, 600, 620, -1, 1);
	CHECK("stop_while_idle_does_not_mute", wait_opens(opens + 1));
	usleep(700000);

	/* A sender a little faster than the device, so the device queue fills
	 * and the decoder holds the surplus; then a 240 ms outage.  Packets
	 * taken in while the device is full count as received, so the outage
	 * is concealed and the stream does not end and reopen. */
	STORE(g_dev_until_us, 0u);
	STORE(g_queue_model, 1);
	opens = LOAD(g_opens);
	closes = LOAD(g_closes);
	g_rtp_interval_us = 19000u;
	send_rtp(fd, pkt, len, 700, 950, -1, 1);
	g_rtp_interval_us = 20000u;
	usleep(240000);
	send_rtp(fd, pkt, len, 950, 970, -1, 1);
	CHECK("full_device_outage_not_an_end",
		wait_closes(closes + 1) && LOAD(g_opens) == opens + 1);
	STORE(g_queue_model, 0);

	audio_out_stop(out);
	close(fd);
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
	failures += test_wav_huge_chunk();
	failures += test_playback();
	failures += test_opus_file();
	failures += test_stream();
	return failures;
}
