#ifndef STAR6E_TS_RECORDER_H
#define STAR6E_TS_RECORDER_H

#include "audio_ring.h"
#include "star6e.h"
#include "star6e_recorder.h"
#include "ts_mux.h"

#include <stddef.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

/* Default rotation thresholds -- recorder-facing spellings of the shared
 * ones, so both recorders cannot drift apart on the defaults. */
#define TS_RECORDER_DEFAULT_MAX_SECONDS  RECORDER_DEFAULT_MAX_SECONDS
#define TS_RECORDER_DEFAULT_MAX_BYTES    RECORDER_DEFAULT_MAX_BYTES

typedef struct {
	int fd;
	/* Set by start(), cleared by every stop.  Deliberately NOT touched by
	 * segment rotation, which closes and reopens `fd` inside a single
	 * write_video() call.  `fd >= 0` therefore answers "is a file open
	 * right now", which is false mid-rotation; this answers "is a
	 * recording in progress", which is what a producer needs to decide
	 * whether to hand a frame over.  Read from the encode loop while the
	 * writer thread rotates, so it is accessed atomically. */
	int recording;
	uint64_t bytes_written;
	uint32_t frames_written;
	uint32_t segments;            /* number of .ts files produced */
	uint32_t sync_interval_frames;
	uint32_t frames_since_sync;
	uint32_t space_check_countdown;
	Star6eRecorderStopReason last_stop_reason;
	struct timespec start_time;
	char dir[RECORDER_PATH_MAX];
	char path[RECORDER_PATH_MAX];

	/* TS mux state */
	TsMuxState mux;

	/* Audio ring (owned by caller, may be NULL) */
	AudioRing *audio_ring;

	/* Segment rotation: thresholds, per-segment counters and the IDR ask.
	 * Shared verbatim with the raw recorder -- see RecorderRotation in
	 * star6e_recorder.h.  This recorder supplies only the cut itself
	 * (fdatasync, close, open a .ts with fresh PAT/PMT). */
	RecorderRotation rot;

	/* Guards the status-visible fields (recording, counters, segments,
	 * last_stop_reason, start_time, path) so a poll on the httpd thread
	 * gets ONE coherent instant.  bytes_written is 64-bit on ARM32 targets
	 * and `path` is rewritten wholesale on every rotation, so neither is
	 * the "single word written by one thread" the old comment assumed.
	 *
	 * Held only across field updates -- NEVER across write(), open(),
	 * fdatasync() or close(). */
	pthread_mutex_t status_lock;
	int status_lock_ready;   /* 0 until _init(): see star6e_recorder.h */
} Star6eTsRecorderState;

/** Zero-initialize TS recorder state.
 *  audio_codec selects how audio is muxed in TS: TS_AUDIO_CODEC_PCM_S302M
 *  packs raw s16le samples; TS_AUDIO_CODEC_OPUS expects pre-encoded Opus
 *  access units pushed into the audio ring. */
void star6e_ts_recorder_init(Star6eTsRecorderState *state,
	uint32_t audio_rate, uint8_t audio_channels, uint8_t audio_codec);

/** Begin recording to a timestamped .ts file.  Returns 0 on success. */
int star6e_ts_recorder_start(Star6eTsRecorderState *state, const char *dir,
	AudioRing *audio_ring);

/** Write one video frame (with interleaved audio from ring).
 *  is_idr: 1 if this frame is a keyframe.
 *  Returns bytes written, 0 if inactive, -1 on error. */
int star6e_ts_recorder_write_video(Star6eTsRecorderState *state,
	const uint8_t *video_data, size_t video_len,
	uint64_t pts_90khz, int is_idr);

/** Stop recording: fsync and close. */
void star6e_ts_recorder_stop(Star6eTsRecorderState *state);

/** Return 1 if actively recording. */
int star6e_ts_recorder_is_active(const Star6eTsRecorderState *state);

/* "A recording is in progress", as opposed to is_active()'s "a segment file
 * is open at this instant".  The two differ for the duration of a rotation,
 * which runs on the recorder writer thread and holds fd == -1 across
 * fdatasync/close/open — tens to hundreds of ms on an SD card. */
int star6e_ts_recorder_is_recording(const Star6eTsRecorderState *state);

/* Is a recording still meant to be running?
 *
 * The producer gate is the writer HANDLE, not this: the writer exists for
 * exactly as long as the recording it feeds, so a rotation is invisible to it.
 * What every backend's drain loop asks this once per frame is the opposite
 * question — has the recorder stopped ITSELF?  A recorder that hits ENOSPC or
 * a write error does so on the writer thread, and nothing but the drain loop
 * is positioned to notice and tear the writer down.
 *
 * Which makes rotation-transparency load-bearing in a new way: this must NOT
 * go false during a rotation, or the drain loop would end a healthy recording
 * once per segment.  It lives here, in a header the host suite links, so that
 * property is testable and cannot drift between the three call sites. */
static inline int star6e_record_wants_frame(const Star6eTsRecorderState *ts,
	const Star6eRecorderState *hevc)
{
	return star6e_ts_recorder_is_recording(ts) ||
		star6e_recorder_is_recording(hevc);
}

/* Stack for any thread that drains a VENC channel straight into the TS
 * recorder: star6e_ts_recorder_write_stream() on Star6E, and its per-backend
 * twin maruko_ts_recorder_write_stream() on Maruko (the Star6E adapter itself
 * is compiled out there, but carries the identical buffer).
 *
 * That path holds nal_buf[512 KB] and then calls write_video(), which holds
 * ts_buf[3000 * 188] = 551 KB — both live at once, ~1.06 MB.  That is why it
 * is larger than VENC_REC_WRITER_STACK_BYTES: the writer thread only ever
 * reaches write_video, this path reaches both.
 *
 * Maruko (arm-openipc-linux-musleabihf) and CV610 (musleabi) are musl
 * targets, whose pthread default is 128 KB, so a default-stack thread on this
 * path smashes on its first recorded frame.  Star6E is gnueabihf/glibc and
 * gets 8 MB by default, which is why this went unnoticed there — and why a
 * host test cannot catch it either.  Lazily committed: costs nothing idle. */
#define STAR6E_TS_RECORDER_STREAM_STACK_BYTES (2u * 1024u * 1024u)

/** Get recording status. Any output pointer may be NULL. */
/** Copy one coherent instant of the recorder's status.  Safe to call from a
 *  thread other than the writer; `out` is zeroed when `state` is NULL or not
 *  yet initialised. */
void star6e_ts_recorder_snapshot(Star6eTsRecorderState *state,
	Star6eRecorderSnapshot *out);

void star6e_ts_recorder_status(const Star6eTsRecorderState *state,
	uint64_t *bytes_written, uint32_t *frames_written,
	uint32_t *segments, const char **path,
	Star6eRecorderStopReason *last_stop_reason);

#if !defined(PLATFORM_MARUKO) && !defined(PLATFORM_CV610)
/** Convenience: extract NAL data from MI_VENC_Stream_t and write as TS.
 *  Handles IDR detection and PTS from CLOCK_MONOTONIC.
 *  No-op if not active.
 *
 *  SigmaStar-typed, so it is compiled only where star6e_output.c is linked
 *  (the Star6E target and the host test build).  Maruko has
 *  maruko_ts_recorder_write_stream(); CV610 already holds a contiguous AU and
 *  calls star6e_ts_recorder_write_video() directly. */
int star6e_ts_recorder_write_stream(Star6eTsRecorderState *state,
	const MI_VENC_Stream_t *stream);
#endif

#endif /* STAR6E_TS_RECORDER_H */
