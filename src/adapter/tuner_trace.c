#define _POSIX_C_SOURCE 200809L

#include "tuner_trace.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

#define TUNER_PATH_MAX 256U

const char *le_tuner_directory(void) {
  const char *value = getenv(LE_TUNER_ENV);

  return value && value[0] ? value : LE_TUNER_DEFAULT_DIR;
}

int le_tuner_name_valid(const char *name) {
  size_t i;

  if (!name || !name[0])
    return 0;
  for (i = 0; name[i]; ++i) {
    if (i + 1U >= LE_TUNER_NAME_MAX)
      return 0;
    if (!((name[i] >= 'a' && name[i] <= 'z') ||
          (name[i] >= '0' && name[i] <= '9')))
      return 0;
  }
  return 1;
}

int le_tuner_clip_id_valid(const char *id) {
  char name[LE_TUNER_NAME_MAX];
  const char *dash;
  size_t length, i;

  if (!id || !(dash = strchr(id, '-')))
    return 0;
  length = (size_t)(dash - id);
  if (length == 0 || length >= sizeof(name))
    return 0;
  memcpy(name, id, length);
  name[length] = '\0';
  if (!le_tuner_name_valid(name) || !dash[1])
    return 0;
  for (i = 1; dash[i]; ++i)
    if (i > 10U || dash[i] < '0' || dash[i] > '9')
      return 0;
  return 1;
}

static int directory_ok(const char *directory) {
  return directory && directory[0] && strlen(directory) < TUNER_PATH_MAX - 40U;
}

int le_tuner_clip_path(const char *directory, const char *id, char *path,
                       size_t size) {
  int written;

  if (!directory_ok(directory) || !le_tuner_clip_id_valid(id))
    return -1;
  written = snprintf(path, size, "%s/%s.wav", directory, id);
  return written < 0 || (size_t)written >= size ? -1 : 0;
}

int le_tuner_trace_path(const char *directory, const char *name, char *path,
                        size_t size) {
  int written;

  if (!directory_ok(directory) || !le_tuner_name_valid(name))
    return -1;
  written = snprintf(path, size, "%s/%s.json", directory, name);
  return written < 0 || (size_t)written >= size ? -1 : 0;
}

int le_tuner_trace_init(struct le_tuner_trace *trace, const char *name,
                        const char *label, float floor) {
  unsigned i;

  if (!trace || !le_tuner_name_valid(name) || !(floor > 0.0f && floor < 1.0f))
    return -1;
  memset(trace, 0, sizeof(*trace));
  snprintf(trace->name, sizeof(trace->name), "%s", name);
  snprintf(trace->label, sizeof(trace->label), "%s", label ? label : name);
  trace->floor = floor;
  trace->threshold = trace->threshold_default = 0.5f;
  trace->threshold_min = 0.0f;
  trace->threshold_max = 1.0f;
  trace->step = 0.001f;
  for (i = 0; i < LE_TUNER_BUCKETS; ++i)
    trace->buckets[i] = LE_TUNER_GAP;
  return 0;
}

void le_tuner_trace_set_threshold(struct le_tuner_trace *trace,
                                  float threshold, float threshold_default,
                                  float threshold_min, float threshold_max,
                                  float step, const char *control) {
  if (!trace)
    return;
  trace->threshold = threshold;
  trace->threshold_default = threshold_default;
  trace->threshold_min = threshold_min;
  trace->threshold_max = threshold_max;
  trace->step = step > 0.0f ? step : 0.001f;
  snprintf(trace->control, sizeof(trace->control), "%s",
           control ? control : "");
}

void le_tuner_trace_watch(struct le_tuner_trace *trace, uint64_t now_ms) {
  if (trace)
    trace->watch_until_ms = now_ms + LE_TUNER_WATCH_MS;
}

int le_tuner_trace_watched(const struct le_tuner_trace *trace,
                           uint64_t now_ms) {
  return trace && trace->watch_until_ms > now_ms;
}

/* Move the newest bucket up to now, leaving gaps for buckets with no score. */
static void advance(struct le_tuner_trace *trace, uint64_t now_ms) {
  uint64_t bucket = now_ms / LE_TUNER_BUCKET_MS, b;

  if (!trace->started) {
    trace->started = 1;
    trace->last_bucket = bucket;
    trace->buckets[bucket % LE_TUNER_BUCKETS] = LE_TUNER_GAP;
    return;
  }
  if (bucket <= trace->last_bucket)
    return;
  if (bucket - trace->last_bucket >= LE_TUNER_BUCKETS) {
    for (b = 0; b < LE_TUNER_BUCKETS; ++b)
      trace->buckets[b] = LE_TUNER_GAP;
  } else {
    for (b = trace->last_bucket + 1U; b <= bucket; ++b)
      trace->buckets[b % LE_TUNER_BUCKETS] = LE_TUNER_GAP;
  }
  trace->last_bucket = bucket;
}

