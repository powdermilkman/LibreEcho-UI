#ifndef LIBREECHO_TUNER_TRACE_H
#define LIBREECHO_TUNER_TRACE_H

/*
 * Threshold tuner trace: a detector's recent confidence scores, its recent
 * peaks and, while someone has the tuner open, the audio of each peak.
 *
 * Any detector can keep one. It reports a score for every decision it makes
 * and the threshold it compared against; the trace keeps the last
 * LE_TUNER_WINDOW_MS of scores as LE_TUNER_BUCKETS bucket maxima, and groups
 * scores at or above its floor into peaks (one per utterance or knock).
 *
 * The control centre's tuner page reads the trace from a JSON file the trace
 * writes into a runtime directory (tmpfs, so cleared on reboot), and plays the
 * peaks' audio from WAV files beside it. Files are written only while the
 * page is open: each page poll renews a watch lease of LE_TUNER_WATCH_MS.
 * Audio is captured only while the lease is live, at most LE_TUNER_PEAKS
 * clips per detector, and every clip is deleted LE_TUNER_FORGET_MS after the
 * last viewer leaves. Scores alone stay in this process's memory.
 *
 * The trace has no lock and no thread: its owner calls it from one thread.
 * All sizes are fixed; nothing is allocated.
 */

#include <stddef.h>
#include <stdint.h>

#define LE_TUNER_DEFAULT_DIR "/run/libreecho/tuner"
#define LE_TUNER_ENV "LIBREECHO_TUNER_DIR"
#define LE_TUNER_NAME_MAX 16U
#define LE_TUNER_LABEL_MAX 40U
#define LE_TUNER_CONTROL_MAX 24U
#define LE_TUNER_BUCKET_MS 200U
#define LE_TUNER_BUCKETS 600U
#define LE_TUNER_WINDOW_MS (LE_TUNER_BUCKET_MS * LE_TUNER_BUCKETS)
#define LE_TUNER_PEAKS 8U
/* 1.28 s at 16 kHz: the wake worker's own history. */
#define LE_TUNER_CLIP_SAMPLES 20480U
#define LE_TUNER_SAMPLE_RATE 16000U
#define LE_TUNER_WATCH_MS 30000U
#define LE_TUNER_FORGET_MS 300000U
#define LE_TUNER_FLUSH_MS 500U
/* A peak that never falls back under the floor is closed after this. */
#define LE_TUNER_PEAK_MAX_MS 3000U
/* Clip ids are "<name>-<sequence>". */
#define LE_TUNER_CLIP_ID_MAX (LE_TUNER_NAME_MAX + 12U)
/* Largest trace file: the reader's bound. */
#define LE_TUNER_FILE_MAX 8192U

struct le_tuner_peak {
  uint64_t t_ms;     /* monotonic time of the peak's highest score */
  float score;       /* the highest score */
  float threshold;   /* the threshold in force at that moment */
  int fired;         /* the detector accepted it */
  int clip;          /* a clip file exists for it */
  unsigned sequence; /* clip id suffix */
};

struct le_tuner_trace {
  char name[LE_TUNER_NAME_MAX];
  char label[LE_TUNER_LABEL_MAX];
  /* What the control centre changes to move the threshold, for example
   * "wake_sensitivity"; empty when it cannot be changed. */
  char control[LE_TUNER_CONTROL_MAX];
  float floor;
  float threshold, threshold_default, threshold_min, threshold_max, step;

  /* Bucket maxima in thousandths; LE_TUNER_GAP where nothing was scored. */
  uint16_t buckets[LE_TUNER_BUCKETS];
  uint64_t last_bucket; /* absolute bucket number of the newest bucket */
  int started;

  int in_peak;
  struct le_tuner_peak current;
  uint64_t peak_started_ms;
  int clip_ready; /* clip[] holds audio for current */

  struct le_tuner_peak peaks[LE_TUNER_PEAKS]; /* oldest first */
  unsigned peak_count;
  unsigned next_sequence;

  uint64_t watch_until_ms;
  uint64_t last_flush_ms;
  int files_written; /* a trace or clip file may exist on disk */

  int16_t clip[LE_TUNER_CLIP_SAMPLES];
  size_t clip_count;
};

#define LE_TUNER_GAP 0xFFFFU

const char *le_tuner_directory(void);

/* name: 1..15 of [a-z0-9]. floor in (0, 1). */
int le_tuner_trace_init(struct le_tuner_trace *trace, const char *name,
                        const char *label, float floor);

/* The threshold the detector now compares against, the value it defaults
 * to, the range the control can reach and its step. control names the
 * setting that moves it; NULL or "" for none. */
void le_tuner_trace_set_threshold(struct le_tuner_trace *trace,
                                  float threshold, float threshold_default,
                                  float threshold_min, float threshold_max,
                                  float step, const char *control);

/* Renew the watch lease: someone has the tuner open. */
void le_tuner_trace_watch(struct le_tuner_trace *trace, uint64_t now_ms);
int le_tuner_trace_watched(const struct le_tuner_trace *trace,
                           uint64_t now_ms);

/*
 * Record one score. fired is 1 when the detector accepted this decision.
 * Returns 1 when this score is the highest of a peak in progress and the
 * tuner is watched: the caller should then hand over the audio that led up
 * to it with le_tuner_trace_clip(). A closed peak's clip is written to the
 * directory here.
 */
int le_tuner_trace_score(struct le_tuner_trace *trace, const char *directory,
                         uint64_t now_ms, float score, int fired);

/* Keep the newest `count` samples (16 kHz mono) as the current peak's clip. */
void le_tuner_trace_clip(struct le_tuner_trace *trace, const int16_t *samples,
                         size_t count);

/*
 * Periodic upkeep, at least once a second: while watched, write the trace
 * file at most every LE_TUNER_FLUSH_MS; once the lease has been gone for
 * LE_TUNER_FORGET_MS, delete this trace's files. Returns -1 on a write error.
 */
int le_tuner_trace_flush(struct le_tuner_trace *trace, const char *directory,
                         uint64_t now_ms);

/* Delete this trace's files and peaks now (the Clear button, and start). */
void le_tuner_trace_forget(struct le_tuner_trace *trace,
                           const char *directory);

/* Render the trace as the JSON object the file holds. */
int le_tuner_trace_json(const struct le_tuner_trace *trace, uint64_t now_ms,
                        char *out, size_t size);

/* Shared by the reader: valid names and clip ids, and a clip's path. */
int le_tuner_name_valid(const char *name);
int le_tuner_clip_id_valid(const char *id);
int le_tuner_clip_path(const char *directory, const char *id, char *path,
                       size_t size);
int le_tuner_trace_path(const char *directory, const char *name, char *path,
                        size_t size);

#endif
