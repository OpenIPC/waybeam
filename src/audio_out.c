/* Speaker playback, SoC-neutral part.  See include/audio_out.h. */

#include "audio_out.h"

#include "audio_opus_dec.h"
#include "ogg_opus.h"
#include "timing.h"
#include "venc_httpd.h"

#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define AO_TONE_RATE     48000u
#define AO_MAX_CHUNK     (48000u / 50u)   /* 20 ms at the highest rate taken */
#define AO_TONE_MAX_MS   60000u
#define AO_FADE_MS       5u
#define AO_AMP_SETTLE_MS 30u              /* amplifier wake-up before audio */
/* RTP stream: wait for this much before the first sample, so network jitter
 * up to about the same does not run the device dry. */
#define AO_STREAM_PREBUFFER (AUDIO_OPUS_DEC_RATE * 60u / 1000u)
#define AO_STREAM_IDLE_MS   500u          /* silence that ends a stream */
#define AO_STREAM_POLL_MS   20u
#define AO_STREAM_CONCEAL   5u            /* lost packets worth concealing */
/* Conceal a packet that has not arrived when the device has less than this
 * left to play. */
#define AO_STREAM_MARGIN_US 10000u
#define AO_STREAM_REORDER   64            /* how far back a packet is "late" */
#define AO_STREAM_DRAIN_MAX 64u           /* packets taken in per read, at most */
#define AO_RTP_MAX_PACKET   2048u
/* musl gives a new thread 128 KiB; the SDK calls under the hooks get their
 * own room, as in venc_rec_writer.c. */
#define AO_STACK_BYTES   (256u * 1024u)

typedef struct {
	char file[256];      /* empty = tone, or the stream */
	int stream;          /* the RTP stream on audio.speakerPort */
	uint32_t tone_hz;
	uint32_t tone_ms;
	int volume;
} AudioOutRequest;

/* What one clip reads from: a tone, a WAV file, an Ogg Opus file or the RTP
 * stream.  All give mono 16-bit samples at `rate`. */
typedef struct {
	FILE *f;
	OggOpus *ogg;
	AudioOpusDec *opus;      /* Ogg Opus file or stream */
	int sock;                /* stream: the socket, else -1 */
	uint32_t rate;
	uint32_t total;          /* samples; 0 = until the source ends */
	uint64_t pos;            /* samples handed out; a stream can run for days */
	uint32_t tone_hz;
	/* Stream only. */
	uint32_t ssrc;
	uint16_t seq;
	int have_seq;
	int started;             /* the prebuffer has been filled once */
	int idle;                /* nothing arrived for AO_STREAM_IDLE_MS */
	unsigned concealed;      /* packets concealed on the clock since the last
	                          * one that arrived */
	uint64_t last_rx_us;     /* when the last packet of the stream arrived */
	uint64_t play_until_us;  /* when the device runs out of what it has */
} AudioOutSource;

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
	int sock;                /* RTP stream socket, <0 = none */
	uint16_t port;
	int stream_muted;        /* stop was asked; cleared when the stream pauses */
	int stream_playing;      /* the clip playing now is the stream */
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
		return "not a WAV or Ogg Opus file";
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
		/* Chunks are padded to an even length.  off_t, not long: on a
		 * 32-bit target a size of 2^31 or more would turn into a
		 * backwards seek, and a crafted file could loop here forever. */
		if (fseeko(f, (off_t)size + (size & 1u), SEEK_CUR) != 0)
			return "WAV file is truncated";
	}
}

