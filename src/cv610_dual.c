/* cv610_dual.c — CV610 dual-stream ch1.
 *
 * A second H.265 CBR channel bound as one more destination on the VPSS
 * channel the main encoder consumes, the way the JPEG snapshot channel is
 * (cv610_jpeg.c): same geometry, no VPSS channel or VB pool of its own.
 * Its rate comes from the encoder's own frame-rate control (src = the main
 * stream's fps, dst = record.fps).  A drain thread sends each frame as RTP
 * to record.server, udp:// only, as Maruko's ch1.
 *
 * Asleep, the channel stays bound but stopped: a stopped bound channel
 * discards what VPSS delivers, the state the JPEG channel idles in.
 * ss_mpi_venc_start_chn() does not emit an IDR here (unlike SigmaStar's
 * StartRecvPic), so a wake resets the channel first: the reset discards
 * anything still buffered and the next picture is an IDR, which a viewer
 * joining ch1 needs.
 */

#include "cv610_dual.h"

#include "h26x_param_sets.h"
#include "hevc_rtp.h"
#include "output_socket.h"
#include "rtp_session.h"
#include "venc_config.h"

#include "ot_common.h"
#include "ot_common_venc.h"
#include "ot_common_sys.h"
#include "ss_mpi_venc.h"
#include "ss_mpi_sys_bind.h"

#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct {
	pthread_mutex_t lock;  /* the controls against each other and stop */
	/* Held by the thread from get_stream to release_stream, and by a
	 * wake's reset, so a reset never frees a stream being sent.  Never
	 * taken by stop, which joins the thread under lock. */
	pthread_mutex_t drain;
	ot_mpp_chn src;
	int created, bound, started, thread_up;
	int running;  /* __atomic: the thread's loop against stop */
	pthread_t thread;
	int venc_fd;
	int sock;
	struct sockaddr_storage dst;
	socklen_t dst_len;
	int connected;
	uint16_t max_payload;
	/* Drain thread only, after start. */
	RtpPacketizerState rtp;
	H26xParamSets params;
	HevcRtpStats stats;
	uint32_t frame_ticks;
	uint64_t last_pts;
	int sent_any;   /* the RTP clock has a frame to step from */
	int au_failed;  /* a packet of this access unit failed */
} g_d = { .lock = PTHREAD_MUTEX_INITIALIZER,
	.drain = PTHREAD_MUTEX_INITIALIZER, .sock = -1 };

static ot_mpp_chn dual_dst(void)
{
	ot_mpp_chn dst = { OT_ID_VENC, 0, CV610_DUAL_VENC_CHN };

	return dst;
}

static int dual_write(const uint8_t *header, size_t header_len,
	const uint8_t *payload1, size_t payload1_len,
	const uint8_t *payload2, size_t payload2_len, void *opaque)
{
	(void)opaque;
	/* As the main stream: after a failed packet nothing more of the
	 * access unit goes out, and its sequence number is reserved (the
	 * packetizer counts only sent packets), so a receiver sees the loss
	 * instead of a damaged picture. */
	if (g_d.au_failed)
		return -1;
	if (output_socket_send_parts(g_d.sock, &g_d.dst, g_d.dst_len,
	    g_d.connected, header, header_len, payload1, payload1_len,
	    payload2, payload2_len) == 0)
		return 0;
	g_d.au_failed = 1;
	g_d.rtp.seq++;
	return -1;
}

/* One access unit (is_by_frame), one RTP packet run with the marker on
 * its last packet.  The clock steps by the encoder's PTS before the
 * frame goes out, so the first frame after a sleep (the wake IDR) carries
 * the time that passed; no usable step (no PTS, or backwards): the
 * nominal frame. */