static void wav_header(unsigned char header[44], size_t count) {
  uint32_t data = (uint32_t)(count * 2U), riff = data + 36U;
  uint32_t rate = LE_TUNER_SAMPLE_RATE, bytes = LE_TUNER_SAMPLE_RATE * 2U;

  memcpy(header, "RIFF", 4);
  header[4] = (unsigned char)riff;
  header[5] = (unsigned char)(riff >> 8);
  header[6] = (unsigned char)(riff >> 16);
  header[7] = (unsigned char)(riff >> 24);
  memcpy(header + 8, "WAVEfmt ", 8);
  header[16] = 16;
  header[17] = header[18] = header[19] = 0;
  header[20] = 1; /* PCM */
  header[21] = 0;
  header[22] = 1; /* mono */
  header[23] = 0;
  header[24] = (unsigned char)rate;
  header[25] = (unsigned char)(rate >> 8);
  header[26] = (unsigned char)(rate >> 16);
  header[27] = (unsigned char)(rate >> 24);
  header[28] = (unsigned char)bytes;
  header[29] = (unsigned char)(bytes >> 8);
  header[30] = (unsigned char)(bytes >> 16);
  header[31] = (unsigned char)(bytes >> 24);
  header[32] = 2;
  header[33] = 0;
  header[34] = 16;
  header[35] = 0;
  memcpy(header + 36, "data", 4);
  header[40] = (unsigned char)data;
  header[41] = (unsigned char)(data >> 8);
  header[42] = (unsigned char)(data >> 16);
  header[43] = (unsigned char)(data >> 24);
}

static int write_all(int fd, const void *data, size_t length) {
  const unsigned char *bytes = data;

  while (length) {
    ssize_t n = write(fd, bytes, length);

    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return -1;
    bytes += n;
    length -= (size_t)n;
  }
  return 0;
}

static int ensure_directory(const char *directory) {
  struct stat st;

  if (mkdir(directory, 0700) != 0 && errno != EEXIST)
    return -1;
  if (lstat(directory, &st) != 0 || !S_ISDIR(st.st_mode))
    return -1;
  return 0;
}

/* Temp file + rename, mode 0600: a reader never sees half a file. */
static int replace_file(const char *path, const void *head, size_t head_size,
                        const void *body, size_t body_size) {
  char temporary[TUNER_PATH_MAX + 8];
  int fd, failed;

  if (snprintf(temporary, sizeof(temporary), "%s.tmp", path) >=
      (int)sizeof(temporary))
    return -1;
  (void)unlink(temporary);
  fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
            0600);
  if (fd < 0)
    return -1;
  failed = (head_size && write_all(fd, head, head_size) < 0) ||
           (body_size && write_all(fd, body, body_size) < 0);
  if (close(fd) != 0)
    failed = 1;
  if (failed || rename(temporary, path) != 0) {
    (void)unlink(temporary);
    return -1;
  }
  return 0;
}

static void remove_clip(const struct le_tuner_trace *trace,
                        const char *directory, unsigned sequence) {
  char id[LE_TUNER_CLIP_ID_MAX], path[TUNER_PATH_MAX];

  snprintf(id, sizeof(id), "%s-%u", trace->name, sequence);
  if (le_tuner_clip_path(directory, id, path, sizeof(path)) == 0)
    (void)unlink(path);
}

static void close_peak(struct le_tuner_trace *trace, const char *directory,
                       uint64_t now_ms) {
  struct le_tuner_peak peak = trace->current;

  trace->in_peak = 0;
  peak.sequence = trace->next_sequence++;
  peak.clip = 0;
  if (trace->clip_ready && trace->clip_count &&
      le_tuner_trace_watched(trace, now_ms) && directory_ok(directory) &&
      ensure_directory(directory) == 0) {
    char id[LE_TUNER_CLIP_ID_MAX], path[TUNER_PATH_MAX];
    unsigned char header[44];

    snprintf(id, sizeof(id), "%s-%u", trace->name, peak.sequence);
    wav_header(header, trace->clip_count);
    if (le_tuner_clip_path(directory, id, path, sizeof(path)) == 0 &&
        replace_file(path, header, sizeof(header), trace->clip,
                     trace->clip_count * sizeof(trace->clip[0])) == 0) {
      peak.clip = 1;
      trace->files_written = 1;
    }
  }
  trace->clip_ready = 0;
  trace->clip_count = 0;
  if (trace->peak_count == LE_TUNER_PEAKS) {
    if (trace->peaks[0].clip)
      remove_clip(trace, directory, trace->peaks[0].sequence);
    memmove(trace->peaks, trace->peaks + 1,
            sizeof(trace->peaks[0]) * (LE_TUNER_PEAKS - 1U));
    --trace->peak_count;
  }
  trace->peaks[trace->peak_count++] = peak;
}

