#ifndef CV610_DUAL_H
#define CV610_DUAL_H

/* CV610 dual-stream ch1: a second H.265 channel on the main stream's VPSS
 * output, sent as RTP to record.server (udp:// only).  SDK types stay out
 * of this header so venc_api.c can call it. */

#include <stdint.h>

#define CV610_DUAL_VENC_CHN 1

typedef struct {
	uint32_t width, height;  /* the main stream's: ch1 shares its VPSS output */
	uint32_t src_fps;        /* the main stream's rate */
	uint32_t fps;            /* ch1's rate, at most src_fps */
	uint32_t bitrate_kbps;
	uint32_t gop_frames;
	uint16_t max_payload;
	int connected;           /* outgoing.connectedUdp, as the main stream */
	const char *server;
} Cv610DualConfig;

/* src_chn_opaque is the ot_mpp_chn the main channel is bound to.  ch1
 * starts awake.  Returns 0, or -1 with nothing left created. */
int cv610_dual_start(const void *src_chn_opaque, const Cv610DualConfig *cfg);
/* Before the source goes away.  Safe when not started. */
void cv610_dual_stop(void);

/* Live controls; -1 when ch1 is not running or the SDK refuses. */
int cv610_dual_set_awake(int awake);
int cv610_dual_set_bitrate(uint32_t kbps);
int cv610_dual_set_gop(uint32_t frames);
int cv610_dual_request_idr(void);
/* Live outgoing.maxPayloadSize, as the main stream; 0 = the default. */
void cv610_dual_set_max_payload(uint16_t size);

#endif /* CV610_DUAL_H */
