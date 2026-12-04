/*
 * Wake decoding: the microWakeWord accept rule.
 *
 * A word is accepted when its sliding-window mean reaches the cutoff and the
 * vad model's window mean reaches 0.5. After a wake, the word is disarmed for
 * one second of audio and stays disarmed until its mean falls below the
 * cutoff. The owner's sensitivity moves the cutoff around the value the model
 * was trained with (50 leaves it unchanged).
 *
 * The engine is faked so score sequences and the vad mean can be scripted
 * exactly. The worker, its queue, its thread and the decoder are the real
 * ones.
 */

#include "adapter/wake_engine.h"
#include "adapter/wake_worker.h"

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BLOCK_SAMPLES 1280u
#define MAX_FRAMES 64u

/* ---- faked engine: one scripted score per fed block ---- */

struct le_wake_engine {
  int unused;
};

static struct le_wake_engine fake_engine;
static const float *script1;
static const float *script2;
static const float *script_vad;
static size_t script_count;
static size_t script_position;
static volatile unsigned int consumed_blocks;
static int fake_has_second;
static unsigned int fake_inference_us;

struct le_wake_engine *
le_wake_engine_create_words(const char *model_directory, unsigned int threads,
                            const char *second_classifier) {
  (void)model_directory;
  (void)threads;
  script_position = 0;
  consumed_blocks = 0;
  fake_has_second = second_classifier != NULL;
  return &fake_engine;
}

int le_wake_engine_feed_words(struct le_wake_engine *engine,
                              const int16_t *samples, size_t count,
                              float *scores, size_t score_slots,
                              int *new_score) {
  (void)engine;
  (void)samples;
  (void)count;
  scores[0] = script_position < script_count ? script1[script_position] : 0.0f;
  if (score_slots > 1)
    scores[1] = fake_has_second && script2 && script_position < script_count
                    ? script2[script_position]
                    : 0.0f;
  ++script_position;
  /* The consumer thread: the harness waits on this before feeding more. */
  ++consumed_blocks;
  /* Always a new score; "no new score" means an engine failure to the
   * worker, which is covered elsewhere. */
  *new_score = 1;
  return 0;
}

float le_wake_engine_vad_score(const struct le_wake_engine *engine) {
  (void)engine;
  if (script_vad && script_position > 0 && script_position <= script_count)
    return script_vad[script_position - 1];
  return 0.0f;
}

int le_wake_engine_has_vad(const struct le_wake_engine *engine) {
  (void)engine;
  return 1;
}

unsigned int
le_wake_engine_last_inference_us(const struct le_wake_engine *engine) {
  (void)engine;
  return fake_inference_us;
}

/* The stop model: present unless a case removes it, scored from its own
 * script, and silent (0) while disarmed, as the real engine is. */
static int fake_has_stop = 1;
static volatile int fake_stop_active;
static volatile unsigned int fake_stop_changes;
static float feed_stop;

int le_wake_engine_has_stop(const struct le_wake_engine *engine) {
  (void)engine;
  return fake_has_stop;
}

void le_wake_engine_set_stop_active(struct le_wake_engine *engine,
                                    int active) {
  (void)engine;
  if (active != fake_stop_active)
    ++fake_stop_changes;
  fake_stop_active = active && fake_has_stop;
}

float le_wake_engine_stop_score(const struct le_wake_engine *engine) {
  (void)engine;
  return fake_stop_active ? feed_stop : 0.0f;
}

void le_wake_engine_destroy(struct le_wake_engine *engine) { (void)engine; }

/* ---- model directories ---- */

/* A model directory needs <name>/<name>.json for the worker to read the
 * manifest cutoff; the engine itself is faked. */
static char model_root[] = "/tmp/le-wake-decode-XXXXXX";
static char model_wake[128];
static char model_twin[128];
static char model_stop[128];

static void write_manifest(const char *directory, const char *name,
                           float cutoff) {
  char path[256];
  FILE *file;

  assert(snprintf(path, sizeof(path), "%s/%s.json", directory, name) <
         (int)sizeof(path));
  file = fopen(path, "w");
  assert(file);
  fprintf(file, "{\"micro\":{\"probability_cutoff\":%.3f}}\n", (double)cutoff);
  assert(fclose(file) == 0);
}