int le_tuner_trace_score(struct le_tuner_trace *trace, const char *directory,
                         uint64_t now_ms, float score, int fired) {
  uint16_t value;
  uint16_t *bucket;

  if (!trace)
    return 0;
  if (!(score >= 0.0f))
    score = 0.0f;
  if (score > 1.0f)
    score = 1.0f;
  advance(trace, now_ms);
  value = (uint16_t)(score * 1000.0f + 0.5f);
  bucket = &trace->buckets[trace->last_bucket % LE_TUNER_BUCKETS];
  if (*bucket == LE_TUNER_GAP || value > *bucket)
    *bucket = value;

  if (trace->in_peak &&
      (score < trace->floor ||
       now_ms - trace->peak_started_ms >= LE_TUNER_PEAK_MAX_MS)) {
    if (fired)
      trace->current.fired = 1;
    close_peak(trace, directory, now_ms);
    return 0;
  }
  if (score < trace->floor)
    return 0;
  if (!trace->in_peak) {
    trace->in_peak = 1;
    trace->peak_started_ms = now_ms;
    memset(&trace->current, 0, sizeof(trace->current));
    trace->current.score = -1.0f;
    trace->clip_ready = 0;
    trace->clip_count = 0;
  }
  if (fired)
    trace->current.fired = 1;
  if (score > trace->current.score) {
    trace->current.score = score;
    trace->current.t_ms = now_ms;
    trace->current.threshold = trace->threshold;
    return le_tuner_trace_watched(trace, now_ms);
  }
  return 0;
}

void le_tuner_trace_clip(struct le_tuner_trace *trace, const int16_t *samples,
                         size_t count) {
  if (!trace || !trace->in_peak || !samples)
    return;
  if (count > LE_TUNER_CLIP_SAMPLES) {
    samples += count - LE_TUNER_CLIP_SAMPLES;
    count = LE_TUNER_CLIP_SAMPLES;
  }
  memcpy(trace->clip, samples, count * sizeof(samples[0]));
  trace->clip_count = count;
  trace->clip_ready = count > 0;
}

static int append(char *out, size_t size, size_t *used, const char *format,
                  ...) {
  va_list args;
  int written;

  if (*used >= size)
    return -1;
  va_start(args, format);
  written = vsnprintf(out + *used, size - *used, format, args);
  va_end(args);
  if (written < 0 || (size_t)written >= size - *used)
    return -1;
  *used += (size_t)written;
  return 0;
}