static void dual_send(const ot_venc_stream *stream)
{
	uint64_t pts = stream->pack_cnt ? (uint64_t)stream->pack[0].pts : 0;
	td_u32 i, last = 0;

	if (g_d.sent_any)
		g_d.rtp.timestamp += pts > g_d.last_pts && g_d.last_pts ?
			(uint32_t)(pts * 9 / 100 - g_d.last_pts * 9 / 100) :
			g_d.frame_ticks;
	g_d.sent_any = 1;
	g_d.last_pts = pts;
	g_d.au_failed = 0;

	for (i = 0; i < stream->pack_cnt; i++)
		if (stream->pack[i].len > stream->pack[i].offset)
			last = i;
	for (i = 0; i < stream->pack_cnt; i++) {
		const ot_venc_pack *p = &stream->pack[i];

		if (p->len <= p->offset)
			continue;
		(void)hevc_rtp_send_annexb(p->addr + p->offset,
			p->len - p->offset, &g_d.params, &g_d.rtp, dual_write,
			NULL, i == last,
			__atomic_load_n(&g_d.max_payload, __ATOMIC_RELAXED),
			&g_d.stats);
	}
}

static void *dual_thread(void *arg)
{
	ot_venc_pack *packs = NULL;
	td_u32 cap = 0;

	(void)arg;
	while (__atomic_load_n(&g_d.running, __ATOMIC_ACQUIRE)) {
		struct pollfd pfd = { .fd = g_d.venc_fd, .events = POLLIN };
		ot_venc_chn_status status;
		ot_venc_stream stream;

		/* Asleep, nothing arrives: the timeout only bounds how long
		 * stop waits for this thread. */
		if (poll(&pfd, 1, 200) <= 0 || !(pfd.revents & POLLIN))
			continue;
		memset(&status, 0, sizeof(status));
		if (ss_mpi_venc_query_status(CV610_DUAL_VENC_CHN, &status) !=
		    TD_SUCCESS || status.cur_packs == 0)
			continue;
		if (status.cur_packs > cap) {
			ot_venc_pack *np = realloc(packs,
				status.cur_packs * sizeof(*np));

			if (!np) {
				usleep(10000);  /* the frame stays pending */
				continue;
			}
			packs = np;
			cap = status.cur_packs;
		}
		memset(&stream, 0, sizeof(stream));
		memset(packs, 0, cap * sizeof(*packs));
		stream.pack = packs;
		stream.pack_cnt = status.cur_packs;
		pthread_mutex_lock(&g_d.drain);
		if (ss_mpi_venc_get_stream(CV610_DUAL_VENC_CHN, &stream, 0) ==
		    TD_SUCCESS) {
			dual_send(&stream);
			(void)ss_mpi_venc_release_stream(CV610_DUAL_VENC_CHN,
				&stream);
		}
		pthread_mutex_unlock(&g_d.drain);
	}
	free(packs);
	return NULL;
}

static int dual_open_socket(const char *server, int connected)
{
	VencOutputUri uri;
	VencOutputUriType transport;

	if (!server || venc_config_parse_output_uri(server, &uri) != 0 ||
	    uri.type != VENC_OUTPUT_URI_UDP) {
		fprintf(stderr, "[dual-cv610] record.server must be "
			"udp://host:port (got \"%s\")\n", server ? server : "");
		return -1;
	}
	/* outgoing.connectedUdp, as the main stream; a failed connect() falls
	 * back to sendto (g_d.connected stays 0). */
	return output_socket_configure(&g_d.sock, &g_d.dst, &g_d.dst_len,
		&transport, &uri, connected, 0, &g_d.connected);
}

