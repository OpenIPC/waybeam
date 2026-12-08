/* Speaker playback, SoC-neutral part.  See include/audio_out.h. */

#include "audio_out.h"

#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "venc_httpd.h"

#define AO_TONE_RATE     48000u
#define AO_MAX_CHUNK     (48000u / 50u)   /* 20 ms at the highest rate taken */
#define AO_TONE_MAX_MS   60000u
#define AO_FADE_MS       5u
#define AO_AMP_SETTLE_MS 30u              /* amplifier wake-up before audio */
/* musl gives a new thread 128 KiB; the SDK calls under the hooks get their
 * own room, as in venc_rec_writer.c. */
#define AO_STACK_BYTES   (256u * 1024u)

typedef struct {
	char file[256];      /* empty = tone */
	uint32_t tone_hz;
	uint32_t tone_ms;
	int volume;
} AudioOutRequest;

struct AudioOut {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int quit;
	int pending;             /* req holds a clip the thread has not taken */
	unsigned generation;     /* bumped by every play and stop */
	AudioOutRequest req;
	void *hw_ctx;
	int default_volume;
	int gpio;                /* amplifier enable pin, <0 = none */
	int gpio_active;         /* level that enables the amplifier */
	/* State for /api/v1/audio/playback, under lock. */
	int playing;
	char source[256];
	uint32_t position_ms;
	uint32_t duration_ms;    /* 0 = unknown */
	uint32_t clips;
	char error[96];
};

/* ── Amplifier pin (sysfs GPIO, the same on every SoC) ───────────────── */

static int ao_write_str(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = write(fd, text, strlen(text));
	close(fd);
	return n < 0 ? -1 : 0;
}

/* "high"/"low" set the direction and the level in one step, so the pin never
 * passes through the active level on its way to an output. */
static void ao_amp_set(const AudioOut *out, int on)
{
	char path[64], num[16];
	int level = on ? out->gpio_active : !out->gpio_active;

	if (out->gpio < 0)
		return;
	snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", out->gpio);
	if (access(path, W_OK) != 0) {
		snprintf(num, sizeof(num), "%d", out->gpio);
		(void)ao_write_str("/sys/class/gpio/export", num);
	}
	if (ao_write_str(path, level ? "high" : "low") != 0)
		fprintf(stderr, "WARNING: audio out: cannot drive GPIO %d\n",
			out->gpio);
}

/* ── WAV and tone ────────────────────────────────────────────────────── */

static uint32_t ao_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
		((uint32_t)p[3] << 24);
}

const char *audio_out_wav_parse(FILE *f, uint32_t *sample_rate,
	uint32_t *data_bytes)
{
	uint8_t h[16];
	int have_fmt = 0;

	if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) != 0 ||
		memcmp(h + 8, "WAVE", 4) != 0)
		return "not a WAV file";
	for (;;) {
		uint32_t size;

		if (fread(h, 1, 8, f) != 8)
			return "WAV file has no data";
		size = ao_le32(h + 4);
		if (memcmp(h, "data", 4) == 0) {
			if (!have_fmt)
				return "WAV file has no format";
			/* A streamed writer leaves 0 or 0xFFFFFFFF here. */
			*data_bytes = size == 0xFFFFFFFFu ? 0 : size;
			return NULL;
		}
		if (memcmp(h, "fmt ", 4) == 0) {
			if (size < 16 || fread(h, 1, 16, f) != 16)
				return "WAV format chunk is too short";
			if ((h[0] | (h[1] << 8)) != 1)
				return "WAV must be uncompressed PCM";
			if ((h[2] | (h[3] << 8)) != 1)
				return "WAV must be mono";
			if ((h[14] | (h[15] << 8)) != 16)
				return "WAV must be 16-bit";
			*sample_rate = ao_le32(h + 4);
			have_fmt = 1;
			size -= 16;
		}
		/* Chunks are padded to an even length. */
		if (fseek(f, (long)(size + (size & 1u)), SEEK_CUR) != 0)
			return "WAV file is truncated";
	}
}

void audio_out_tone_fill(int16_t *pcm, size_t samples, uint32_t sample_rate,
	uint32_t hz, uint32_t pos, uint32_t total)
{
	const float step = 6.2831853f * (float)hz / (float)sample_rate;
	const uint32_t fade = sample_rate * AO_FADE_MS / 1000u;
	size_t i;

	for (i = 0; i < samples; i++, pos++) {
		uint32_t edge = pos < total - pos ? pos : total - pos;
		float gain = edge < fade ? (float)edge / (float)fade : 1.0f;

		pcm[i] = pos < total ?
			(int16_t)(16000.0f * gain * sinf(step * (float)pos)) : 0;
	}
}

/* ── Playback thread ─────────────────────────────────────────────────── */

static int ao_cancelled(AudioOut *out, unsigned generation)
{
	return __atomic_load_n(&out->generation, __ATOMIC_ACQUIRE) != generation;
}