int le_tuner_trace_json(const struct le_tuner_trace *trace, uint64_t now_ms,
                        char *out, size_t size) {
  size_t used = 0;
  unsigned i;
  uint64_t first;

  if (!trace || !out || !size)
    return -1;
  /* name, label and control are validated or fixed by the daemon: the label
   * comes from a model manifest name, which le_wake_model_label limits to
   * [A-Za-z0-9 ._-]. Escape quotes and backslashes anyway. */
  if (append(out, size, &used, "{\"name\":\"%s\",\"label\":\"", trace->name))
    return -1;
  for (i = 0; trace->label[i]; ++i) {
    char c = trace->label[i];

    if ((unsigned char)c < 0x20)
      continue;
    if (append(out, size, &used, (c == '"' || c == '\\') ? "\\%c" : "%c", c))
      return -1;
  }
  if (append(out, size, &used,
             "\",\"control\":\"%s\",\"now_ms\":%llu,\"bucket_ms\":%u,"
             "\"watching\":%s,\"floor\":%.3f,\"threshold\":%.4f,"
             "\"default\":%.4f,\"min\":%.4f,\"max\":%.4f,\"step\":%.4f,"
             "\"scores\":[",
             trace->control, (unsigned long long)now_ms, LE_TUNER_BUCKET_MS,
             le_tuner_trace_watched(trace, now_ms) ? "true" : "false",
             trace->floor, trace->threshold, trace->threshold_default,
             trace->threshold_min, trace->threshold_max, trace->step))
    return -1;
  /* Oldest first, ending with the bucket that holds now. */
  {
    uint64_t newest = now_ms / LE_TUNER_BUCKET_MS;

    first = newest + 1U - LE_TUNER_BUCKETS;
    for (i = 0; i < LE_TUNER_BUCKETS; ++i) {
      uint64_t b = first + i;
      int value = -1;

      if (trace->started && b <= trace->last_bucket &&
          trace->last_bucket - b < LE_TUNER_BUCKETS &&
          trace->buckets[b % LE_TUNER_BUCKETS] != LE_TUNER_GAP)
        value = trace->buckets[b % LE_TUNER_BUCKETS];
      if (append(out, size, &used, i ? ",%d" : "%d", value))
        return -1;
    }
  }
  if (append(out, size, &used, "],\"peaks\":["))
    return -1;
  for (i = 0; i < trace->peak_count; ++i) {
    const struct le_tuner_peak *peak = &trace->peaks[i];

    if (append(out, size, &used,
               "%s{\"t_ms\":%llu,\"score\":%.4f,\"threshold\":%.4f,"
               "\"fired\":%s,\"clip\":",
               i ? "," : "", (unsigned long long)peak->t_ms, peak->score,
               peak->threshold, peak->fired ? "true" : "false"))
      return -1;
    if (peak->clip ? append(out, size, &used, "\"%s-%u\"}", trace->name,
                            peak->sequence)
                   : append(out, size, &used, "null}"))
      return -1;
  }
  return append(out, size, &used, "]}");
}

/* One static render buffer: every trace of a process is flushed from the
 * same thread. */
int le_tuner_trace_flush(struct le_tuner_trace *trace, const char *directory,
                         uint64_t now_ms) {
  static char text[LE_TUNER_FILE_MAX];
  char path[TUNER_PATH_MAX];
  int length;

  if (!trace || !directory_ok(directory))
    return -1;
  if (!le_tuner_trace_watched(trace, now_ms)) {
    if (trace->files_written &&
        now_ms >= trace->watch_until_ms + LE_TUNER_FORGET_MS)
      le_tuner_trace_forget(trace, directory);
    return 0;
  }
  if (trace->last_flush_ms && now_ms - trace->last_flush_ms < LE_TUNER_FLUSH_MS)
    return 0;
  trace->last_flush_ms = now_ms;
  advance(trace, now_ms);
  if (le_tuner_trace_json(trace, now_ms, text, sizeof(text)) < 0)
    return -1;
  length = (int)strlen(text);
  if (ensure_directory(directory) < 0 ||
      le_tuner_trace_path(directory, trace->name, path, sizeof(path)) < 0 ||
      replace_file(path, text, (size_t)length, NULL, 0) < 0)
    return -1;
  trace->files_written = 1;
  return 0;
}

void le_tuner_trace_forget(struct le_tuner_trace *trace,
                           const char *directory) {
  char path[TUNER_PATH_MAX];
  unsigned i;

  if (!trace)
    return;
  if (directory_ok(directory)) {
    DIR *listing = opendir(directory);
    size_t length = strlen(trace->name);

    for (i = 0; i < trace->peak_count; ++i)
      if (trace->peaks[i].clip)
        remove_clip(trace, directory, trace->peaks[i].sequence);
    /* Also any clip an earlier run of this daemon left behind. */
    if (listing) {
      struct dirent *entry;

      while ((entry = readdir(listing)) != NULL) {
        char id[LE_TUNER_CLIP_ID_MAX + 8];
        size_t n = strlen(entry->d_name);

        if (n > 4U && n - 4U < sizeof(id) &&
            !strncmp(entry->d_name, trace->name, length) &&
            entry->d_name[length] == '-' &&
            !strcmp(entry->d_name + n - 4U, ".wav")) {
          memcpy(id, entry->d_name, n - 4U);
          id[n - 4U] = '\0';
          if (le_tuner_clip_id_valid(id) &&
              le_tuner_clip_path(directory, id, path, sizeof(path)) == 0)
            (void)unlink(path);
        }
      }
      closedir(listing);
    }
    if (le_tuner_trace_path(directory, trace->name, path, sizeof(path)) == 0)
      (void)unlink(path);
  }
  /* A peak's metadata holds no audio, but it goes with its clip. */
  trace->peak_count = 0;
  trace->in_peak = 0;
  trace->clip_ready = 0;
  trace->clip_count = 0;
  trace->files_written = 0;
  trace->last_flush_ms = 0;
}