static int dual_create(const Cv610DualConfig *cfg)
{
	ot_venc_chn_attr attr;
	ot_venc_start_param start;
	ot_mpp_chn dst = dual_dst();
	td_s32 ret;

	memset(&attr, 0, sizeof(attr));
	attr.venc_attr.type = OT_PT_H265;
	attr.venc_attr.max_pic_width = cfg->width;
	attr.venc_attr.max_pic_height = cfg->height;
	attr.venc_attr.buf_size = ((cfg->width * cfg->height * 3 / 4) + 63) & ~63u;
	attr.venc_attr.is_by_frame = TD_TRUE;
	attr.venc_attr.pic_width = cfg->width;
	attr.venc_attr.pic_height = cfg->height;
	attr.venc_attr.h265_attr.rcn_ref_share_buf_en = TD_TRUE;
	attr.venc_attr.h265_attr.frame_buf_ratio = 75;
	attr.rc_attr.rc_mode = OT_VENC_RC_MODE_H265_CBR;
	attr.rc_attr.h265_cbr.gop = cfg->gop_frames;
	attr.rc_attr.h265_cbr.stats_time = 1;
	attr.rc_attr.h265_cbr.src_frame_rate = cfg->src_fps;
	attr.rc_attr.h265_cbr.dst_frame_rate = cfg->fps;
	attr.rc_attr.h265_cbr.bit_rate = cfg->bitrate_kbps;
	attr.gop_attr.gop_mode = OT_VENC_GOP_MODE_NORMAL_P;
	ret = ss_mpi_venc_create_chn(CV610_DUAL_VENC_CHN, &attr);
	if (ret != TD_SUCCESS) {
		fprintf(stderr, "[dual-cv610] create_chn(%d)=0x%x\n",
			CV610_DUAL_VENC_CHN, (unsigned)ret);
		return -1;
	}
	g_d.created = 1;
	memset(&start, 0, sizeof(start));
	start.recv_pic_num = -1;
	if (ss_mpi_venc_start_chn(CV610_DUAL_VENC_CHN, &start) != TD_SUCCESS)
		return -1;
	g_d.started = 1;
	ret = ss_mpi_sys_bind(&g_d.src, &dst);
	if (ret != TD_SUCCESS) {
		fprintf(stderr, "[dual-cv610] sys_bind VPSS(%d,%d)->VENC(%d)=0x%x\n",
			(int)g_d.src.dev_id, (int)g_d.src.chn_id,
			CV610_DUAL_VENC_CHN, (unsigned)ret);
		return -1;
	}
	g_d.bound = 1;
	return 0;
}

int cv610_dual_start(const void *src_chn_opaque, const Cv610DualConfig *cfg)
{
	RtpSessionState session;

	if (!src_chn_opaque || !cfg || !cfg->fps || !cfg->src_fps ||
	    cfg->fps > cfg->src_fps || !cfg->gop_frames)
		return -1;
	g_d.src = *(const ot_mpp_chn *)src_chn_opaque;
	cv610_dual_set_max_payload(cfg->max_payload);
	if (dual_open_socket(cfg->server, cfg->connected) != 0 || dual_create(cfg) != 0) {
		cv610_dual_stop();
		return -1;
	}
	g_d.venc_fd = ss_mpi_venc_get_fd(CV610_DUAL_VENC_CHN);
	if (g_d.venc_fd < 0) {
		fprintf(stderr, "[dual-cv610] get_fd(%d) failed\n",
			CV610_DUAL_VENC_CHN);
		cv610_dual_stop();
		return -1;
	}
	rtp_session_init(&session, rtp_session_payload_type(PT_H265), cfg->fps);
	g_d.rtp.seq = session.seq;
	g_d.rtp.timestamp = session.timestamp;
	g_d.rtp.ssrc = session.ssrc;
	g_d.rtp.payload_type = session.payload_type;
	g_d.frame_ticks = session.frame_ticks;
	memset(&g_d.params, 0, sizeof(g_d.params));
	g_d.last_pts = 0;
	g_d.sent_any = 0;
	__atomic_store_n(&g_d.running, 1, __ATOMIC_RELEASE);
	if (pthread_create(&g_d.thread, NULL, dual_thread, NULL) != 0) {
		__atomic_store_n(&g_d.running, 0, __ATOMIC_RELEASE);
		cv610_dual_stop();
		return -1;
	}
	g_d.thread_up = 1;
	printf("> CV610 dual-stream ch%d %ux%u@%u CBR=%u kbit/s GOP=%uf -> %s\n",
		CV610_DUAL_VENC_CHN, cfg->width, cfg->height, cfg->fps,
		cfg->bitrate_kbps, cfg->gop_frames, cfg->server);
	return 0;
}