static void ao_set_error(AudioOut *out, const char *text)
{
	pthread_mutex_lock(&out->lock);
	snprintf(out->error, sizeof(out->error), "%s", text);
	pthread_mutex_unlock(&out->lock);
	fprintf(stderr, "WARNING: audio out: %s\n", text);
}

static void ao_play(AudioOut *out, const AudioOutRequest *req,
	unsigned generation)
{
	int16_t pcm[AO_MAX_CHUNK];
	uint32_t rate = AO_TONE_RATE, total = 0, pos = 0, chunk;
	const char *err = NULL;
	FILE *f = NULL;

	if (req->file[0]) {
		uint32_t bytes = 0;

		f = fopen(req->file, "rb");
		err = f ? audio_out_wav_parse(f, &rate, &bytes) : "cannot open file";
		total = bytes / 2u;
	} else {
		total = (uint32_t)((uint64_t)rate * req->tone_ms / 1000u);
	}
	chunk = rate / 50u;
	if (!err && (chunk == 0 || chunk > AO_MAX_CHUNK))
		err = "sample rate not supported";
	if (!err && audio_out_hw_open(out->hw_ctx, rate, req->volume) != 0)
		err = "output device did not open (sample rate or module set)";
	if (err) {
		ao_set_error(out, err);
		if (f)
			fclose(f);
		return;
	}
	pthread_mutex_lock(&out->lock);
	out->duration_ms = (uint32_t)((uint64_t)total * 1000u / rate);
	out->error[0] = '\0';
	pthread_mutex_unlock(&out->lock);

	ao_amp_set(out, 1);
	usleep(AO_AMP_SETTLE_MS * 1000u);
	while (!ao_cancelled(out, generation) && (!total || pos < total)) {
		size_t got = chunk;

		if (f) {
			got = fread(pcm, sizeof(pcm[0]), chunk, f);
			if (got == 0)
				break;
			if (total && got > total - pos)
				got = total - pos;
			memset(pcm + got, 0, (chunk - got) * sizeof(pcm[0]));
		} else {
			audio_out_tone_fill(pcm, chunk, rate, req->tone_hz, pos, total);
		}
		if (audio_out_hw_write(out->hw_ctx, pcm, chunk) != 0) {
			ao_set_error(out, "output device refused a frame");
			break;
		}
		pos += (uint32_t)got;
		pthread_mutex_lock(&out->lock);
		out->position_ms = (uint32_t)((uint64_t)pos * 1000u / rate);
		pthread_mutex_unlock(&out->lock);
	}
	audio_out_hw_close(out->hw_ctx, !ao_cancelled(out, generation));
	ao_amp_set(out, 0);
	if (f)
		fclose(f);
}

static void *ao_thread(void *arg)
{
	AudioOut *out = arg;

	pthread_mutex_lock(&out->lock);
	for (;;) {
		AudioOutRequest req;
		unsigned generation;

		while (!out->pending && !out->quit)
			pthread_cond_wait(&out->cond, &out->lock);
		if (out->quit)
			break;
		req = out->req;
		generation = out->generation;
		out->pending = 0;
		out->playing = 1;
		out->position_ms = 0;
		out->duration_ms = 0;
		if (req.file[0])
			snprintf(out->source, sizeof(out->source), "%s", req.file);
		else
			snprintf(out->source, sizeof(out->source), "tone %u Hz",
				req.tone_hz);
		pthread_mutex_unlock(&out->lock);
		ao_play(out, &req, generation);
		pthread_mutex_lock(&out->lock);
		out->playing = 0;
		out->clips++;
	}
	pthread_mutex_unlock(&out->lock);
	return NULL;
}

/* ── Routes ──────────────────────────────────────────────────────────── */

static int ao_query_uint(const HttpRequest *req, const char *key,
	uint32_t fallback, uint32_t *value)
{
	char text[16], *end;
	unsigned long parsed;

	*value = fallback;
	if (httpd_query_param(req, key, text, sizeof(text)) != 0)
		return 0;
	parsed = strtoul(text, &end, 10);
	if (end == text || *end || parsed > 0xFFFFFFFFul)
		return -1;
	*value = (uint32_t)parsed;
	return 0;
}

const char *audio_out_play(AudioOut *out, const char *file, uint32_t tone_hz,
	uint32_t tone_ms, int volume)
{
	AudioOutRequest play = { .tone_hz = tone_hz, .tone_ms = tone_ms,
		.volume = volume };

	if (volume < 0 || volume > 100)
		return "volume must be 0..100";
	if (file && file[0]) {
		/* Header only, so a bad file is refused here and not discovered
		 * later by the playback thread. */
		uint32_t rate, bytes;
		const char *err;
		FILE *f;

		if (strlen(file) >= sizeof(play.file))
			return "file path is too long";
		f = fopen(file, "rb");
		err = f ? audio_out_wav_parse(f, &rate, &bytes) : "cannot open file";
		if (f)
			fclose(f);
		if (err)
			return err;
		strcpy(play.file, file);
	} else if (tone_hz < 20 || tone_hz > 20000 || tone_ms < 1 ||
		tone_ms > AO_TONE_MAX_MS) {
		return "give file=<path>, or tone=20..20000 with ms=1..60000";
	}
	pthread_mutex_lock(&out->lock);
	out->req = play;
	out->pending = 1;
	__atomic_add_fetch(&out->generation, 1, __ATOMIC_RELEASE);
	pthread_cond_signal(&out->cond);
	pthread_mutex_unlock(&out->lock);
	return NULL;
}

