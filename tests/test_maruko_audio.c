#include "maruko_audio.h"
#include "maruko_mi.h"

#include "test_helpers.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

/* maruko_mi.c (the dlopen loader) is not in the host build. */
maruko_ai_impl g_mi_ai;

static void mk_audio_timeout(int fd)
{
	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };

	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static int mk_audio_unix_receiver(const char *name)
{
	struct sockaddr_un addr;
	size_t n = strlen(name);
	int fd = socket(AF_UNIX, SOCK_DGRAM, 0);

	if (fd < 0)
		return -1;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	memcpy(addr.sun_path + 1, name, n);
	if (bind(fd, (struct sockaddr *)&addr,
	    (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) != 0) {
		close(fd);
		return -1;
	}
	mk_audio_timeout(fd);
	return fd;
}

static int mk_audio_udp_receiver(uint16_t *port)
{
	struct sockaddr_in a = { .sin_family = AF_INET };
	socklen_t alen = sizeof(a);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
	    getsockname(fd, (struct sockaddr *)&a, &alen) != 0) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	*port = ntohs(a.sin_port);
	mk_audio_timeout(fd);
	return fd;
}

static int mk_audio_output(MarukoOutput *out, const char *server)
{
	VencOutputUri uri;

	memset(out, 0, sizeof(*out));
	out->socket_handle = -1;
	if (venc_config_parse_output_uri(server, &uri) != 0)
		return -1;
	return maruko_output_init(out, &uri, 0, 0);
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		((uint32_t)p[2] << 8) | p[3];
}

/* Two frames through the real send path: each one RTP packet (V=2, the
 * state's PT, consecutive seq, timestamp + ticks, one SSRC, payload
 * verbatim) — no AA 01 chunk header on any transport. */
static int mk_audio_expect_rtp(const char *tag, MarukoAudioOutput *ao,
	MarukoAudioState *st, int rx)
{
	static const uint8_t payload[7] = { 0xAA, 0x01, 3, 4, 5, 6, 7 };
	uint8_t a[64], b[64];
	ssize_t na, nb;
	uint32_t ts0 = st->rtp.timestamp;
	uint16_t seq0 = st->rtp.seq;
	char name[96];
	int failures = 0;

	snprintf(name, sizeof(name), "%s: send", tag);
	CHECK(name, maruko_audio_output_send_rtp(ao, payload, sizeof(payload),
		&st->rtp, st->rtp_frame_ticks) == 0 &&
		maruko_audio_output_send_rtp(ao, payload, sizeof(payload),
		&st->rtp, st->rtp_frame_ticks) == 0);
	na = recv(rx, a, sizeof(a), 0);
	nb = recv(rx, b, sizeof(b), 0);
	snprintf(name, sizeof(name), "%s: one 12-byte RTP header per frame", tag);
	CHECK(name, na == 12 + (ssize_t)sizeof(payload) && nb == na &&
		a[0] == 0x80 && b[0] == 0x80);
	if (na != nb || na < 12)
		return failures;
	snprintf(name, sizeof(name), "%s: payload type", tag);
	CHECK(name, (a[1] & 0x7F) == st->rtp.payload_type &&
		(b[1] & 0x7F) == st->rtp.payload_type);
	snprintf(name, sizeof(name), "%s: seq, timestamp, ssrc", tag);
	CHECK(name, ((a[2] << 8) | a[3]) == seq0 &&
		((b[2] << 8) | b[3]) == (uint16_t)(seq0 + 1) &&
		be32(a + 4) == ts0 &&
		be32(b + 4) == ts0 + st->rtp_frame_ticks &&
		be32(a + 8) == st->rtp.ssrc && be32(b + 8) == st->rtp.ssrc);
	snprintf(name, sizeof(name), "%s: payload verbatim", tag);
	CHECK(name, memcmp(a + 12, payload, sizeof(payload)) == 0);
	return failures;
}

static int test_audio_codec_rtp_setup_table(void)
{
	static const struct {
		int codec;
		uint32_t rate;
		uint8_t pt;
		uint32_t ticks;
	} cases[] = {
		{ AUDIO_CODEC_TYPE_OPUS,  48000, 98,  960 },
		{ AUDIO_CODEC_TYPE_OPUS,  16000, 98,  960 },
		{ AUDIO_CODEC_TYPE_G711U,  8000,  0,  160 },
		{ AUDIO_CODEC_TYPE_G711A,  8000,  8,  160 },
		{ AUDIO_CODEC_TYPE_G711U, 16000, 112, 320 },
		{ AUDIO_CODEC_TYPE_G711A, 16000, 113, 320 },
		{ AUDIO_CODEC_TYPE_RAW,   44100, 11,  882 },
		{ AUDIO_CODEC_TYPE_RAW,   16000, 110, 320 },
	};
	RtpPacketizerState rtp;
	uint32_t ticks;
	int failures = 0;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		memset(&rtp, 0, sizeof(rtp));
		ticks = 0;
		audio_codec_rtp_setup(&rtp, cases[i].codec, cases[i].rate, &ticks);
		CHECK("audio rtp setup: PT and ticks",
			rtp.payload_type == cases[i].pt && ticks == cases[i].ticks);
	}
	return failures;
}