void cv610_dual_stop(void)
{
	ot_mpp_chn dst = dual_dst();

	pthread_mutex_lock(&g_d.lock);
	/* Stop receiving before the unbind, as the main channel's teardown;
	 * the thread keeps draining until it is joined. */
	if (g_d.started) {
		(void)ss_mpi_venc_stop_chn(CV610_DUAL_VENC_CHN);
		g_d.started = 0;
	}
	if (g_d.thread_up) {
		__atomic_store_n(&g_d.running, 0, __ATOMIC_RELEASE);
		pthread_join(g_d.thread, NULL);
		g_d.thread_up = 0;
	}
	if (g_d.bound) {
		(void)ss_mpi_sys_unbind(&g_d.src, &dst);
		g_d.bound = 0;
	}
	if (g_d.created) {
		(void)ss_mpi_venc_destroy_chn(CV610_DUAL_VENC_CHN);
		g_d.created = 0;
	}
	if (g_d.sock >= 0) {
		close(g_d.sock);
		g_d.sock = -1;
	}
	pthread_mutex_unlock(&g_d.lock);
}

int cv610_dual_set_awake(int awake)
{
	ot_venc_start_param start;
	int ret = 0;

	pthread_mutex_lock(&g_d.lock);
	if (!g_d.created) {
		ret = -1;
	} else if (awake && !g_d.started) {
		memset(&start, 0, sizeof(start));
		start.recv_pic_num = -1;
		pthread_mutex_lock(&g_d.drain);
		if (ss_mpi_venc_reset_chn(CV610_DUAL_VENC_CHN) != TD_SUCCESS ||
		    ss_mpi_venc_start_chn(CV610_DUAL_VENC_CHN, &start) !=
		    TD_SUCCESS)
			ret = -1;
		else
			g_d.started = 1;
		pthread_mutex_unlock(&g_d.drain);
	} else if (!awake && g_d.started) {
		if (ss_mpi_venc_stop_chn(CV610_DUAL_VENC_CHN) != TD_SUCCESS)
			ret = -1;
		else
			g_d.started = 0;
	}
	pthread_mutex_unlock(&g_d.lock);
	return ret;
}

void cv610_dual_set_max_payload(uint16_t size)
{
	__atomic_store_n(&g_d.max_payload, size ? size : RTP_DEFAULT_PAYLOAD,
		__ATOMIC_RELAXED);
}

static int dual_update_rc(uint32_t bitrate, uint32_t gop)
{
	ot_venc_chn_attr attr;
	int ret = -1;

	pthread_mutex_lock(&g_d.lock);
	memset(&attr, 0, sizeof(attr));
	if (g_d.created &&
	    ss_mpi_venc_get_chn_attr(CV610_DUAL_VENC_CHN, &attr) == TD_SUCCESS &&
	    attr.rc_attr.rc_mode == OT_VENC_RC_MODE_H265_CBR) {
		if (bitrate)
			attr.rc_attr.h265_cbr.bit_rate = bitrate;
		if (gop)
			attr.rc_attr.h265_cbr.gop = gop;
		if (ss_mpi_venc_set_chn_attr(CV610_DUAL_VENC_CHN, &attr) ==
		    TD_SUCCESS)
			ret = 0;
	}
	pthread_mutex_unlock(&g_d.lock);
	return ret;
}

int cv610_dual_set_bitrate(uint32_t kbps)
{
	return kbps ? dual_update_rc(kbps, 0) : -1;
}

int cv610_dual_set_gop(uint32_t frames)
{
	return frames ? dual_update_rc(0, frames) : -1;
}

int cv610_dual_request_idr(void)
{
	int ret = -1;

	pthread_mutex_lock(&g_d.lock);
	if (g_d.started &&
	    ss_mpi_venc_request_idr(CV610_DUAL_VENC_CHN, TD_TRUE) == TD_SUCCESS)
		ret = 0;
	pthread_mutex_unlock(&g_d.lock);
	return ret;
}