void audio_out_cancel(AudioOut *out)
{
	pthread_mutex_lock(&out->lock);
	out->pending = 0;
	__atomic_add_fetch(&out->generation, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&out->lock);
}

static int ao_handle_play(int fd, const HttpRequest *req, void *ctx)
{
	AudioOut *out = ctx;
	uint32_t tone_hz, tone_ms, volume;
	char file[256] = "";
	const char *err = NULL;

	if (ao_query_uint(req, "tone", 0, &tone_hz) != 0 ||
		ao_query_uint(req, "ms", 1000, &tone_ms) != 0 ||
		ao_query_uint(req, "volume", (uint32_t)out->default_volume,
			&volume) != 0)
		err = "tone, ms and volume must be numbers";
	(void)httpd_query_param(req, "file", file, sizeof(file));
	if (!err)
		err = audio_out_play(out, file, tone_hz, tone_ms, (int)volume);
	if (err)
		return httpd_send_error(fd, 400, "invalid_request", err);
	return httpd_send_ok(fd, "{\"queued\":true}");
}

static int ao_handle_stop(int fd, const HttpRequest *req, void *ctx)
{
	(void)req;
	audio_out_cancel(ctx);
	return httpd_send_ok(fd, "{\"stopped\":true}");
}

static int ao_handle_playback(int fd, const HttpRequest *req, void *ctx)
{
	AudioOut *out = ctx;
	char body[640], source[sizeof(out->source)];
	size_t i;

	(void)req;
	pthread_mutex_lock(&out->lock);
	/* A path is the only free text here; keep the reply valid JSON. */
	for (i = 0; out->source[i]; i++)
		source[i] = (out->source[i] == '"' || out->source[i] == '\\' ||
			(unsigned char)out->source[i] < 0x20) ? '?' : out->source[i];
	source[i] = '\0';
	snprintf(body, sizeof(body),
		"{\"playing\":%s,\"source\":\"%s\",\"position_ms\":%u,"
		"\"duration_ms\":%u,\"clips\":%u,\"error\":\"%s\"}",
		(out->playing || out->pending) ? "true" : "false", source,
		out->position_ms, out->duration_ms, out->clips, out->error);
	pthread_mutex_unlock(&out->lock);
	return httpd_send_ok(fd, body);
}

/* ── Lifecycle ───────────────────────────────────────────────────────── */

AudioOut *audio_out_start(const VencConfig *config, void *hw_ctx)
{
	pthread_attr_t attr;
	AudioOut *out;
	int rc;

	if (!config || !config->audio.speaker)
		return NULL;
	out = calloc(1, sizeof(*out));
	if (!out)
		return NULL;
	out->hw_ctx = hw_ctx;
	out->default_volume = config->audio.speaker_volume;
	out->gpio = config->audio.speaker_gpio;
	out->gpio_active = config->audio.speaker_gpio_inverted ? 0 : 1;
	pthread_mutex_init(&out->lock, NULL);
	pthread_cond_init(&out->cond, NULL);
	ao_amp_set(out, 0);

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, AO_STACK_BYTES);
	rc = pthread_create(&out->thread, &attr, ao_thread, out);
	pthread_attr_destroy(&attr);
	if (rc != 0) {
		fprintf(stderr, "ERROR: audio out thread did not start\n");
		pthread_cond_destroy(&out->cond);
		pthread_mutex_destroy(&out->lock);
		free(out);
		return NULL;
	}
	/* The route table has no remove, so a registered route keeps `out`: a
	 * full table costs the routes that did not fit, not the state. */
	if (venc_httpd_route("GET", "/api/v1/audio/play", ao_handle_play, out) ||
		venc_httpd_route("GET", "/api/v1/audio/stop", ao_handle_stop, out) ||
		venc_httpd_route("GET", "/api/v1/audio/playback", ao_handle_playback,
			out))
		fprintf(stderr, "WARNING: audio out: route table is full\n");
	printf("  audio out: speaker playback ready (amplifier GPIO %d)\n",
		out->gpio);
	return out;
}

void audio_out_stop(AudioOut *out)
{
	if (!out)
		return;
	pthread_mutex_lock(&out->lock);
	out->quit = 1;
	__atomic_add_fetch(&out->generation, 1, __ATOMIC_RELEASE);
	pthread_cond_signal(&out->cond);
	pthread_mutex_unlock(&out->lock);
	pthread_join(out->thread, NULL);
	ao_amp_set(out, 0);
	pthread_cond_destroy(&out->cond);
	pthread_mutex_destroy(&out->lock);
	free(out);
}
