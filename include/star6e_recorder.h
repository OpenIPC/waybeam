#ifndef STAR6E_RECORDER_H
#define STAR6E_RECORDER_H

#include "star6e.h"

#include <stddef.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#define RECORDER_PATH_MAX 256
#define RECORDER_DEFAULT_DIR "/mnt/mmcblk0p1"
#define RECORDER_SYNC_DEFAULT_FRAMES 900
/* Stop recording when free space drops below this threshold (bytes). */
#define RECORDER_MIN_FREE_BYTES (50ULL * 1024 * 1024)
/* Check disk space every N frames to avoid syscall overhead. */
#define RECORDER_SPACE_CHECK_INTERVAL 300

/* Highest offset this binary can write to a regular file.
 *
 * A 32-bit off_t build gets EFBIG from the kernel for any write crossing
 * 2^31-1, whatever the filesystem allows -- it is a property of the ABI, not
 * of the media, so no amount of exFAT fixes it.  Every supported target
 * carries -D_FILE_OFFSET_BITS=64 (and the musl ones are 64-bit regardless),
 * which makes this UINT64_MAX and every user of it inert.  It exists so that
 * a build which LOSES that flag degrades into more segments or a clean stop
 * instead of a file truncated mid-AU at an arbitrary byte.  Reported twice
 * on SSC338Q at exactly 2147483647 bytes, and reproduced on a FAT32 card. */
#define RECORDER_OFF_T_CEILING \
	(sizeof(off_t) >= 8 ? UINT64_MAX : (uint64_t)0x7FFFFFFFULL)

typedef enum {
	RECORDER_STOP_MANUAL = 0,
	RECORDER_STOP_DISK_FULL,
	RECORDER_STOP_WRITE_ERROR,
	/* The segment reached RECORDER_OFF_T_CEILING and could not be cut:
	 * distinct from WRITE_ERROR because nothing failed -- the recorder
	 * stopped on a frame boundary with the file intact, and the operator
	 * needs to know it was a size ceiling rather than bad media. */
	RECORDER_STOP_SIZE_LIMIT,
} Star6eRecorderStopReason;

/* Default rotation thresholds, shared by both recorders. */
#define RECORDER_DEFAULT_MAX_SECONDS  300
#define RECORDER_DEFAULT_MAX_BYTES    (500ULL * 1024 * 1024)

/* Reserve for the raw recorder's largest single write.  One access unit, and
 * unlike the TS recorder's fixed mux buffer its size is the encoder's to
 * choose -- 2 MB is comfortably above an IDR at any bitrate these SoCs reach.
 * Only ever consulted on a 32-bit off_t build, where it is insurance. */
#define RECORDER_RAW_WRITE_HEADROOM (2u * 1024u * 1024u)

/* Segment rotation policy, shared by both recorders.
 *
 * The two differ only in what a segment IS -- a .ts with fresh PAT/PMT, or a
 * raw .hevc elementary stream -- never in when to cut one.
 *
 * A segment should open on an IRAP (h265 NAL 19 IDR_W_RADL / 20 IDR_N_LP):
 * mpv, and on Star6E ffmpeg too, show nothing from a file without one.  A
 * keyframing stream brings one at every parameter-set group (measured on
 * Star6E at resilience=off: 4 of 4), so there the cut just waits for it.
 *
 * An intra-refresh stream (resilience=racing/range) never does: it emits bare
 * parameter sets (NAL 32/33/34) once per GOP, at the head of a refresh wave.
 * When a cut is due and that is what arrives, rotation asks the encoder for
 * ONE keyframe and cuts on it.  In record.mode=mirror that keyframe also goes
 * out on the live stream, which is why a split never asks twice: if none has
 * come after RECORDER_IDR_WAIT_SECONDS, the segment opens on the next wave
 * head instead, and decodes only in players that can start on one.
 *
 * If a stream somehow produces NEITHER, rotation waits, and says so once so
 * the operator is not left guessing. */
typedef struct {
	/* Config.  Zero max_bytes means "no size limit", which still cannot
	 * mean past RECORDER_OFF_T_CEILING. */
	uint32_t max_seconds;
	uint64_t max_bytes;
	/* Bytes the caller may still write after a "not yet" answer -- its
	 * largest single write.  Reserved below the off_t ceiling so that
	 * write stays on the near side of the wall. */
	uint64_t write_headroom;

	/* Per-segment counters, maintained by the caller. */
	struct timespec segment_start_time;
	uint64_t segment_bytes;

	/* When the thresholds were first seen crossed, and whether the "no cut
	 * point is coming" warning has been issued for this wait.  Both reset
	 * on every cut. */
	time_t rotation_due_since;
	int warned_no_cut_point;

	/* Asks the encoder for a keyframe on the channel that feeds this file.
	 * Called on whichever thread writes the recording.  NULL: never ask. */
	void (*request_idr)(void *ctx);
	void *request_idr_ctx;
	time_t idr_requested_at;	/* 0: this segment has not asked */
} RecorderRotation;

