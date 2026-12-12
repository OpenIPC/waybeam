/* live_stream.h — H.265 frames to one browser over HTTP.
 *
 * GET /stream.h265 answers with an endless body of records:
 *
 *     12-byte header, big-endian:
 *       0..3   payload length
 *       4..7   time in milliseconds (the camera's clock, wraps)
 *       8      flags: bit 0 = keyframe
 *       9      type: 0 = one H.265 frame (Annex-B)
 *       10,11  zero
 *     payload
 *
 * The first frame is a keyframe with its VPS, SPS and PPS in front.
 *
 * One viewer at a time: a new one takes the stream from the old.  Its
 * connection is served by this module's own thread, so the HTTP server
 * stays free.  The queue to that thread is bounded; a viewer that falls
 * behind loses all of it and starts again at the next keyframe. */

#ifndef LIVE_STREAM_H
#define LIVE_STREAM_H

#include <stddef.h>
#include <stdint.h>

#define LIVE_STREAM_HEADER_LEN 12
#define LIVE_STREAM_FLAG_KEY   0x01
#define LIVE_STREAM_REC_VIDEO  0

int live_stream_start(void);
void live_stream_stop(void);

/* Take the connection of an HTTP request over: the module works on a copy
 * of client_fd, so the HTTP server may close its own. */
int live_stream_adopt(int client_fd);

/* Is somebody watching?  Cheap; frames need not be put together when not. */
int live_stream_wants_video(void);

/* Is the viewer waiting for a keyframe (new, or it fell behind)? */
int live_stream_needs_key(void);

/* Hand one frame over.  `au` is malloc'd and now the module's. */
void live_stream_push(uint8_t *au, size_t len, int key, uint32_t ts_ms);

/* The fields of a JSON object, without the braces. */
size_t live_stream_status(char *buf, size_t cap);

/* How often a keyframe may be asked of the encoder: at once after a calm
 * time, then with a gap that doubles from LIVE_IDR_GAP_MIN_MS to
 * LIVE_IDR_GAP_MAX_MS while the asking goes on, whoever the viewer is. */
#define LIVE_IDR_GAP_MIN_MS  1000u
#define LIVE_IDR_GAP_MAX_MS  8000u
#define LIVE_IDR_CALM_MS     10000u

typedef struct {
	uint64_t last_ms;
	uint32_t gap_ms;
	int asked;
} LiveIdrPace;

/* Returns 1, and counts the asking, when a keyframe may be asked now. */
int live_idr_due(LiveIdrPace *p, uint64_t now_ms);

#endif /* LIVE_STREAM_H */