void audio_out_tone_fill(int16_t *pcm, size_t samples, uint32_t sample_rate,
	uint32_t hz, uint32_t pos, uint32_t total)
{
	const float step = 6.2831853f / (float)sample_rate;
	const uint32_t fade = sample_rate * AO_FADE_MS / 1000u;
	size_t i;

	for (i = 0; i < samples; i++, pos++) {
		uint32_t edge = pos < total - pos ? pos : total - pos;
		float gain = edge < fade ? (float)edge / (float)fade : 1.0f;
		/* The phase is reduced to one period in integers first: a float
		 * angle of step * pos loses about 0.03 rad of precision by the
		 * end of a 60 s tone, which is audible distortion. */
		uint32_t phase = (uint32_t)((uint64_t)pos * hz % sample_rate);

		pcm[i] = pos < total ?
			(int16_t)(16000.0f * gain * sinf(step * (float)phase)) : 0;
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

static void ao_source_close(AudioOutSource *src)
{
	audio_opus_dec_close(src->opus);
	ogg_opus_close(src->ogg);
	if (src->f)
		fclose(src->f);
	memset(src, 0, sizeof(*src));
	src->sock = -1;
}

/* Opens the stream, a tone or a file; a file's format is told by its first
 * bytes.  The caller closes the source whatever this returns. */
static const char *ao_source_open(AudioOutSource *src,
	const AudioOutRequest *req, int sock)
{
	uint8_t magic[4];
	const char *err = NULL;

	memset(src, 0, sizeof(*src));
	src->sock = -1;
	src->rate = AO_TONE_RATE;
	if (req->stream) {
		src->sock = sock;
		src->opus = audio_opus_dec_open(0, 0, &err);
		return err;
	}
	if (!req->file[0]) {
		src->tone_hz = req->tone_hz;
		src->total = (uint32_t)((uint64_t)src->rate * req->tone_ms / 1000u);
		return NULL;
	}
	/* Non-blocking open and regular files only: a FIFO or a device would
	 * block the HTTP handler, which holds the whole API while it runs. */
	{
		struct stat st;
		int fd = open(req->file, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

		if (fd < 0)
			return "cannot open file";
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
			close(fd);
			return "not a regular file";
		}
		src->f = fdopen(fd, "rb");
		if (!src->f) {
			close(fd);
			return "cannot open file";
		}
	}
	if (fread(magic, 1, sizeof(magic), src->f) == sizeof(magic) &&
		memcmp(magic, "OggS", 4) == 0) {
		OggOpusHead head;

		rewind(src->f);
		err = ogg_opus_open(src->f, &src->ogg, &head);
		if (!err)
			src->opus = audio_opus_dec_open(head.gain_q8, head.pre_skip,
				&err);
		src->rate = AUDIO_OPUS_DEC_RATE;
	} else {
		uint32_t bytes = 0;

		rewind(src->f);
		err = audio_out_wav_parse(src->f, &src->rate, &bytes);
		src->total = bytes / 2u;
	}
	return err;
}

/* Checks an RTP header: version 2, a dynamic payload type (96..127) and a
 * payload left after CSRCs, extension and padding.  Sets the payload's offset
 * and length; returns 1, or 0 for anything else. */
static int ao_rtp_payload(const uint8_t *pkt, size_t n, size_t *off,
	size_t *len)
{
	size_t hdr;

	if (n < 12 || (pkt[0] >> 6) != 2 || (pkt[1] & 0x7Fu) < 96)
		return 0;
	hdr = 12u + 4u * (pkt[0] & 0x0Fu);
	if (pkt[0] & 0x10u) {
		if (hdr + 4u > n)
			return 0;
		hdr += 4u + 4u * (((size_t)pkt[hdr + 2] << 8) | pkt[hdr + 3]);
	}
	if (pkt[0] & 0x20u) {
		/* The padding count includes itself, so it is 1..n. */
		if (pkt[n - 1] == 0 || pkt[n - 1] > n)
			return 0;
		n -= pkt[n - 1];
	}
	if (hdr >= n)
		return 0;
	*off = hdr;
	*len = n - hdr;
	return 1;
}

static uint32_t ao_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		((uint32_t)p[2] << 8) | p[3];
}

/* Reads one RTP packet if one comes within timeout_ms and feeds its Opus
 * payload to the decoder.  The stream follows the sender (SSRC) of its first
 * packet; others are ignored, so a stray datagram or a second sender neither
 * mixes in nor keeps the stream alive.  Returns 1 when a packet of the stream
 * arrived, else 0. */
static int ao_stream_receive(AudioOutSource *src, int timeout_ms)
{
	uint8_t pkt[AO_RTP_MAX_PACKET];
	struct pollfd p = { .fd = src->sock, .events = POLLIN };
	ssize_t n;
	size_t off, len;
	uint16_t seq;
	int16_t ahead;

	if (poll(&p, 1, timeout_ms) <= 0)
		return 0;
	/* MSG_TRUNC: n is the real length, so a cut-off packet is dropped. */
	n = recv(src->sock, pkt, sizeof(pkt), MSG_DONTWAIT | MSG_TRUNC);
	if (n <= 0 || (size_t)n > sizeof(pkt) ||
		!ao_rtp_payload(pkt, (size_t)n, &off, &len))
		return 0;
	if (src->have_seq && ao_be32(pkt + 8) != src->ssrc)
		return 0;
	src->last_rx_us = wb_monotonic_us();
	seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
	ahead = (int16_t)(uint16_t)(seq - src->seq);
	if (src->have_seq) {
		if (ahead <= 0 && ahead > -AO_STREAM_REORDER)
			return 1;          /* late or repeated: already played past */
		if (ahead > 1 && ahead <= 1 + (int)AO_STREAM_CONCEAL) {
			/* ahead - 1 packets are lost.  Those not yet concealed on
			 * the clock are concealed now, all but the last; the last is
			 * rebuilt from this packet's FEC when it carries any. */
			int missing = ahead - 1 - (int)src->concealed;

			while (missing-- > 1)
				audio_opus_dec_push(src->opus, NULL, 0, 0, -1);
			if (missing == 0)
				audio_opus_dec_push(src->opus, pkt + off, len, 1, -1);
		}
		/* Anything further off is a sender that restarted its sequence:
		 * pick it up from here rather than dropping it as late. */
	}
	src->ssrc = ao_be32(pkt + 8);
	src->seq = seq;
	src->have_seq = 1;
	src->concealed = 0;
	audio_opus_dec_push(src->opus, pkt + off, len, 0, -1);
	return 1;
}

/* Fills up to n samples; returns the count, 0 at the end, -1 on a damaged
 * file. */
static long ao_source_read(AudioOut *out, unsigned generation,
	AudioOutSource *src, int16_t *pcm, size_t n)
{
	size_t got = n;

	if (src->sock >= 0) {
		size_t want = src->started ? n : AO_STREAM_PREBUFFER;
		uint64_t now = wb_monotonic_us();
		unsigned k;

		if (!src->last_rx_us)
			src->last_rx_us = now;
		while (!src->idle && audio_opus_dec_buffered(src->opus) < want &&
			!ao_cancelled(out, generation)) {
			int wait_ms = (int)AO_STREAM_POLL_MS;

			/* Loss is concealed on the device's clock: a packet still
			 * missing when the device is about to run dry is concealed
			 * now, not when the one after it turns up, so a burst does
			 * not empty the device.  The sequence number stays: a packet
			 * that was only late is still played when it comes, and the
			 * buffer grows by what was concealed for it, so a delay
			 * spike costs delay instead of the stream's slack. */
			if (src->started && src->have_seq &&
				src->concealed < AO_STREAM_CONCEAL) {
				if (now + AO_STREAM_MARGIN_US >= src->play_until_us) {
					/* A concealment that adds nothing would only spin. */
					if (audio_opus_dec_push(src->opus, NULL, 0, 0, -1))
						src->concealed++;
					else
						src->concealed = AO_STREAM_CONCEAL;
					continue;
				}
				if (src->play_until_us - AO_STREAM_MARGIN_US - now <
					AO_STREAM_POLL_MS * 1000u)
					wait_ms = (int)((src->play_until_us -
						AO_STREAM_MARGIN_US - now) / 1000u) + 1;
			}
			(void)ao_stream_receive(src, wait_ms);
			now = wb_monotonic_us();
			if (now - src->last_rx_us >= AO_STREAM_IDLE_MS * 1000u)
				src->idle = 1;
		}
		/* Take in what else has queued: the decoder buffer drops the
		 * oldest beyond its cap, which bounds the delay.  Bounded, so a
		 * flood cannot hold the thread away from cancel and quit. */
		for (k = 0; k < AO_STREAM_DRAIN_MAX && ao_stream_receive(src, 0); k++)
			;
		src->started = 1;
		got = audio_opus_dec_pull(src->opus, pcm, n);
		/* The chunk goes to the device padded to n samples. */
		now = wb_monotonic_us();
		if (src->play_until_us < now)
			src->play_until_us = now;
		src->play_until_us += (uint64_t)n * 1000000u / src->rate;
	} else if (src->opus) {
		while (audio_opus_dec_buffered(src->opus) < n &&
			!ao_cancelled(out, generation)) {
			const uint8_t *data;
			size_t len;
			int64_t end;
			int rc = ogg_opus_next(src->ogg, &data, &len, &end);

			if (rc < 0)
				return -1;
			if (rc == 0)
				break;
			audio_opus_dec_push(src->opus, data, len, 0, end);
		}
		got = audio_opus_dec_pull(src->opus, pcm, n);
	} else if (src->f) {
		got = fread(pcm, sizeof(pcm[0]), n, src->f);
	} else {
		audio_out_tone_fill(pcm, n, src->rate, src->tone_hz, src->pos,
			src->total);
	}
	if (src->total && got > src->total - src->pos)
		got = src->total - src->pos;
	src->pos += got;
	return (long)got;
}

/* Returns -1 when the clip did not start or the device refused a frame (the
 * error is in out->error). */
static int ao_play(AudioOut *out, const AudioOutRequest *req,
	unsigned generation)
{
	int16_t pcm[AO_MAX_CHUNK];
	AudioOutSource src;
	uint32_t chunk;
	const char *err;
	int rc = 0;

	err = ao_source_open(&src, req, out->sock);
	chunk = src.rate / 50u;
	if (!err && (chunk == 0 || chunk > AO_MAX_CHUNK))
		err = "sample rate not supported";
	if (!err && audio_out_hw_open(out->hw_ctx, src.rate, req->volume) != 0)
		err = "output device did not open (sample rate or module set)";
	if (err) {
		ao_set_error(out, err);
		ao_source_close(&src);
		return -1;
	}
	pthread_mutex_lock(&out->lock);
	out->duration_ms = (uint32_t)((uint64_t)src.total * 1000u / src.rate);
	out->error[0] = '\0';
	pthread_mutex_unlock(&out->lock);

	ao_amp_set(out, 1);
	usleep(AO_AMP_SETTLE_MS * 1000u);
	while (!ao_cancelled(out, generation)) {
		long got = ao_source_read(out, generation, &src, pcm, chunk);

		if (got < 0)
			ao_set_error(out, "file is damaged");
		if (got <= 0)
			break;
		memset(pcm + got, 0, (chunk - (size_t)got) * sizeof(pcm[0]));
		if (audio_out_hw_write(out->hw_ctx, pcm, chunk) != 0) {
			ao_set_error(out, "output device refused a frame");
			rc = -1;
			break;
		}
		pthread_mutex_lock(&out->lock);
		out->position_ms = (uint32_t)(src.pos * 1000u / src.rate);
		pthread_mutex_unlock(&out->lock);
	}
	audio_out_hw_close(out->hw_ctx, !ao_cancelled(out, generation));
	ao_amp_set(out, 0);
	ao_source_close(&src);
	return rc;
}

/* Drops what has queued on the stream socket, at most a socket buffer's
 * worth, so a flood cannot keep the caller here. */
static void ao_stream_flush(int sock)
{
	char byte;
	unsigned k;

	for (k = 0; k < 1024u &&
		recv(sock, &byte, 1, MSG_DONTWAIT | MSG_TRUNC) >= 0; k++)
		;
}

/* Idle with a stream socket: wait for a request or a packet, 20 ms at a
 * time.  Returns 1 when a stream should start.  Called and returns with the
 * lock held; the socket is only touched with it released. */
static int ao_wait_stream(AudioOut *out, uint64_t *last_rtp_us)
{
	struct pollfd p = { .fd = out->sock, .events = POLLIN };
	int rtp = 0;

	pthread_mutex_unlock(&out->lock);
	if (poll(&p, 1, AO_STREAM_POLL_MS) > 0) {
		uint8_t head[AO_RTP_MAX_PACKET];
		ssize_t n = recv(out->sock, head, sizeof(head),
			MSG_DONTWAIT | MSG_PEEK | MSG_TRUNC);
		size_t off, len;

		/* Only an RTP packet starts a stream: a port scan or a stray
		 * datagram does not open the device and the amplifier. */
		rtp = n > 0 && (size_t)n <= sizeof(head) &&
			ao_rtp_payload(head, (size_t)n, &off, &len);
		if (!rtp)
			(void)recv(out->sock, head, 1, MSG_DONTWAIT | MSG_TRUNC);
	}
	pthread_mutex_lock(&out->lock);
	if (!rtp) {
		if (wb_monotonic_us() - *last_rtp_us >= AO_STREAM_IDLE_MS * 1000u)
			out->stream_muted = 0;
		return 0;
	}
	*last_rtp_us = wb_monotonic_us();
	if (!out->stream_muted)
		return 1;
	/* Stopped, or the stream could not open: let it run into the void
	 * until it pauses. */
	pthread_mutex_unlock(&out->lock);
	ao_stream_flush(out->sock);
	pthread_mutex_lock(&out->lock);
	return 0;
}

static void *ao_thread(void *arg)
{
	AudioOut *out = arg;
	uint64_t last_rtp_us = 0;

	pthread_mutex_lock(&out->lock);
	for (;;) {
		AudioOutRequest req;
		unsigned generation;
		int stream = 0, failed;

		while (!out->pending && !out->quit && !stream) {
			if (out->sock < 0)
				pthread_cond_wait(&out->cond, &out->lock);
			else
				stream = ao_wait_stream(out, &last_rtp_us);
		}
		if (out->quit)
			break;
		if (out->pending) {
			req = out->req;
			out->pending = 0;
		} else {
			memset(&req, 0, sizeof(req));
			req.stream = 1;
			req.volume = out->default_volume;
		}
		generation = out->generation;
		out->playing = 1;
		out->stream_playing = req.stream;
		out->position_ms = 0;
		out->duration_ms = 0;
		if (req.stream)
			snprintf(out->source, sizeof(out->source), "stream udp/%u",
				(unsigned)out->port);
		else if (req.file[0]) {
			/* A path is the only free text in the playback reply; keep
			 * that valid JSON. */
			size_t i;

			snprintf(out->source, sizeof(out->source), "%s", req.file);
			for (i = 0; out->source[i]; i++)
				if (out->source[i] == '"' || out->source[i] == '\\' ||
					(unsigned char)out->source[i] < 0x20)
					out->source[i] = '?';
		}
		else
			snprintf(out->source, sizeof(out->source), "tone %u Hz",
				req.tone_hz);
		pthread_mutex_unlock(&out->lock);
		failed = ao_play(out, &req, generation) != 0;
		/* Packets that queued up while a clip played are stale. */
		if (!req.stream && out->sock >= 0)
			ao_stream_flush(out->sock);
		pthread_mutex_lock(&out->lock);
		/* A stream that cannot play would otherwise be retried on every
		 * packet: give up on it until it pauses. */
		if (req.stream && failed)
			out->stream_muted = 1;
		out->playing = 0;
		out->stream_playing = 0;
		out->clips++;
		last_rtp_us = wb_monotonic_us();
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
	if (text[0] < '0' || text[0] > '9' || strlen(text) >= sizeof(text) - 1)
		return -1;
	parsed = strtoul(text, &end, 10);
	if (*end || parsed > 0xFFFFFFFFul)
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
		/* Open it here too, so a bad file is refused in the reply and not
		 * discovered later by the playback thread. */
		AudioOutSource src;
		const char *err;

		if (strlen(file) >= sizeof(play.file))
			return "file path is too long";
		strcpy(play.file, file);
		err = ao_source_open(&src, &play, -1);
		ao_source_close(&src);
		if (err)
			return err;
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
	if (out->stream_playing)
		out->stream_muted = 1;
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
	/* A value that fills the buffer was cut short: refuse it rather than
	 * open a shorter path. */
	if (!err && strlen(file) >= sizeof(file) - 1)
		err = "file path is too long";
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
	char body[640];

	(void)req;
	pthread_mutex_lock(&out->lock);
	snprintf(body, sizeof(body),
		"{\"playing\":%s,\"source\":\"%s\",\"position_ms\":%u,"
		"\"duration_ms\":%u,\"clips\":%u,\"error\":\"%s\"}",
		(out->playing || out->pending) ? "true" : "false", out->source,
		out->position_ms, out->duration_ms, out->clips, out->error);
	pthread_mutex_unlock(&out->lock);
	return httpd_send_ok(fd, body);
}

/* ── Lifecycle ───────────────────────────────────────────────────────── */

/* Binds the RTP stream socket; on failure the stream is off and clips still
 * play. */
static void ao_stream_listen(AudioOut *out, uint16_t port)
{
	struct sockaddr_in addr = { .sin_family = AF_INET,
		.sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd >= 0 && bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
		const char *err = NULL;

		out->sock = fd;
		out->port = port;
		/* Say so now, not on every packet, if the stream cannot play. */
		audio_opus_dec_close(audio_opus_dec_open(0, 0, &err));
		if (err)
			fprintf(stderr, "WARNING: audio out: %s; the RTP stream on "
				"UDP port %u will not play\n", err, (unsigned)port);
		return;
	}
	fprintf(stderr, "WARNING: audio out: cannot listen on UDP port %u; "
		"the RTP stream is off\n", (unsigned)port);
	if (fd >= 0)
		close(fd);
}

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
	out->sock = -1;
	if (config->audio.speaker_port > 0)
		ao_stream_listen(out, (uint16_t)config->audio.speaker_port);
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
		if (out->sock >= 0)
			close(out->sock);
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
	printf("  audio out: speaker playback ready (amplifier GPIO %d, "
		"RTP Opus stream UDP port %u, 0 = off)\n", out->gpio,
		(unsigned)out->port);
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
	if (out->sock >= 0)
		close(out->sock);
	pthread_cond_destroy(&out->cond);
	pthread_mutex_destroy(&out->lock);
	free(out);
}