/* How long a split waits for the keyframe it asked for.  In whole clock
 * seconds, so at least one.  The wave head alone is no deadline: some presets
 * send one every few frames, and the writer may be that far behind. */
#define RECORDER_IDR_WAIT_SECONDS 2

/** What an access unit offers a new segment, in order of preference. */
typedef enum {
	RECORDER_CUT_NONE = 0,
	RECORDER_CUT_PARAM_SETS,
	RECORDER_CUT_IRAP,
} RecorderCut;

/** Should the caller cut a segment before writing this access unit?
 *
 *  Returns 1 only when a threshold is crossed AND this access unit is an IRAP,
 *  or a parameter-set boundary after the keyframe request went unanswered.
 *  The new segment opens on it.  Returns 0 otherwise. */
int recorder_rotation_due(RecorderRotation *rot, RecorderCut cut);

/** Reset per-segment counters after the caller has opened a new segment. */
void recorder_rotation_segment_opened(RecorderRotation *rot,
	uint64_t initial_bytes);

/** What one h265 NAL type offers a new segment. */
static inline RecorderCut recorder_nal_cut(unsigned int nal_type)
{
	if (nal_type == 19 || nal_type == 20)
		return RECORDER_CUT_IRAP;
	/* VPS/SPS/PPS: the codec config a raw segment needs in-band. */
	if (nal_type == 32 || nal_type == 33 || nal_type == 34)
		return RECORDER_CUT_PARAM_SETS;
	return RECORDER_CUT_NONE;
}

/** The best cut any NAL of an Annex-B access unit offers.
 *
 * Scans every NAL, not just the first: the SDK-pack scanners do, and an access
 * unit may legitimately lead with an AUD or a prefix SEI before its VPS. */
RecorderCut recorder_au_cut(const uint8_t *au, size_t len);

typedef struct {
	int fd;
	/* Set by start(), cleared by every stop.  Deliberately NOT cleared by
	 * segment rotation, which closes and reopens `fd` inside a single
	 * write call: `fd >= 0` answers "is a file open right now", which is
	 * false mid-rotation, while this answers "is a recording in progress",
	 * which is what a producer needs to decide whether to hand a frame
	 * over.  It is also cleared from the recorder writer thread on ENOSPC
	 * or a write error while the encode loop and the httpd thread read the
	 * descriptor.  A plain int store racing two unsynchronised loads leaves
	 * the producer pushing into a closed recorder, where the frames are
	 * discarded and counted nowhere.  Accessed atomically for that. */
	int recording;
	uint64_t bytes_written;
	uint32_t frames_written;
	uint32_t segments;            /* number of .hevc files produced */
	uint32_t sync_interval_frames;
	uint32_t frames_since_sync;
	uint32_t space_check_countdown;
	Star6eRecorderStopReason last_stop_reason;
	struct timespec start_time;
	char dir[RECORDER_PATH_MAX];
	char path[RECORDER_PATH_MAX];

	/* Segment rotation, on exactly the policy the TS recorder uses. */
	RecorderRotation rot;

	/* Guards the status-visible fields above (recording, counters,
	 * last_stop_reason, start_time, path) so a poll on the httpd thread
	 * gets ONE coherent instant instead of a mix.  bytes_written is 64-bit
	 * and these targets are ARM32, so an unsynchronised load can also tear
	 * outright; path is rewritten wholesale on a TS rotation.
	 *
	 * Held only across field updates -- NEVER across write(), open(),
	 * fdatasync() or close().  A status poll must not be able to block on
	 * the disk; that is the coupling the async writer exists to remove. */
	pthread_mutex_t status_lock;
	/* The status callback is published before the recorders are
	 * initialised on some backends, so a poll can arrive before
	 * status_lock exists.  Zero from the memset means "not yet": the
	 * snapshot reports inactive rather than locking an uninitialised
	 * mutex. */
	int status_lock_ready;
} Star6eRecorderState;

/* One coherent instant of a recorder's status, for a reader on another
 * thread.  Shared by both recorders; `segments` stays 0 for the raw one. */
typedef struct {
	int      active;
	uint64_t bytes_written;
	uint32_t frames_written;
	uint32_t segments;
	uint64_t elapsed_ms;
	Star6eRecorderStopReason last_stop_reason;
	char     path[RECORDER_PATH_MAX];
} Star6eRecorderSnapshot;

/** Milliseconds since a recorder's start_time on CLOCK_MONOTONIC.
 *  Both recorders stamp start_time at start and neither exposes elapsed
 *  through its status accessor; this keeps the two runtime backends from
 *  each rolling their own subtraction. Meaningless unless the recorder is
 *  active — callers check that first. */