static void make_model_dirs(void) {
  char path[256];

  assert(mkdtemp(model_root) != NULL);
  assert(snprintf(model_wake, sizeof(model_wake), "%s/wake", model_root) <
         (int)sizeof(model_wake));
  assert(snprintf(model_twin, sizeof(model_twin), "%s/twin", model_root) <
         (int)sizeof(model_twin));
  assert(snprintf(path, sizeof(path), "%s", model_wake) > 0);
  assert(mkdir(path, 0700) == 0);
  assert(snprintf(path, sizeof(path), "%s", model_twin) > 0);
  assert(mkdir(path, 0700) == 0);
  write_manifest(model_wake, "wake", 0.9f);
  write_manifest(model_twin, "twin", 0.5f);
  /* The stop word sits beside the wake word, as vad does. */
  assert(snprintf(model_stop, sizeof(model_stop), "%s/stop", model_root) <
         (int)sizeof(model_stop));
  assert(mkdir(model_stop, 0700) == 0);
  write_manifest(model_stop, "stop", 0.6f);
}

/* ---- harness ---- */

struct capture {
  unsigned int count;
  unsigned int near;
  unsigned int accepted;
  size_t accepted_samples;
  struct le_wake_event events[MAX_FRAMES];
};

static void on_wake_event(const struct le_wake_event *event, void *opaque) {
  struct capture *capture = opaque;

  if (capture->count < MAX_FRAMES)
    capture->events[capture->count] = *event;
  ++capture->count;
}

static void on_near_miss(const struct le_wake_near_miss *miss,
                         const int16_t *samples, size_t count, void *opaque) {
  struct capture *capture = opaque;

  (void)samples;
  /* Accepted wakes reach the same callback with their audio, for training
   * clips; count them apart from near misses. */
  if (miss->accepted) {
    ++capture->accepted;
    capture->accepted_samples = count;
    /* The wake event always goes out before its audio. */
    assert(capture->count > 0);
    return;
  }
  ++capture->near;
}

static void short_sleep(void) {
  struct timespec slice = {0, 100000};

  nanosleep(&slice, NULL);
}

static int close_to(float actual, float expected) {
  return fabsf(actual - expected) < 1e-6f;
}

struct scenario {
  struct le_wake_worker worker;
  struct capture capture;
  int16_t block[BLOCK_SAMPLES];
  unsigned int fed;
};

/* The scripts live at file scope so the inference thread never reads a dead
 * stack slot. */
static float feed_score1, feed_score2, feed_vad;

/*
 * Feed one block and wait until the inference thread has consumed it, so the
 * queue never fills and the outcome does not depend on scheduling.
 */
static void feed_block(struct scenario *scenario, float score1, float score2,
                       float vad) {
  struct le_wake_observation observation;
  unsigned int before, wait;

  feed_score1 = score1;
  feed_score2 = score2;
  feed_vad = vad;
  script1 = &feed_score1;
  script2 = &feed_score2;
  script_vad = &feed_vad;
  script_count = 1;
  script_position = 0;
  memset(&observation, 0, sizeof(observation));
  observation.detection_sample = (uint64_t)(scenario->fed + 1) * BLOCK_SAMPLES;
  observation.vad_score = vad;
  observation.vad_active = vad >= 0.5f;
  before = consumed_blocks;
  assert(le_wake_worker_submit(&scenario->worker, scenario->block,
                               BLOCK_SAMPLES, &observation) == 0);
  ++scenario->fed;
  for (wait = 0; consumed_blocks == before && wait < 100000; ++wait)
    short_sleep();
  assert(consumed_blocks == before + 1);
}

/*
 * The worker writes and removes tuner files after it has consumed a block,
 * so a file's arrival or removal is waited for, not assumed, once feed returns.
 */
static int file_settles(const char *path, off_t more_than, int present) {
  struct stat st;
  unsigned int wait;

  for (wait = 0; wait < 20000; ++wait) {
    int there = stat(path, &st) == 0 && st.st_size > more_than;
    if (present ? there : stat(path, &st) != 0)
      return 1;
    short_sleep();
  }
  return 0;
}

static void feed(struct scenario *scenario, float score, float vad) {
  feed_block(scenario, score, 0.0f, vad);
}

