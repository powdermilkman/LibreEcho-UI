/*
 * Threshold tuner trace: score buckets, peaks, the watch lease that gates
 * audio, the peak ring and forgetting.
 */
#define _POSIX_C_SOURCE 200809L

#include "adapter/tuner_trace.h"
#include "json.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char directory[256];
static char json[LE_TUNER_FILE_MAX];

static int exists(const char *name) {
  char path[512];
  struct stat st;

  snprintf(path, sizeof(path), "%s/%s", directory, name);
  return stat(path, &st) == 0;
}

static long file_size(const char *name) {
  char path[512];
  struct stat st;

  snprintf(path, sizeof(path), "%s/%s", directory, name);
  return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

/* One peak: rises over the floor to `top`, then falls back under it. */
static void peak(struct le_tuner_trace *t, uint64_t *now, float top,
                 int fired, const int16_t *audio) {
  float rise[] = {0.35f, top, 0.6f, 0.05f};
  unsigned i;

  for (i = 0; i < 4; ++i) {
    *now += 80;
    if (le_tuner_trace_score(t, directory, *now, rise[i],
                             fired && rise[i] == top) == 1)
      le_tuner_trace_clip(t, audio, LE_TUNER_CLIP_SAMPLES);
  }
  *now += 1000;
}

int main(void) {
  static struct le_tuner_trace t;
  static int16_t audio[LE_TUNER_CLIP_SAMPLES];
  uint64_t now = 1000000;
  unsigned i;
  char template[] = "/tmp/le-tuner-XXXXXX";

  assert(mkdtemp(template));
  snprintf(directory, sizeof(directory), "%s/tuner", template);
  for (i = 0; i < LE_TUNER_CLIP_SAMPLES; ++i)
    audio[i] = (int16_t)(i % 200);

  /* Names and clip ids are the only things that reach a path. */
  assert(le_tuner_name_valid("wake") && le_tuner_name_valid("wake2"));
  assert(!le_tuner_name_valid("") && !le_tuner_name_valid("Wake") &&
         !le_tuner_name_valid("../x") && !le_tuner_name_valid("a-b") &&
         !le_tuner_name_valid("abcdefghijklmnop"));
  assert(le_tuner_clip_id_valid("wake-0") && le_tuner_clip_id_valid("stop-42"));
  assert(!le_tuner_clip_id_valid("wake-") && !le_tuner_clip_id_valid("wake") &&
         !le_tuner_clip_id_valid("-1") && !le_tuner_clip_id_valid("wake-1a") &&
         !le_tuner_clip_id_valid("..-1") && !le_tuner_clip_id_valid("wake-1/2"));
  assert(le_tuner_trace_init(&t, "Bad", "x", 0.3f) < 0);
  assert(le_tuner_trace_init(&t, "wake", "x", 0.0f) < 0);

  assert(le_tuner_trace_init(&t, "wake", "Hey \"Subtlety\"", 0.3f) == 0);
  le_tuner_trace_set_threshold(&t, 0.9f, 0.97f, 0.77f, 0.99f, 0.004f,
                               "wake_sensitivity");

  /* Unwatched: scores and peaks are kept, but nothing reaches the disk. */
  peak(&t, &now, 0.8f, 0, audio);
  assert(t.peak_count == 1 && !t.peaks[0].clip);
  assert(t.peaks[0].score > 0.79f && t.peaks[0].threshold > 0.89f);
  assert(le_tuner_trace_flush(&t, directory, now) == 0);
  assert(!exists("wake.json"));

  /* Watched: the peak's audio is written, and the trace file appears. */
  le_tuner_trace_watch(&t, now);
  peak(&t, &now, 0.95f, 1, audio);
  assert(t.peak_count == 2 && t.peaks[1].clip && t.peaks[1].fired);
  assert(file_size("wake-1.wav") == 44 + (long)LE_TUNER_CLIP_SAMPLES * 2);
  assert(le_tuner_trace_flush(&t, directory, now) == 0);
  assert(exists("wake.json"));
  {
    FILE *file;
    size_t n;
    char path[512];

    snprintf(path, sizeof(path), "%s/wake.json", directory);
    file = fopen(path, "rb");
    assert(file);
    n = fread(json, 1, sizeof(json) - 1, file);
    fclose(file);
    json[n] = 0;
    assert(json_valid_object(json, n));
    assert(strstr(json, "\"label\":\"Hey \\\"Subtlety\\\"\""));
    assert(strstr(json, "\"control\":\"wake_sensitivity\""));
    assert(strstr(json, "\"clip\":\"wake-1\"") && strstr(json, "\"clip\":null"));
    assert(strstr(json, "\"watching\":true"));
    assert(strstr(json, "\"fired\":true"));
  }

  /* The newest bucket holds the highest score in it, in thousandths. */
  {
    struct le_tuner_trace s;

    assert(le_tuner_trace_init(&s, "stop", NULL, 0.3f) == 0);
    (void)le_tuner_trace_score(&s, directory, 5000, 0.2f, 0);
    (void)le_tuner_trace_score(&s, directory, 5050, 0.45f, 0);
    (void)le_tuner_trace_score(&s, directory, 5100, 0.1f, 0);
    assert(le_tuner_trace_json(&s, 5100, json, sizeof(json)) == 0);
    assert(strstr(json, ",-1,450]"));
    /* An hour of silence leaves gaps, not stale scores. */
    assert(le_tuner_trace_json(&s, 5100 + 3600000, json, sizeof(json)) == 0);
    assert(!strstr(json, ",450") && strstr(json, "\"score\":0.4500"));
    assert(json_valid_object(json, strlen(json)));
  }

  /* The ring keeps LE_TUNER_PEAKS peaks and deletes an evicted peak's clip. */
  for (i = 0; i < LE_TUNER_PEAKS; ++i) {
    le_tuner_trace_watch(&t, now);
    peak(&t, &now, 0.5f + 0.01f * (float)i, 0, audio);
  }
  assert(t.peak_count == LE_TUNER_PEAKS);
  assert(!exists("wake-1.wav"));
  assert(exists("wake-9.wav"));

  /* A peak that never falls back is closed after LE_TUNER_PEAK_MAX_MS. */
  {
    unsigned before = t.next_sequence;

    for (i = 0; i < 60; ++i) {
      now += 80;
      (void)le_tuner_trace_score(&t, directory, now, 0.5f, 0);
    }
    assert(t.next_sequence > before);
  }

  /* After the lease lapses for LE_TUNER_FORGET_MS, everything is deleted. */
  now = t.watch_until_ms + LE_TUNER_FORGET_MS - 1;
  assert(le_tuner_trace_flush(&t, directory, now) == 0);
  assert(exists("wake.json") && exists("wake-9.wav"));
  now += 2;
  assert(le_tuner_trace_flush(&t, directory, now) == 0);
  assert(!exists("wake.json") && !exists("wake-9.wav"));
  assert(t.peak_count == 0);

  /* forget also removes clips left by an earlier run. */
  {
    char path[512];
    FILE *file;

    snprintf(path, sizeof(path), "%s/wake-77.wav", directory);
    file = fopen(path, "wb");
    assert(file);
    fclose(file);
    le_tuner_trace_forget(&t, directory);
    assert(!exists("wake-77.wav"));
  }

  rmdir(directory);
  rmdir(template);
  printf("test_tuner_trace: all cases passed\n");
  return 0;
}