/* RFC 3551 L16: LE samples swap to network order, an odd trailing byte is
 * dropped and the output never exceeds out_cap. */
static int test_audio_codec_l16_to_be(void)
{
	static const uint8_t pcm[9] = { 0x01, 0x02, 0x03, 0x04,
		0xFE, 0xFF, 0x00, 0x80, 0x55 };
	uint8_t out[16];
	int failures = 0;

	memset(out, 0xEE, sizeof(out));
	CHECK("audio l16: odd tail dropped",
		audio_codec_l16_to_be(pcm, sizeof(pcm), out, sizeof(out)) == 8);
	CHECK("audio l16: byte-swapped",
		out[0] == 0x02 && out[1] == 0x01 && out[2] == 0x04 &&
		out[3] == 0x03 && out[4] == 0xFF && out[5] == 0xFE &&
		out[6] == 0x80 && out[7] == 0x00 && out[8] == 0xEE);
	memset(out, 0xEE, sizeof(out));
	CHECK("audio l16: capped to whole samples in out_cap",
		audio_codec_l16_to_be(pcm, sizeof(pcm), out, 5) == 4 &&
		out[3] == 0x03 && out[4] == 0xEE);
	return failures;
}


static int test_maruko_audio_unix_shared_is_rtp(void)
{
	MarukoOutput out;
	MarukoAudioOutput ao;
	MarukoAudioState st;
	char name[64], server[80];
	int failures = 0, rx;

	snprintf(name, sizeof(name), "test_mk_audio_unix_%ld", (long)getpid());
	snprintf(server, sizeof(server), "unix://%s", name);
	rx = mk_audio_unix_receiver(name);
	CHECK("mk audio unix: receiver", rx >= 0);
	CHECK("mk audio unix: video output", mk_audio_output(&out, server) == 0 &&
		out.transport == VENC_OUTPUT_URI_UNIX);
	CHECK("mk audio unix: shared init",
		maruko_audio_output_init(&ao, &out, 0) == 0 &&
		maruko_audio_output_port(&ao) == 0);
	memset(&st, 0, sizeof(st));
	st.codec_type = AUDIO_CODEC_TYPE_OPUS;
	st.sample_rate = 48000;
	audio_codec_rtp_setup(&st.rtp, st.codec_type, st.sample_rate,
		&st.rtp_frame_ticks);
	if (rx >= 0)
		failures += mk_audio_expect_rtp("mk audio unix opus", &ao, &st, rx);
	maruko_audio_output_teardown(&ao);
	maruko_output_teardown(&out);
	if (rx >= 0)
		close(rx);
	return failures;
}

static int test_maruko_audio_udp_shared_is_rtp(void)
{
	MarukoOutput out;
	MarukoAudioOutput ao;
	MarukoAudioState st;
	char server[64];
	uint16_t port = 0;
	int failures = 0, rx;

	rx = mk_audio_udp_receiver(&port);
	CHECK("mk audio udp shared: receiver", rx >= 0);
	snprintf(server, sizeof(server), "udp://127.0.0.1:%u", (unsigned)port);
	CHECK("mk audio udp shared: video output",
		mk_audio_output(&out, server) == 0);
	CHECK("mk audio udp shared: init",
		maruko_audio_output_init(&ao, &out, 0) == 0 &&
		maruko_audio_output_port(&ao) == port);
	memset(&st, 0, sizeof(st));
	st.codec_type = AUDIO_CODEC_TYPE_RAW;
	st.sample_rate = 16000;
	audio_codec_rtp_setup(&st.rtp, st.codec_type, st.sample_rate,
		&st.rtp_frame_ticks);
	if (rx >= 0)
		failures += mk_audio_expect_rtp("mk audio udp pcm", &ao, &st, rx);
	maruko_audio_output_teardown(&ao);
	maruko_output_teardown(&out);
	if (rx >= 0)
		close(rx);
	return failures;
}

/* unix:// video with a dedicated audioPort: RTP to 127.0.0.1:<audioPort>. */
static int test_maruko_audio_dedicated_port_is_rtp(void)
{
	MarukoOutput out;
	MarukoAudioOutput ao;
	MarukoAudioState st;
	char server[80];
	uint16_t port = 0;
	int failures = 0, rx;

	rx = mk_audio_udp_receiver(&port);
	CHECK("mk audio dedicated: receiver", rx >= 0);
	snprintf(server, sizeof(server), "unix://test_mk_audio_ded_%ld",
		(long)getpid());
	CHECK("mk audio dedicated: video output",
		mk_audio_output(&out, server) == 0);
	CHECK("mk audio dedicated: init",
		maruko_audio_output_init(&ao, &out, port) == 0 &&
		maruko_audio_output_port(&ao) == port);
	memset(&st, 0, sizeof(st));
	st.codec_type = AUDIO_CODEC_TYPE_G711U;
	st.sample_rate = 8000;
	audio_codec_rtp_setup(&st.rtp, st.codec_type, st.sample_rate,
		&st.rtp_frame_ticks);
	if (rx >= 0)
		failures += mk_audio_expect_rtp("mk audio dedicated g711u", &ao,
			&st, rx);
	maruko_audio_output_teardown(&ao);
	maruko_output_teardown(&out);
	if (rx >= 0)
		close(rx);
	return failures;
}