static void begin(struct scenario *scenario, const char *directory,
                  int sensitivity) {
  memset(scenario, 0, sizeof(*scenario));
  assert(le_wake_worker_start(&scenario->worker, directory, 1, sensitivity,
                              on_wake_event, &scenario->capture) == 0);
}

static void finish(struct scenario *scenario,
                   struct le_wake_worker_metrics *metrics) {
  le_wake_worker_stop(&scenario->worker, metrics);
}

/*
 * One second of audio below the cutoff drains the start refractory, which is
 * where the reading that follows actually begins.
 */
static void prime(struct scenario *scenario, float below_cutoff) {
  unsigned int i;

  for (i = 0; i < 13; ++i)
    feed(scenario, below_cutoff, 0.0f);
}

/* ---- cases ---- */

int main(void) {
  struct le_wake_worker_metrics metrics;
  struct scenario scenario;
  uint64_t dropped;
  unsigned int max_us;

  make_model_dirs();

  /* A window mean at the manifest cutoff with a voiced window is a wake. */
  {
    struct scenario s;

    fake_inference_us = 7;
    begin(&s, model_wake, 50);
    prime(&s, 0.10f);
    feed(&s, 0.90f, 0.9f);
    assert(s.capture.count == 1);
    assert(close_to(s.capture.events[0].score, 0.90f));
    /* The event carries the cutoff it cleared: the manifest's at 50. */
    assert(close_to(s.capture.events[0].cutoff, 0.90f));
    assert(s.capture.events[0].vad_score >= 0.5f);
    /* The live counters the status line reads, before the summary. */
    assert(le_wake_worker_status(&s.worker, &dropped, &max_us) == 0);
    assert(max_us == 7);
    assert(dropped == 0);
    finish(&s, &metrics);
    assert(metrics.events == 1);
    assert(metrics.max_inference_us == 7);
  }

  /* Below the cutoff is not a wake, however loud the voice. */
  {
    begin(&scenario, model_wake, 50);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.80f, 0.9f);
    assert(scenario.capture.count == 0);
    finish(&scenario, &metrics);
    assert(metrics.events == 0);
  }

  /* The vad model vetoes a word that clears the cutoff. */
  {
    begin(&scenario, model_wake, 50);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.95f, 0.40f);
    assert(scenario.capture.count == 0);
    finish(&scenario, &metrics);
  }

  /* A band window without a wake is a near miss. */
  {
    begin(&scenario, model_twin, 50); /* cutoff 0.5 */
    prime(&scenario, 0.10f);
    assert(le_wake_worker_set_near_miss(&scenario.worker, 0.35f, on_near_miss,
                                        &scenario.capture) == 0);
    feed(&scenario, 0.40f, 0.9f);
    assert(scenario.capture.count == 0);
    assert(scenario.capture.near == 1);
    finish(&scenario, &metrics);
    assert(metrics.near_misses == 1);
  }

  /* The utterance that woke the device is not reported as a near miss on its
   * falling edge, while the word is still disarmed. */
  {
    begin(&scenario, model_twin, 50);
    prime(&scenario, 0.10f);
    assert(le_wake_worker_set_near_miss(&scenario.worker, 0.35f, on_near_miss,
                                        &scenario.capture) == 0);
    feed(&scenario, 0.90f, 0.9f);
    assert(scenario.capture.count == 1);
    /* The accepted window hands over the audio that woke the device. */
    assert(scenario.capture.accepted == 1);
    assert(scenario.capture.accepted_samples > 0);
    feed(&scenario, 0.40f, 0.9f);
    assert(scenario.capture.near == 0);
    assert(scenario.capture.accepted == 1);
    finish(&scenario, &metrics);
    assert(metrics.near_misses == 0);
  }

  /* One wake, then silence for a second, then the word fires again. */
  {
    unsigned int i;

    begin(&scenario, model_wake, 50);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.95f, 0.9f);
    assert(scenario.capture.count == 1);
    /* Inside the refractory: the score is at the cutoff but dropped. */
    feed(&scenario, 0.95f, 0.9f);
    assert(scenario.capture.count == 1);
    for (i = 0; i < 13; ++i)
      feed(&scenario, 0.10f, 0.0f);
    feed(&scenario, 0.95f, 0.9f);
    assert(scenario.capture.count == 2);
    finish(&scenario, &metrics);
    assert(metrics.events == 2);
  }

  /* Sensitivity 100 lowers the 0.9 cutoff to 0.7, 0 raises it to 0.99. */
  {
    begin(&scenario, model_wake, 100);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.75f, 0.9f);
    assert(scenario.capture.count == 1);
    finish(&scenario, &metrics);

    begin(&scenario, model_wake, 0);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.75f, 0.9f);
    assert(scenario.capture.count == 0);
    /* 0.95 is under 0.99 too. */
    feed(&scenario, 0.95f, 0.9f);
    assert(scenario.capture.count == 0);
    finish(&scenario, &metrics);
  }

  /* 50 keeps the manifest cutoff: 0.85 no, 0.95 yes. */
  {
    begin(&scenario, model_wake, 50);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.85f, 0.9f);
    assert(scenario.capture.count == 0);
    feed(&scenario, 0.95f, 0.9f);
    assert(scenario.capture.count == 1);
    finish(&scenario, &metrics);
  }

  /* A live sensitivity change reaches the running model. */
  {
    begin(&scenario, model_wake, 0);
    prime(&scenario, 0.10f);
    feed(&scenario, 0.75f, 0.9f);
    assert(scenario.capture.count == 0);
    assert(le_wake_worker_set_sensitivity(&scenario.worker, 100) == 0);
    feed(&scenario, 0.75f, 0.9f);
    assert(scenario.capture.count == 1);
    /* ...and the event reports the moved cutoff, 0.9 - 0.2. */
    assert(fabsf(scenario.capture.events[0].cutoff - 0.70f) < 1e-4f);
    finish(&scenario, &metrics);
  }

  /* Out-of-range sensitivities are refused at start and live. */
  {
    memset(&scenario, 0, sizeof(scenario));
    assert(le_wake_worker_start(&scenario.worker, model_wake, 1, 101,
                                on_wake_event, &scenario.capture) < 0);
  }

  /* A second word decodes on its own and names itself in the event. */
  {
    unsigned int i;

    memset(&scenario, 0, sizeof(scenario));
    assert(le_wake_worker_start_words(&scenario.worker, model_wake, 1, 50,
                                      model_twin, "twin", on_wake_event,
                                      &scenario.capture) == 0);
    for (i = 0; i < 13; ++i)
      feed_block(&scenario, 0.0f, 0.0f, 0.9f);
    feed_block(&scenario, 0.0f, 1.0f, 0.9f);
    assert(scenario.capture.count == 1);
    assert(!strcmp(scenario.capture.events[0].model_name, "twin"));
    finish(&scenario, &metrics);
  }

  /* The stop word: heard only while armed, at its own cutoff (owner
   * sensitivity is for wakes), never as a wake or a clip. Its manifest says
   * 0.6, but the stop cutoff is held at the 0.8 floor because it always
   * listens through the Echo's own playback. */
  {
    unsigned int i, changes;

    begin(&scenario, model_wake, 100);
    assert(le_wake_worker_set_near_miss(&scenario.worker, 0.3f, on_near_miss,
                                        &scenario.capture) == 0);
    assert(le_wake_worker_has_stop(&scenario.worker) == 1);
    prime(&scenario, 0.10f);
    /* Disarmed: a perfect stop score is never even computed. */
    feed_stop = 1.0f;
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 0);
    assert(!fake_stop_active);

    changes = fake_stop_changes;
    assert(le_wake_worker_set_stop_active(&scenario.worker, 1) == 0);
    /* Under its cutoff of 0.8, even at wake sensitivity 100. */
    feed_stop = 0.55f;
    feed(&scenario, 0.0f, 0.9f);
    assert(fake_stop_active);
    assert(fake_stop_changes == changes + 1);
    assert(scenario.capture.count == 0);
    /* The dev Echo misfire: 0.61 on its own reply over music, over the
     * manifest's cutoff but under the floor, is not a stop. */
    feed_stop = 0.61f;
    feed(&scenario, 0.0f, 0.9f);
    feed_stop = 0.75f;
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 0);
    /* Unvoiced: the vad model vetoes it as it does a wake. */
    feed_stop = 0.9f;
    feed(&scenario, 0.0f, 0.3f);
    assert(scenario.capture.count == 0);
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 1);
    assert(scenario.capture.events[0].stop == 1);
    assert(!strcmp(scenario.capture.events[0].model_name, "stop"));
    assert(close_to(scenario.capture.events[0].cutoff, 0.8f));
    /* No wake clip and no near miss for a stop. */
    assert(scenario.capture.accepted == 0 && scenario.capture.near == 0);
    /* One utterance is one stop: it re-arms after a second below cutoff. */
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 1);
    feed_stop = 0.1f;
    for (i = 0; i < 13; ++i)
      feed(&scenario, 0.0f, 0.9f);
    feed_stop = 0.9f;
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 2 && scenario.capture.events[1].stop);

    /* Disarmed again: silent, and the engine stops running the model. */
    assert(le_wake_worker_set_stop_active(&scenario.worker, 0) == 0);
    feed_stop = 1.0f;
    for (i = 0; i < 14; ++i)
      feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 2);
    assert(!fake_stop_active);
    finish(&scenario, &metrics);
    /* Stops are not wakes in the counters either. */
    assert(metrics.events == 0);
  }

  /* No stop model installed: arming is harmless and nothing is heard. */
  {
    fake_has_stop = 0;
    begin(&scenario, model_wake, 50);
    assert(le_wake_worker_has_stop(&scenario.worker) == 0);
    assert(le_wake_worker_set_stop_active(&scenario.worker, 1) == 0);
    prime(&scenario, 0.10f);
    feed_stop = 1.0f;
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 0);
    finish(&scenario, &metrics);
    assert(le_wake_worker_set_stop_active(NULL, 1) < 0);
    fake_has_stop = 1;
  }

  /* The stop word's own sensitivity moves its cutoff like a wake word's:
   * 100 lowers the 0.8 floor by 0.2, so 0.65 now stops. */
  {
    begin(&scenario, model_wake, 50);
    assert(le_wake_worker_set_stop_sensitivity(&scenario.worker, 101) < 0);
    assert(le_wake_worker_set_stop_sensitivity(&scenario.worker, 100) == 0);
    assert(le_wake_worker_set_stop_active(&scenario.worker, 1) == 0);
    prime(&scenario, 0.10f);
    feed_stop = 0.65f;
    feed(&scenario, 0.0f, 0.9f);
    assert(scenario.capture.count == 1 && scenario.capture.events[0].stop);
    assert(close_to(scenario.capture.events[0].cutoff, 0.6f));
    finish(&scenario, &metrics);
    assert(le_wake_worker_set_stop_sensitivity(NULL, 50) < 0);
  }

  /* Threshold tuner: while watched, the worker writes its trace and the
   * audio of each peak; forget deletes them. */
  {
    char tuner[256], path[512];
    struct stat st;
    unsigned int i;

    assert(snprintf(tuner, sizeof(tuner), "%s/tuner", model_root) <
           (int)sizeof(tuner));
    assert(setenv("LIBREECHO_TUNER_DIR", tuner, 1) == 0);
    begin(&scenario, model_wake, 50);
    prime(&scenario, 0.10f);
    snprintf(path, sizeof(path), "%s/wake.json", tuner);
    assert(stat(path, &st) != 0);
    le_wake_worker_tuner_watch(&scenario.worker);
    feed(&scenario, 0.10f, 0.0f);
    assert(file_settles(path, 0, 1));
    /* A near miss: over the 0.3 floor, under the 0.9 cutoff, then quiet. */
    feed(&scenario, 0.6f, 0.9f);
    feed(&scenario, 0.7f, 0.9f);
    for (i = 0; i < 3; ++i)
      feed(&scenario, 0.05f, 0.0f);
    assert(scenario.capture.count == 0);
    snprintf(path, sizeof(path), "%s/wake-0.wav", tuner);
    assert(file_settles(path, 44, 1));
    le_wake_worker_tuner_forget(&scenario.worker);
    feed(&scenario, 0.05f, 0.0f);
    assert(file_settles(path, 0, 0));
    finish(&scenario, &metrics);
    assert(unsetenv("LIBREECHO_TUNER_DIR") == 0);
    rmdir(tuner);
  }

  printf("test_wake_decode: all cases passed\n");
  return 0;
}
