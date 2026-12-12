#ifndef VENC_LIVE_H
#define VENC_LIVE_H

#include <stddef.h>
#include <stdint.h>

#include "h26x_param_sets.h"
#include "venc_httpd.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Live view for one viewer, over HTTP.
 *
 * A browser (the /liveview page) gets the picture as one endless HTTP
 * response, in one of two forms:
 *
 *   GET /api/v1/liveview.mjpeg?fps=N&q=Q   multipart/x-mixed-replace of JPEG
 *       pictures, which an <img> shows in every browser.  The pictures come
 *       from the snapshot channel, one capture each.
 *   GET /api/v1/liveview.h265              the encoder's own access units, each
 *       behind a 12-byte header, for a player that feeds them to the
 *       browser's Media Source Extensions.  The stream that is being encoded
 *       anyway: full frame rate, the text over the video, its bitrate.
 *
 * The HTTP server answers one request at a time on one thread and closes
 * the connection when the handler returns, so a response that never ends
 * cannot live there.  The handler duplicates the connection and hands it to
 * this module's own thread; the server goes on at once.
 *
 * One viewer: a new request replaces the one being served.  A viewer that
 * stops reading is dropped after the send timeout.  Nothing here ever blocks
 * the encoder's drain loop: venc_live_push_video() copies into a bounded
 * queue and drops when it is full, after which the stream resumes at the
 * next keyframe (which it asks for).
 *
 * Record header of liveview.h265, big-endian:
 *   0..3  payload length in bytes
 *   4..7  time stamp, milliseconds (wraps)
 *   8     flags: bit 0 = keyframe
 *   9     type: 0 = one access unit (Annex-B, parameter sets in front of a
 *         keyframe), 1 = information as JSON (first record:
 *         {"codec":"h265","width":W,"height":H,"fps":F})
 *   10,11 zero
 */

#define VENC_LIVE_HEADER_LEN  12
#define VENC_LIVE_REC_VIDEO   0
#define VENC_LIVE_REC_INFO    1
#define VENC_LIVE_FLAG_KEY    0x01

typedef enum {
	VENC_LIVE_MJPEG = 1,
	VENC_LIVE_H265 = 2,
} VencLiveKind;

typedef struct {
	/* One JPEG picture in a malloc'd buffer, at `quality` (1..99; 0 = the
	 * snapshot's own).  0, or a negative errno. */
	int (*jpeg_capture)(uint8_t **buf, size_t *len, uint32_t timeout_ms,
		uint32_t quality);
	void (*jpeg_free)(uint8_t *buf);
	/* Ask the encoder for a keyframe.  May be NULL. */
	int (*request_idr)(void);
} VencLiveOps;

/* Start the module's thread.  0, or a negative errno. */
int venc_live_start(const VencLiveOps *ops);

/* Drop the viewer and join the thread.  Call before the JPEG channel and
 * the encoder are torn down.  Idempotent. */
void venc_live_stop(void);

/* What the stream is, for the information record of liveview.h265. */
void venc_live_set_video_info(uint32_t width, uint32_t height, uint32_t fps);

/* Take a viewer over: duplicates client_fd, which the caller still closes.
 * fps and quality matter to MJPEG only.  0, -ENODEV when the module is not
 * running, or a negative errno. */
int venc_live_adopt(int client_fd, VencLiveKind kind, unsigned fps,
	unsigned quality);

/* Does a viewer want the encoder's frames?  One atomic load, for the drain
 * loop to skip the copy when nobody watches. */
int venc_live_wants_video(void);

/* One encoded access unit (Annex-B).  Copies it; never blocks.  `sets` are
 * put in front of a keyframe that does not start with them; may be NULL. */
void venc_live_push_video(const uint8_t *au, size_t len, int is_idr,
	uint64_t time_us, const H26xParamSets *sets);

/* {"running":..,"viewer":..,"kind":..,...} into buf; its length. */
size_t venc_live_status_json(char *buf, size_t cap);

/* Register GET /api/v1/liveview.mjpeg, /api/v1/liveview.h265,
 * /api/v1/liveview/status and the player page /liveview.  Call before the
 * "/" catch-all is registered.  0, or non-zero when a route did not fit. */
int venc_live_register(void);

/* venc_live_page.c: the player page and its muxer script (/liveview,
 * /liveview/jmuxer.min.js), called by venc_live_register(). */
int venc_live_page_register(void);

#ifdef __cplusplus
}
#endif

#endif /* VENC_LIVE_H */