static inline uint64_t star6e_recorder_elapsed_ms(const struct timespec *start)
{
	struct timespec now;
	if (!start || (start->tv_sec == 0 && start->tv_nsec == 0)) return 0;
	clock_gettime(CLOCK_MONOTONIC, &now);
	int64_t ms = (int64_t)(now.tv_sec - start->tv_sec) * 1000 +
	             (now.tv_nsec - start->tv_nsec) / 1000000;
	return ms > 0 ? (uint64_t)ms : 0;
}

/** Zero-initialize recorder state (no file open). */
void star6e_recorder_init(Star6eRecorderState *state);

/** Begin recording to a timestamped .hevc file in dir.
 *  Returns 0 on success, -1 on error.
 *  If already recording, stops the current recording first. */
int star6e_recorder_start(Star6eRecorderState *state, const char *dir);

/** Write one already-assembled Annex-B access unit to the recording file.
 *  The SoC-independent writer: same side-effect order as
 *  star6e_recorder_write_frame() — periodic disk-space check, then the
 *  write, then the counters and the sync_file_range cadence, with a
 *  truncate back to the frame boundary if the write fails part-way so the
 *  file never retains half an AU.
 *
 *  For backends that already hand over one contiguous buffer (CV610 copies
 *  the SDK's pack list into `frame` before it reaches any consumer), this is
 *  the whole recorder interface — no SDK-typed adapter is needed.
 *
 *  is_idr: 1 if this access unit is a keyframe.  Only a shortcut for segment
 *  rotation: with 0 the access unit is scanned for a cut point.
 *
 *  No-op if not currently recording.  Returns bytes written, 0 if not
 *  active, or -1 on error.  Automatically stops recording on disk full or
 *  write error. */
int star6e_recorder_write_au(Star6eRecorderState *state,
	const uint8_t *au, size_t len, int is_idr);

#if !defined(PLATFORM_MARUKO) && !defined(PLATFORM_CV610)
/** Write one encoded frame (all NAL units) to the recording file.
 *  No-op if not currently recording.  Returns bytes written, 0 if not
 *  active, or -1 on error.  Automatically stops recording on disk full
 *  or write error.
 *
 *  SigmaStar-typed, so it is compiled only where star6e_output.c is linked
 *  (the Star6E target and the host test build).  Maruko has its own adapter
 *  in maruko_recorder.c; CV610 uses star6e_recorder_write_au() directly. */
int star6e_recorder_write_frame(Star6eRecorderState *state,
	const MI_VENC_Stream_t *stream);
#endif

/** Cut a segment if the thresholds are met and this access unit is a point a
 *  new one may open on.  Closes the current file, opens the next, and returns
 *  0 whether or not it rotated; -1 if the rotation failed, having stopped the
 *  recorder.  Shared so backends with their own SDK-typed writer (Maruko) cut
 *  the same way rather than reimplementing it. */
int star6e_recorder_check_rotation(Star6eRecorderState *state,
	RecorderCut cut);

/** Stop recording: fsync and close the file.  No-op if not recording. */
void star6e_recorder_stop(Star6eRecorderState *state);

/** Return 1 if actively recording, 0 otherwise. */
int star6e_recorder_is_active(const Star6eRecorderState *state);

/* "A recording is in progress."  For this recorder that is the same *moment*
 * as is_active() — there is no rotation to open a gap — but it is the safe
 * one to ask from another thread, and it is the predicate a producer should
 * gate on so the two recorders are asked the same question.  Contrast
 * star6e_ts_recorder_is_recording(), where the two genuinely differ. */
int star6e_recorder_is_recording(const Star6eRecorderState *state);

/** Get current recording status.  Any output pointer may be NULL. */
/** Guard the status-visible fields of a Star6eRecorderState.
 *
 *  Any translation unit that mutates recording, the counters,
 *  last_stop_reason, start_time or path MUST bracket the update with these:
 *  a mutex only helps if every writer takes it, and maruko_recorder.c writes
 *  the same fields from the dual-mode ch1 thread.
 *
 *  Never wrap write(), open(), close() or fdatasync() in them -- a status
 *  poll must not be able to block on the disk. */
static inline void star6e_recorder_status_lock(Star6eRecorderState *state)
{
	if (state && state->status_lock_ready)
		pthread_mutex_lock(&state->status_lock);
}

static inline void star6e_recorder_status_unlock(Star6eRecorderState *state)
{
	if (state && state->status_lock_ready)
		pthread_mutex_unlock(&state->status_lock);
}

/** Copy one coherent instant of the recorder's status.  Safe to call from a
 *  thread other than the writer; `out` is zeroed when `state` is NULL or not
 *  yet initialised. */
void star6e_recorder_snapshot(Star6eRecorderState *state,
	Star6eRecorderSnapshot *out);

void star6e_recorder_status(const Star6eRecorderState *state,
	uint64_t *bytes_written, uint32_t *frames_written,
	const char **path, Star6eRecorderStopReason *last_stop_reason);

/** Check available space on the filesystem containing path.
 *  Returns free bytes, or 0 on error. */
uint64_t star6e_recorder_free_space(const char *path);

#endif /* STAR6E_RECORDER_H */