/* A live outgoing.server change to another unix:// name must redirect
 * audio on a shared output (transport_gen cache invalidation). */
static int test_maruko_audio_retarget_follows_video(void)
{
	MarukoOutput out;
	MarukoAudioOutput ao;
	MarukoAudioState st;
	static const uint8_t payload[3] = { 1, 2, 3 };
	char name_a[64], name_b[64], server[80];
	uint8_t pkt[64];
	int failures = 0, rx_a, rx_b;

	snprintf(name_a, sizeof(name_a), "test_mk_audio_ra_%ld", (long)getpid());
	snprintf(name_b, sizeof(name_b), "test_mk_audio_rb_%ld", (long)getpid());
	rx_a = mk_audio_unix_receiver(name_a);
	rx_b = mk_audio_unix_receiver(name_b);
	CHECK("mk audio retarget: receivers", rx_a >= 0 && rx_b >= 0);
	snprintf(server, sizeof(server), "unix://%s", name_a);
	CHECK("mk audio retarget: video output",
		mk_audio_output(&out, server) == 0);
	CHECK("mk audio retarget: init",
		maruko_audio_output_init(&ao, &out, 0) == 0);
	memset(&st, 0, sizeof(st));
	st.codec_type = AUDIO_CODEC_TYPE_OPUS;
	st.sample_rate = 48000;
	audio_codec_rtp_setup(&st.rtp, st.codec_type, st.sample_rate,
		&st.rtp_frame_ticks);
	CHECK("mk audio retarget: first send",
		maruko_audio_output_send_rtp(&ao, payload, sizeof(payload),
		&st.rtp, st.rtp_frame_ticks) == 0);
	CHECK("mk audio retarget: first packet at A",
		rx_a >= 0 && recv(rx_a, pkt, sizeof(pkt), 0) == 12 + 3);
	snprintf(server, sizeof(server), "unix://%s", name_b);
	CHECK("mk audio retarget: apply server",
		maruko_output_apply_server(&out, server) == 0);
	CHECK("mk audio retarget: second send",
		maruko_audio_output_send_rtp(&ao, payload, sizeof(payload),
		&st.rtp, st.rtp_frame_ticks) == 0);
	CHECK("mk audio retarget: second packet at B",
		rx_b >= 0 && recv(rx_b, pkt, sizeof(pkt), 0) == 12 + 3);
	maruko_audio_output_teardown(&ao);
	maruko_output_teardown(&out);
	if (rx_a >= 0)
		close(rx_a);
	if (rx_b >= 0)
		close(rx_b);
	return failures;
}

/* A frame that cannot be sent (no receiver bound, or a retarget in
 * progress) still advances RTP time and sequence, like cv610_audio.c: the
 * receiver sees a gap instead of later audio shifted against video. */
static int test_maruko_audio_drop_keeps_rtp_time(void)
{
	MarukoOutput out;
	MarukoAudioOutput ao;
	RtpPacketizerState rtp;
	static const uint8_t payload[3] = { 1, 2, 3 };
	char name[64], server[80];
	int failures = 0;

	snprintf(name, sizeof(name), "test_mk_audio_none_%ld", (long)getpid());
	snprintf(server, sizeof(server), "unix://%s", name);
	CHECK("mk audio drop: video output", mk_audio_output(&out, server) == 0);
	CHECK("mk audio drop: init", maruko_audio_output_init(&ao, &out, 0) == 0);
	memset(&rtp, 0, sizeof(rtp));
	rtp.seq = 100;
	rtp.timestamp = 1000;
	CHECK("mk audio drop: no receiver fails",
		maruko_audio_output_send_rtp(&ao, payload, sizeof(payload),
		&rtp, 960) != 0);
	CHECK("mk audio drop: seq and timestamp advance",
		rtp.seq == 101 && rtp.timestamp == 1960);
	out.transport_gen++;
	CHECK("mk audio drop: torn target dropped",
		maruko_audio_output_send_rtp(&ao, payload, sizeof(payload),
		&rtp, 960) != 0 && rtp.seq == 102 && rtp.timestamp == 2920);
	out.transport_gen++;
	maruko_audio_output_teardown(&ao);
	maruko_output_teardown(&out);
	return failures;
}

int test_maruko_audio(void)
{
	int failures = 0;

	failures += test_audio_codec_rtp_setup_table();
	failures += test_audio_codec_l16_to_be();
	failures += test_maruko_audio_unix_shared_is_rtp();
	failures += test_maruko_audio_udp_shared_is_rtp();
	failures += test_maruko_audio_dedicated_port_is_rtp();
	failures += test_maruko_audio_retarget_follows_video();
	failures += test_maruko_audio_drop_keeps_rtp_time();
	return failures;
}
