#define _POSIX_C_SOURCE 200809L

#include "../json.h"
#include "adapter.h"
#include "knock_detector.h"
#include "mic_lanes.h"
#include "smoke_alarm_detector.h"
#include "voice_aec.h"
#include "false_wake_guard.h"
#include "voice_aec_guard.h"
#include "voice_clip_store.h"
#include "voice_dsp.h"
#include "voice_reference.h"
#include "voice_stream.h"
#include "wake_arbiter.h"
#include "wake_led.h"
#include "wake_model.h"
#include "wake_worker.h"

#include "wake_health.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* waked runs a wake word only in a build that links an engine; the host build
 * of this file is the wake-less one. */
#if defined(LE_WAKE_ENGINE_MWW)
#define LE_WAKE_ENABLED 1
#endif

#define DEFAULT_MIC_SOCKET "/run/libreecho/mic.sock"
#define DEFAULT_WAKE_SOCKET LE_ADAPTER_WAKEWORD_SOCK
#define DEFAULT_LED_SOCKET LE_ADAPTER_LED_SOCK
#define DEFAULT_REFERENCE_SOCKET "/run/libreecho-audio/aec-reference.sock"
#define DEFAULT_MODEL_DIRECTORY "/usr/share/libreecho/wakeword"
#define MIC_BUFFER_BYTES \
  (LE_VOICE_AEC_FRAME_SAMPLES * 2U * LE_VOICE_LOGICAL_CHANNELS * 4U)
#define PREROLL_SAMPLES (LE_VOICE_AEC_RATE * 3U)
#define REFERENCE_TIMEOUT_NS 250000000ULL
/*
 * Echo-canceller test capture, for measuring wake detection under music:
 * write a number of seconds (1-60, empty means 20) to the request file and
 * waked records that long, then renames the part file to the raw file.
 * Layout: 16 kHz, 4 interleaved S16LE channels per frame: microphone as
 * micd sends it, the reference the canceller used, the canceller's output
 * (what the wake engine hears), and flags (1 = playback, 2 = voice).  It lives
 * in tmpfs: 60 s is 7.7 MB of RAM until the file is deleted or the Echo
 * reboots.  tools/dev/aec_analyze.py reads it.
 */
#define AEC_CAPTURE_REQUEST "/run/libreecho-audio/aec-capture.request"
#define AEC_CAPTURE_PART "/run/libreecho-audio/aec-capture.part"
#define AEC_CAPTURE_DONE "/run/libreecho-audio/aec-capture.raw"
/*
 * Playback post-filter override for testing on a device: a digit 0-3 in
 * this file picks the LE_VOICE_AEC_POST_* stages (0 none, 1 suppressor,
 * 2 low cut, 3 both).  Absent or unreadable means both.  It is in tmpfs, so
 * a reboot returns to the default.
 */
#define AEC_POST_OVERRIDE "/run/libreecho-audio/aec-post"
/*
 * Canceller override, also tmpfs: "speex" or "aec3".  Absent means AEC3 when
 * this daemon was built with it, else Speex.
 */
#define AEC_ENGINE_OVERRIDE "/run/libreecho-audio/aec-engine"
/*
 * AEC3 voice override, tmpfs: a digit 1-8 sets how much near-end voice its
 * suppressor lets through during playback (1 stock AEC3; absent means the
 * default, 4).  A change restarts AEC3.
 */
#define AEC3_VOICE_OVERRIDE "/run/libreecho-audio/aec3-voice"
#define AEC_CAPTURE_DEFAULT_SECONDS 20U
#define AEC_CAPTURE_MAX_SECONDS 60U
#define AEC_CAPTURE_CHANNELS 4U
/* micd holds its beam while the speaker plays; refresh before its 15 s
 * timeout runs out. */
#define MIC_PLAYBACK_REFRESH_MS 5000ULL
/* esphomed, buttond (knocks) and spares for later listeners. */
#define MAX_WAKE_SUBSCRIBERS 6U
/* esphomed, the control centre's live audio and soundd (sound events). */
#define MAX_AUDIO_SUBSCRIBERS 3U
/* Nearest-device answering (#408): the owner's switch is in the web config,
 * the house key beside it. Fixed paths, not arguments: the init script ships
 * in the ramdisk and must work with older waked payloads. */
#define DEFAULT_WEB_CONFIG "/data/libreecho/config/web-config.json"
/* Wake arbitration trusts the devices on the network: no key file. */
#define DEFAULT_PEER_KEY ""
/* The wake word's level is measured over this much audio before detection. */
/* How long a wake pins micd's beam: the wake word plus a request. */
#define WAKE_BEAM_LOCK_DEFAULT_MS 8000U
#define ARB_LEVEL_SAMPLES (LE_VOICE_AEC_RATE * 8U / 10U)

/* Stop-word owners, and how long one hold lasts unless renewed. */
#define WAKE_STOP_OWNERS 2
#define WAKE_STOP_HOLD_MS 60000ULL
static const char *const wake_stop_owner_names[WAKE_STOP_OWNERS] = {"esphome",
                                                                   "timer"};

struct waked_config {
  const char *socket_path;
  const char *led_socket;
  const char *mic_socket;
  const char *reference_socket;
  const char *model_directory;
  const char *dump_path;
  unsigned int dump_seconds;
  unsigned int wake_threads;
  unsigned int vad_floor_rms;
  /* Owner sensitivity 0..100; 50 is the manifest probability cutoff. */
  int wake_sensitivity;
  /* Optional second wake word: a model folder whose classifier runs on the
   * first model's features. Its folder name is the word's name. */
  const char *second_model_directory;
  /* How long micd pins the beam to a wake's direction; 0 disables. */
  unsigned int beam_lock_ms;
};

struct waked_ipc {
  int listen_fd;
  int event_pipe[2];
  int subscribers[MAX_WAKE_SUBSCRIBERS];
  int audio_subscribers[MAX_AUDIO_SUBSCRIBERS];
  unsigned int detected_count;
  unsigned int knock_count;
  unsigned int knock_held_frames;
  int knock_held;
  unsigned int smoke_alarm_count;
  /* micd's socket and how long a wake pins the beam there (0: never). */
  const char *mic_socket;
  unsigned int beam_lock_ms;
  /* Wakes refused for clipping, a thump or silence (false_wake_guard.h). */
  struct le_false_wake_guard false_wake_guard;
  unsigned int false_wake_count;
  /* The stop word is armed while any owner holds it: esphomed while a reply
   * or announcement plays, timerd while a timer rings. Each hold lapses on
   * its own, so an owner that dies cannot leave the model running. */
  uint64_t stop_until_ms[WAKE_STOP_OWNERS];
  int stop_armed;
  unsigned int stop_count;
  int sensitivity;
  /* The stop word's own 0..100 sensitivity; 50 is its manifest cutoff. */
  int stop_sensitivity;
  struct le_wake_event last_event;
  /* The phrase and model name of the model this process runs. */
  char wake_phrase[LE_WAKE_MODEL_NAME_MAX];
  char wake_model[LE_WAKE_MODEL_NAME_MAX];
  struct le_wake_led led;
  struct le_knock_detector knock;
  struct le_smoke_alarm_detector smoke_alarm;
  struct le_wake_arbiter arbiter;
  /* A detection waiting for the other devices' claims. */
  int arb_pending;
  struct le_wake_event arb_event;
  /* The preroll ring, to measure how loud the wake word was. */
  const int16_t *preroll;
  const size_t *preroll_position;
  uint64_t samples_written;
};

struct waked_metrics {
  uint64_t processed_frames;
  uint64_t last_capture_ns;
  uint64_t aec_frames;
  uint64_t vad_active_frames;
  uint64_t vad_noise_energy;
  uint64_t dump_samples;
  uint64_t wake_scores;
  uint64_t wake_events;
  unsigned int max_inference_us;
  float max_wake_score;
  int vad_active;
  int playback_active;
  unsigned int vad_floor_rms;
};

static volatile sig_atomic_t running = 1;

static void signal_handler(int signo) {
  (void)signo;
  running = 0;
}

static uint64_t monotonic_nanoseconds(void) {
  struct timespec now;

  if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
    return 0;
  return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static int set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);

  return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int write_all(int fd, const void *buffer, size_t size) {
  const unsigned char *p = buffer;

  while (size > 0) {
    ssize_t count = write(fd, p, size);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      return -1;
    p += count;
    size -= (size_t)count;
  }
  return 0;
}

struct aec_capture {
  int fd;
  uint64_t remaining;
};

static struct aec_capture aec_capture = {-1, 0};

static void aec_post_poll(struct le_voice_aec *aec) {
  char text[4] = {0};
  unsigned int post = LE_VOICE_AEC_POST_ALL;
  int fd = open(AEC_POST_OVERRIDE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);

  if (fd >= 0) {
    if (read(fd, text, sizeof(text) - 1U) > 0 && text[0] >= '0' &&
        text[0] <= '3')
      post = (unsigned int)(text[0] - '0');
    close(fd);
  }
  if (post == aec->post)
    return;
  if (le_voice_aec_set_post(aec, post) < 0)
    fprintf(stderr, "waked: echo suppressor unavailable\n");
  fprintf(stderr, "waked: playback post-filter %s%s%s\n",
          aec->post ? "" : "off",
          (aec->post & LE_VOICE_AEC_POST_SUPPRESS) ? "suppressor " : "",
          (aec->post & LE_VOICE_AEC_POST_LOW_CUT) ? "low-cut" : "");
}

static void aec3_voice_poll(struct le_voice_aec *aec) {
  char text[4] = {0};
  int scale = 0;
  int fd;

  if (!le_voice_aec3_available())
    return;
  fd = open(AEC3_VOICE_OVERRIDE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd >= 0) {
    if (read(fd, text, sizeof(text) - 1U) > 0 && text[0] >= '1' &&
        text[0] <= '8')
      scale = text[0] - '0';
    close(fd);
  }
  if (!scale)
    scale = LE_VOICE_AEC3_VOICE_SCALE_DEFAULT;
  if (scale == le_voice_aec_aec3_voice(aec))
    return;
  if (le_voice_aec_set_aec3_voice(aec, scale) < 0) {
    fprintf(stderr, "waked: aec3 voice %d unavailable\n", scale);
    return;
  }
  fprintf(stderr, "waked: aec3 voice %d\n", scale);
}

/*
 * Per-microphone cancelling (micd's microphone_lane_aec dev setting, see
 * mic_lanes.h): micd sends the lanes instead of the beam while it is on.
 * mic_stream_lanes_mask is the lanes in the current stream, 0 for the beam.
 */
static uint64_t monotonic_milliseconds(void);
static unsigned int mic_stream_lanes_mask;
static struct le_mic_lanes mic_lanes;
static int mic_lanes_active;

/* Only a waked that asks for lanes sees micd end the stream on purpose. */
static int mic_stream_lanes_mask_may_switch(void) {
#ifdef LE_VOICE_AEC3
  return 1;
#else
  return 0;
#endif
}

static void mic_lanes_start(unsigned int mask, int voice_scale) {
  if (mic_lanes_active) {
    le_mic_lanes_close(&mic_lanes);
    mic_lanes_active = 0;
  }
  if (!mask)
    return;
  if (le_mic_lanes_init(&mic_lanes, mask, voice_scale) < 0) {
    fprintf(stderr, "waked: microphone lanes 0x%x unusable\n", mask);
    return;
  }
  mic_lanes_active = 1;
  fprintf(stderr,
          "waked: per-microphone echo cancelling on (%u lanes, %s)\n",
          mic_lanes.count, mic_lanes.aec3 ? "aec3" : "no aec3 in this build");
}

static void mic_beam_report(const char *socket_path) {
  struct le_adapter *adapter;
  char args[1024], response[128];

  if (!mic_lanes_active ||
      le_mic_lanes_report(&mic_lanes, args, sizeof(args)) < 0)
    return;
  adapter = le_adapter_connect(socket_path, 20);
  if (!adapter)
    return;
  le_adapter_set_io_timeout(adapter, 50);
  (void)le_adapter_call(adapter, "beam_report", args, response,
                        sizeof(response));
  le_adapter_close(adapter);
}

static void aec_engine_poll(struct le_voice_aec *aec) {
  char text[8] = {0};
  int engine = le_voice_aec3_available() ? LE_VOICE_AEC_ENGINE_AEC3
                                         : LE_VOICE_AEC_ENGINE_SPEEX;
  int fd = open(AEC_ENGINE_OVERRIDE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);

  if (fd >= 0) {
    if (read(fd, text, sizeof(text) - 1U) > 0) {
      if (!strncmp(text, "speex", 5))
        engine = LE_VOICE_AEC_ENGINE_SPEEX;
      else if (!strncmp(text, "aec3", 4))
        engine = LE_VOICE_AEC_ENGINE_AEC3;
    }
    close(fd);
  }
  if (engine == aec->engine)
    return;
  if (le_voice_aec_set_engine(aec, engine) < 0) {
    static int warned;

    if (!warned)
      fprintf(stderr, "waked: echo canceller %s unavailable, keeping %s\n",
              engine == LE_VOICE_AEC_ENGINE_AEC3 ? "aec3" : "speex",
              le_voice_aec_engine_name(aec));
    warned = 1;
    return;
  }
  fprintf(stderr, "waked: echo canceller %s\n", le_voice_aec_engine_name(aec));
}

static void aec_capture_poll(void) {
  char text[16];
  ssize_t count;
  unsigned long seconds = AEC_CAPTURE_DEFAULT_SECONDS;
  int fd;

  if (aec_capture.fd >= 0)
    return;
  fd = open(AEC_CAPTURE_REQUEST, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return;
  count = read(fd, text, sizeof(text) - 1);
  close(fd);
  unlink(AEC_CAPTURE_REQUEST);
  if (count > 0) {
    text[count] = '\0';
    if (text[0] >= '0' && text[0] <= '9')
      seconds = strtoul(text, NULL, 10);
  }
  if (seconds < 1)
    seconds = 1;
  if (seconds > AEC_CAPTURE_MAX_SECONDS)
    seconds = AEC_CAPTURE_MAX_SECONDS;
  unlink(AEC_CAPTURE_DONE);
  aec_capture.fd = open(AEC_CAPTURE_PART,
                        O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (aec_capture.fd < 0) {
    perror("waked: AEC capture");
    return;
  }
  aec_capture.remaining = (uint64_t)seconds * LE_VOICE_AEC_RATE;
  fprintf(stderr, "waked: AEC capture started (%lu s, 4 channels)\n",
          seconds);
}

static void aec_capture_stop(int complete) {
  if (aec_capture.fd < 0)
    return;
  close(aec_capture.fd);
  aec_capture.fd = -1;
  aec_capture.remaining = 0;
  if (complete && rename(AEC_CAPTURE_PART, AEC_CAPTURE_DONE) == 0) {
    fprintf(stderr, "waked: AEC capture written to %s\n", AEC_CAPTURE_DONE);
    return;
  }
  unlink(AEC_CAPTURE_PART);
  fprintf(stderr, "waked: AEC capture abandoned\n");
}

static void aec_capture_frame(const int16_t *microphone, const int16_t *far_end,
                              const int16_t *clean, unsigned int samples,
                              int playback, int voice) {
  int16_t frames[LE_VOICE_AEC_FRAME_SAMPLES * AEC_CAPTURE_CHANNELS];
  unsigned int i;

  if (aec_capture.fd < 0 || samples > LE_VOICE_AEC_FRAME_SAMPLES)
    return;
  if (samples > aec_capture.remaining)
    samples = (unsigned int)aec_capture.remaining;
  for (i = 0; i < samples; ++i) {
    frames[i * AEC_CAPTURE_CHANNELS] = microphone[i];
    frames[i * AEC_CAPTURE_CHANNELS + 1] = far_end[i];
    frames[i * AEC_CAPTURE_CHANNELS + 2] = clean[i];
    frames[i * AEC_CAPTURE_CHANNELS + 3] =
        (int16_t)((playback ? 1 : 0) | (voice ? 2 : 0));
  }
  if (write_all(aec_capture.fd, frames,
                samples * AEC_CAPTURE_CHANNELS * sizeof(frames[0])) < 0) {
    aec_capture_stop(0);
    return;
  }
  aec_capture.remaining -= samples;
  if (aec_capture.remaining == 0)
    aec_capture_stop(1);
}

/*
 * Tell micd whether the speaker plays, so it holds its beam (the canceller
 * runs on the selected beam; see le_beamformer_hold).  Best effort, with
 * short timeouts: an old micd that does not know the command, or a busy one,
 * only costs the hold.
 */
/*
 * Pin micd's beam to the direction the wake word came from, for the request
 * that follows, so a TV or a second talker cannot take it mid-sentence.
 * Best effort: a failure costs only the lock, never the wake.
 */
static void mic_beam_lock(const char *socket_path, unsigned int hold_ms) {
  struct le_adapter *adapter;
  char args[48], response[128];

  if (!hold_ms || !socket_path)
    return;
  adapter = le_adapter_connect(socket_path, 50);
  if (!adapter)
    return;
  le_adapter_set_io_timeout(adapter, 100);
  (void)snprintf(args, sizeof(args), "{\"hold_ms\":%u}", hold_ms);
  if (le_adapter_call(adapter, "lock_beam", args, response,
                      sizeof(response)) != LE_ADAPTER_OK)
    fprintf(stderr, "waked: beam lock request was not accepted\n");
  le_adapter_close(adapter);
}

static void mic_playback_notify(const char *socket_path, int active) {
  struct le_adapter *adapter = le_adapter_connect(socket_path, 50);
  char response[128];

  if (!adapter)
    return;
  le_adapter_set_io_timeout(adapter, 100);
  (void)le_adapter_call(adapter, "set_playback",
                        active ? "{\"active\":true}" : "{\"active\":false}",
                        response, sizeof(response));
  le_adapter_close(adapter);
}

static int read_request_line(int fd, char *buffer, size_t size) {
  size_t used = 0;

  while (used + 1 < size) {
    struct pollfd descriptor;
    ssize_t count;

    descriptor.fd = fd;
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    if (poll(&descriptor, 1, 250) <= 0)
      return -1;
    count = read(fd, buffer + used, 1);
    if (count < 0 && errno == EINTR)
      continue;
    if (count != 1)
      return -1;
    if (buffer[used++] == '\n') {
      buffer[used - 1] = '\0';
      return 0;
    }
  }
  return -1;
}

static int respond(int fd, unsigned long id, int ok, const char *payload) {
  char response[LE_ADAPTER_MSG_MAX];
  int length =
      ok ? le_adapter_respond_ok(response, sizeof(response), id, payload)
         : le_adapter_respond_err(response, sizeof(response), id, payload);

  return length < 0 ? -1 : write_all(fd, response, (size_t)length);
}

/*
 * micd's digital gain (hundredths) still to apply to the stream, after the
 * echo canceller.  waked asks micd to defer it: at 4x the device's own loud
 * music clipped before the canceller saw it, and clipped echo is not linear
 * echo.  A micd that predates the request applies the gain itself and says
 * nothing, so this stays at unity.
 */
#define MIC_GAIN_UNITY 100U
#define MIC_GAIN_MAX 1600U
static unsigned int mic_deferred_gain = MIC_GAIN_UNITY;

static unsigned int deferred_gain_from_header(const char *response) {
  const char *p = strstr(response, "\"digital_gain\":");
  unsigned long gain;
  char *end;

  if (!strstr(response, "\"digital_gain_applied\":false") || !p)
    return MIC_GAIN_UNITY;
  errno = 0;
  gain = strtoul(p + strlen("\"digital_gain\":"), &end, 10);
  if (errno || end == p || gain < MIC_GAIN_UNITY || gain > MIC_GAIN_MAX)
    return MIC_GAIN_UNITY;
  return (unsigned int)gain;
}

static void apply_deferred_gain(int16_t *samples, size_t count) {
  size_t i;

  if (mic_deferred_gain == MIC_GAIN_UNITY)
    return;
  for (i = 0; i < count; ++i) {
    int32_t scaled = (int32_t)samples[i] * (int32_t)mic_deferred_gain /
                     (int32_t)MIC_GAIN_UNITY;

    samples[i] = (int16_t)(scaled > INT16_MAX   ? INT16_MAX
                           : scaled < INT16_MIN ? INT16_MIN
                                                : scaled);
  }
}

static int connect_mic_stream(const char *socket_path) {
  /* "lanes": per-microphone cancelling needs AEC3 (see mic_lanes.h). */
  static const char request[] =
      "{\"v\":1,\"id\":1,\"cmd\":\"stream_mono\","
#ifdef LE_VOICE_AEC3
      "\"args\":{\"defer_gain\":true,\"lanes\":true}}\n";
#else
      "\"args\":{\"defer_gain\":true}}\n";
#endif
  struct sockaddr_un address;
  char response[1024];
  size_t used = 0;
  int fd;

  if (strlen(socket_path) >= sizeof(address.sun_path)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  strcpy(address.sun_path, socket_path);
  if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
      write_all(fd, request, sizeof(request) - 1) < 0)
    goto fail;
  while (used + 1 < sizeof(response)) {
    ssize_t count = read(fd, response + used, 1);

    if (count < 0 && errno == EINTR)
      continue;
    if (count != 1)
      goto fail;
    if (response[used++] == '\n')
      break;
  }
  response[used] = '\0';
  if (!strstr(response, "\"ok\":true") ||
      !strstr(response, "\"format\":\"pcm_s16_le\"") ||
      !strstr(response, "\"calibration_applied\":true")) {
    errno = EPROTO;
    goto fail;
  }
  mic_deferred_gain = deferred_gain_from_header(response);
  mic_stream_lanes_mask = 0;
  if (strstr(response, "\"lanes\":true")) {
    const char *p = strstr(response, "\"mic_mask\":");
    unsigned long mask = p ? strtoul(p + strlen("\"mic_mask\":"), NULL, 10)
                           : 0UL;

    if (mask == 0 || mask >= (1UL << LE_VOICE_LOGICAL_CHANNELS)) {
      errno = EPROTO;
      goto fail;
    }
    mic_stream_lanes_mask = (unsigned int)mask;
  }
  if (set_nonblocking(fd) < 0)
    goto fail;
  return fd;

fail:
  close(fd);
  return -1;
}

static void preroll_write(int16_t *preroll, size_t *position,
                          const int16_t *samples, size_t count) {
  size_t i;

  for (i = 0; i < count; ++i) {
    preroll[*position] = samples[i];
    *position = (*position + 1) % PREROLL_SAMPLES;
  }
}

static void send_to_wake_subscribers(struct waked_ipc *ipc, const char *message,
                                     int length) {
  size_t i;

  for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
    int fd = ipc->subscribers[i];

    if (fd < 0)
      continue;
    if (send(fd, message, (size_t)length, MSG_DONTWAIT | MSG_NOSIGNAL) !=
        length) {
      close(fd);
      ipc->subscribers[i] = -1;
    }
  }
}


/*
 * Knock sequences (two or more knocks on the table or the top of the device)
 * go out on the wake subscriber stream as their own event, knock_detected.
 * Consumers select on wake_detected and ignore anything else, so a knock never
 * starts a voice turn; buttond acts on it.
 */
static void publish_knock_event(struct waked_ipc *ipc,
                                const struct le_knock_event *event) {
  char data[128];
  char message[LE_ADAPTER_MSG_MAX];
  int length;

  ++ipc->knock_count;
  if (snprintf(data, sizeof(data), "{\"detection_sample\":%llu,\"knocks\":%u}",
               (unsigned long long)event->detection_sample,
               event->knocks) >= (int)sizeof(data))
    return;
  length =
      le_adapter_format_event(message, sizeof(message), "knock_detected", data);
  if (length < 0)
    return;
  send_to_wake_subscribers(ipc, message, length);
}

/*
 * set_knock: "enabled" is required. The optional integer tuning fields
 * replace the matching thresholds (see knock_detector.h); ratios are given in
 * tenths and the decay as a percentage so the wire stays integer-only. The
 * whole request is refused when any value is malformed or out of range.
 */
static int knock_request(struct le_knock_detector *knock, const char *args,
                         char *reply, size_t reply_size) {
  static const char *const names[] = {
      "enabled",      "onset_ratio",      "min_energy",
      "crest_tenths", "low_ratio_tenths", "decay_percent",
      "watch_frames", "gap_min_ms",       "gap_max_ms"};
  struct le_knock_tuning tuning = knock->tuning;
  size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;
  unsigned int value[8];
  int present[8];
  int enabled = 0;
  size_t i;

  if (!args || length == LE_ADAPTER_MSG_MAX || !json_valid_object(args, length))
    return -1;
  for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
    if (json_duplicate_key(args, length, names[i]))
      return -1;
  if (json_get_top_level_bool(args, length, "enabled", &enabled) != 1)
    return -1;
  for (i = 0; i < 8; ++i) {
    present[i] = json_get_uint(args, names[i + 1], &value[i]);
    if (present[i] < 0)
      return -1;
  }
  if (present[0] > 0)
    tuning.onset_ratio = (float)value[0];
  if (present[1] > 0)
    tuning.min_energy = (float)value[1];
  if (present[2] > 0)
    tuning.crest_min = (float)value[2] / 10.0f;
  if (present[3] > 0)
    tuning.low_ratio_min = (float)value[3] / 10.0f;
  if (present[4] > 0)
    tuning.decay_ratio = (float)value[4] / 100.0f;
  if (present[5] > 0)
    tuning.watch_frames = value[5];
  if (present[6] > 0)
    tuning.gap_min_ms = value[6];
  if (present[7] > 0)
    tuning.gap_max_ms = value[7];
  if (le_knock_detector_set_tuning(knock, &tuning) < 0)
    return -1;
  le_knock_detector_set_enabled(knock, enabled);
  if (snprintf(reply, reply_size,
               "{\"enabled\":%s,\"onset_ratio\":%u,\"min_energy\":%u,"
               "\"crest_tenths\":%u,\"low_ratio_tenths\":%u,"
               "\"decay_percent\":%u,\"watch_frames\":%u,"
               "\"gap_min_ms\":%u,\"gap_max_ms\":%u}",
               enabled ? "true" : "false",
               (unsigned int)(tuning.onset_ratio + 0.5f),
               (unsigned int)(tuning.min_energy + 0.5f),
               (unsigned int)(tuning.crest_min * 10.0f + 0.5f),
               (unsigned int)(tuning.low_ratio_min * 10.0f + 0.5f),
               (unsigned int)(tuning.decay_ratio * 100.0f + 0.5f),
               tuning.watch_frames, tuning.gap_min_ms,
               tuning.gap_max_ms) >= (int)reply_size)
    return -1;
  return 0;
}

/*
 * Smoke alarm T3 events use the same subscriber stream as knocks. They are
 * reported as smoke_alarm_detected and never start a voice turn; buttond
 * passes them on to Home Assistant's sound event entity.
 */
static void
publish_smoke_alarm_event(struct waked_ipc *ipc,
                          const struct le_smoke_alarm_event *event) {
  char data[128];
  char message[LE_ADAPTER_MSG_MAX];
  int length;

  ++ipc->smoke_alarm_count;
  if (snprintf(data, sizeof(data), "{\"detection_sample\":%llu,\"pulses\":%u}",
               (unsigned long long)event->detection_sample,
               event->pulses) >= (int)sizeof(data))
    return;
  length = le_adapter_format_event(message, sizeof(message),
                                   "smoke_alarm_detected", data);
  if (length < 0)
    return;
  send_to_wake_subscribers(ipc, message, length);
}

#ifdef LE_WAKE_ENABLED
/* Wake near-miss floor. Peaks at or above this, with speech, that stay under
 * the accept threshold are kept as clips when the owner has enabled them. */
#define WAKE_NEAR_MISS_FLOOR 0.35f

/*
 * Runs on the wake inference thread. Each near miss, and each accepted wake,
 * is one bounded clip write, taken only when the owner has enabled that kind
 * of capture; the settings file is read here, so a change applies on the next
 * window without a restart.
 */
static void wake_near_miss_received(const struct le_wake_near_miss *miss,
                                    const int16_t *samples, size_t count,
                                    void *opaque) {
  struct le_voice_clip_settings settings;
  const char *directory = le_voice_clip_directory();
  int wanted;
  char id[LE_VOICE_CLIP_ID_MAX];
  const char *ids[1];

  (void)opaque;
  if (le_voice_clip_settings_load(directory, &settings) != 0)
    return;
  wanted = miss->accepted ? settings.wake_enabled : settings.near_miss_enabled;
  if (!wanted)
    return;
  if (count > LE_VOICE_CLIP_MAX_SAMPLES)
    count = LE_VOICE_CLIP_MAX_SAMPLES;
  if (le_voice_clip_write_id(directory,
                             miss->accepted ? LE_VOICE_CLIP_KIND_WAKE
                                            : LE_VOICE_CLIP_KIND_NEAR,
                             samples, count, (long long)time(NULL), id,
                             sizeof(id)) < 0) {
    fprintf(stderr, "waked: %s clip not stored\n",
            miss->accepted ? "wake" : "near-miss");
    return;
  }
  /* Off unless the owner saved an upload server; never waits on the network. */
  ids[0] = id;
  if (le_voice_clip_upload_send(directory, ids, 1) < 0)
    fprintf(stderr, "waked: clip upload could not be started\n");
}
#endif

/*
 * "stop" heard while armed. It goes out at once on the subscriber stream as
 * its own event type: no arbitration (only the device that is sounding is
 * armed), no wake LED, and no wake_detected, so it never starts a turn.
 */
static void publish_stop_event(struct waked_ipc *ipc,
                               const struct le_wake_event *event) {
  char data[160];
  char message[LE_ADAPTER_MSG_MAX];
  int length;

  ++ipc->stop_count;
  fprintf(stderr, "waked: stop word sample=%llu score=%.6f vad_score=%.3f\n",
          (unsigned long long)event->detection_sample, event->score,
          event->vad_score);
  if (snprintf(data, sizeof(data),
               "{\"detection_sample\":%llu,\"score\":%.6f,"
               "\"cutoff\":%.3f}",
               (unsigned long long)event->detection_sample, event->score,
               event->cutoff) >= (int)sizeof(data))
    return;
  length =
      le_adapter_format_event(message, sizeof(message), "stop_detected", data);
  if (length < 0)
    return;
  send_to_wake_subscribers(ipc, message, length);
}

static void publish_wake_event(struct waked_ipc *ipc,
                               const struct le_wake_event *event) {
  char data[512];
  char message[LE_ADAPTER_MSG_MAX];
  int length;

  ++ipc->detected_count;
  ipc->last_event = *event;
  mic_beam_lock(ipc->mic_socket, ipc->beam_lock_ms);
  if (mic_lanes_active && ipc->beam_lock_ms)
    le_mic_lanes_lock(&mic_lanes,
                      monotonic_milliseconds() + ipc->beam_lock_ms);
  if (le_wake_led_trigger(&ipc->led, monotonic_nanoseconds()) != LE_ADAPTER_OK)
    fprintf(stderr, "waked: warning: unable to start wake LED indicator\n");
  fprintf(stderr,
          "waked: wake_event sample=%llu score=%.6f cutoff=%.3f "
          "vad_score=%.3f playback=%s model=%s\n",
          (unsigned long long)event->detection_sample, event->score,
          event->cutoff, event->vad_score,
          event->playback_active ? "true" : "false",
          event->model_name);
  if (snprintf(data, sizeof(data),
               "{\"detection_sample\":%llu,\"score\":%.6f,"
               "\"cutoff\":%.3f,\"vad_score\":%.3f,\"playback_active\":%s,"
               "\"model\":\"%s\"}",
               (unsigned long long)event->detection_sample, event->score,
               event->cutoff, event->vad_score,
               event->playback_active ? "true" : "false",
               event->model_name) >= (int)sizeof(data))
    return;
  length =
      le_adapter_format_event(message, sizeof(message), "wake_detected", data);
  if (length < 0)
    return;
  send_to_wake_subscribers(ipc, message, length);
}

static uint64_t monotonic_milliseconds(void) {
  return monotonic_nanoseconds() / 1000000ULL;
}

/* Copy up to PREROLL_SAMPLES of cleaned audio ending at detection_sample
 * into window; returns how many samples it copied. */
static size_t preroll_window(const struct waked_ipc *ipc,
                             uint64_t detection_sample, int16_t *window) {
  uint64_t end = detection_sample, start, held;
  size_t count, i, position;

  if (!ipc->preroll || !ipc->samples_written)
    return 0;
  if (end > ipc->samples_written)
    end = ipc->samples_written;
  held = ipc->samples_written < PREROLL_SAMPLES ? ipc->samples_written
                                                : PREROLL_SAMPLES;
  start = end > PREROLL_SAMPLES ? end - PREROLL_SAMPLES : 0;
  if (start < ipc->samples_written - held)
    start = ipc->samples_written - held;
  if (end <= start)
    return 0;
  count = (size_t)(end - start);
  /* *preroll_position is where sample samples_written goes next. */
  position = (*ipc->preroll_position + PREROLL_SAMPLES -
              (size_t)(ipc->samples_written - start)) %
             PREROLL_SAMPLES;
  for (i = 0; i < count; ++i)
    window[i] = ipc->preroll[(position + i) % PREROLL_SAMPLES];
  return count;
}

/* Level of the ARB_LEVEL_SAMPLES before the detection and the wake word's
 * signal-to-noise ratio over the whole preroll before it. */
static int wake_level(const struct waked_ipc *ipc, uint64_t detection_sample,
                      int *snr) {
  static int16_t window[PREROLL_SAMPLES];
  size_t count = preroll_window(ipc, detection_sample, window), level_count;

  *snr = 0;
  if (!count)
    return LE_WAKE_ARB_LEVEL_MIN;
  *snr = le_wake_snr(window, count);
  level_count = count < ARB_LEVEL_SAMPLES ? count : ARB_LEVEL_SAMPLES;
  return le_wake_level(window + count - level_count, level_count);
}

/* A detection from the wake model that the second before it does not
 * support: clipped, a lone thump, or silence.  Logged and counted. */
static int false_wake_refused(struct waked_ipc *ipc,
                              const struct le_wake_event *event) {
  static int16_t window[PREROLL_SAMPLES];
  struct le_false_wake_result result;
  size_t count;

  if (!ipc->false_wake_guard.enabled)
    return 0;
  count = preroll_window(ipc, event->detection_sample, window);
  if (!le_false_wake_guard_evaluate(&ipc->false_wake_guard, window, count,
                                    event->score, &result))
    return 0;
  ++ipc->false_wake_count;
  fprintf(stderr,
          "waked: wake refused (%s) sample=%llu score=%.6f mic_clip=%.4f "
          "clean_clip=%.4f transient=%.1f loud_frames=%u rms=%.1f\n",
          le_false_wake_reason(&result),
          (unsigned long long)event->detection_sample, event->score,
          result.raw_clip_ratio, result.clean_clip_ratio,
          result.transient_ratio, result.loud_frames, result.rms);
  return 1;
}

static void publish_wake_yielded(struct waked_ipc *ipc,
                                 const struct le_wake_event *event);

/* A wake was detected here. With nearest-device answering on, it is held
 * until the other devices' claims are in; otherwise it goes out at once. */
static void wake_detected_here(struct waked_ipc *ipc,
                               const struct le_wake_event *event) {
  int level, snr, rc;

  if (ipc->arb_pending) {
    fprintf(stderr, "waked: wake ignored: the previous one is "
                    "still being settled\n");
    return;
  }
  level = wake_level(ipc, event->detection_sample, &snr);
  rc = le_wake_arbiter_claim(&ipc->arbiter, monotonic_milliseconds(),
                             (long long)time(NULL), snr, level,
                             le_wake_score_milli(event->score));
  if (rc == LE_WAKE_ARB_OFF) {
    publish_wake_event(ipc, event);
  } else if (rc == LE_WAKE_ARB_PENDING) {
    ipc->arb_pending = 1;
    ipc->arb_event = *event;
  } else if (rc == LE_WAKE_ARB_LOST) {
    /* Another Echo's claim was already in: this one stands down at once, and
     * subscribers must hear that just as they do after a lost window. */
    publish_wake_yielded(ipc, event);
  }
}

/*
 * Another Echo heard this wake word better and answers it. Subscribers learn
 * that this device stood down, so presence sensors (esphomed's Voice heard)
 * follow the Echo that answered rather than every Echo that heard speech.
 */
static void publish_wake_yielded(struct waked_ipc *ipc,
                                 const struct le_wake_event *event) {
  char data[64];
  char message[LE_ADAPTER_MSG_MAX];
  int length;

  if (snprintf(data, sizeof(data), "{\"detection_sample\":%llu}",
               (unsigned long long)event->detection_sample) >=
      (int)sizeof(data))
    return;
  length =
      le_adapter_format_event(message, sizeof(message), "wake_yielded", data);
  if (length < 0)
    return;
  send_to_wake_subscribers(ipc, message, length);
}

static void arbiter_tick(struct waked_ipc *ipc) {
  int rc = le_wake_arbiter_tick(&ipc->arbiter, monotonic_milliseconds(),
                                (long long)time(NULL));

  if (!ipc->arb_pending || rc == LE_WAKE_ARB_PENDING)
    return;
  ipc->arb_pending = 0;
  /* WON, or switched off mid-window (IDLE): answer as before. */
  if (rc != LE_WAKE_ARB_LOST)
    publish_wake_event(ipc, &ipc->arb_event);
  else
    publish_wake_yielded(ipc, &ipc->arb_event);
}

#ifdef LE_WAKE_ENABLED
static void wake_event_received(const struct le_wake_event *event,
                                void *opaque) {
  struct waked_ipc *ipc = opaque;

  if (write(ipc->event_pipe[1], event, sizeof(*event)) < 0 && errno != EAGAIN &&
      errno != EWOULDBLOCK)
    running = 0;
}
#endif

static int parse_sensitivity(const char *args, int *sensitivity) {
  const char *value = strstr(args, "\"sensitivity\"");
  char *end;
  long parsed;

  if (!value || !(value = strchr(value, ':')))
    return -1;
  errno = 0;
  parsed = strtol(value + 1, &end, 10);
  if (errno || end == value + 1 || parsed < 0 || parsed > 100)
    return -1;
  *sensitivity = (int)parsed;
  return 0;
}

/*
 * Free the slot of any subscriber that has hung up. A slot was otherwise
 * freed only when a send to it failed, and event sends happen only on a wake
 * word: a client that subscribed and went away while the room was quiet held
 * its slot indefinitely, and a few of those made every later subscriber --
 * including the satellite's wake path -- fail with "subscriber limit
 * reached". Subscribers never send after subscribing, so an orderly EOF or a
 * socket error on a non-blocking peek means the peer is gone.
 */
static int subscriber_gone(int fd) {
  char byte;
  ssize_t count = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);

  if (count == 0)
    return 1;
  if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
    return 1;
  return 0;
}

static void reap_subscribers(struct waked_ipc *ipc) {
  size_t i;

  for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
    if (ipc->subscribers[i] >= 0 && subscriber_gone(ipc->subscribers[i])) {
      close(ipc->subscribers[i]);
      ipc->subscribers[i] = -1;
    }
  }
  for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
    if (ipc->audio_subscribers[i] >= 0 &&
        subscriber_gone(ipc->audio_subscribers[i])) {
      close(ipc->audio_subscribers[i]);
      ipc->audio_subscribers[i] = -1;
    }
  }
}

static int add_subscriber(struct waked_ipc *ipc, int client_fd) {
  size_t i;

  for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
    if (ipc->subscribers[i] < 0) {
      ipc->subscribers[i] = client_fd;
      return 0;
    }
  }
  return -1;
}

static int add_audio_subscriber(struct waked_ipc *ipc, int client_fd) {
  size_t i;

  if (set_nonblocking(client_fd) < 0)
    return -1;
  for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
    if (ipc->audio_subscribers[i] < 0) {
      ipc->audio_subscribers[i] = client_fd;
      return 0;
    }
  }
  return -1;
}

static void publish_audio_frame(struct waked_ipc *ipc, uint64_t first_sample,
                                const int16_t *samples, size_t count,
                                uint16_t flags) {
  size_t i;

  for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
    int fd = ipc->audio_subscribers[i];

    if (fd < 0)
      continue;
    if (le_voice_stream_write_frame(fd, first_sample, samples, count, flags) <
        0) {
      close(fd);
      ipc->audio_subscribers[i] = -1;
    }
  }
}

/* Arm the stop word while any owner's hold is live. */
static void stop_update(struct waked_ipc *ipc,
                        struct le_wake_worker *wake_worker) {
  uint64_t now = monotonic_milliseconds();
  int armed = 0, i;

  for (i = 0; i < WAKE_STOP_OWNERS; ++i) {
    if (ipc->stop_until_ms[i] && ipc->stop_until_ms[i] <= now)
      ipc->stop_until_ms[i] = 0;
    if (ipc->stop_until_ms[i])
      armed = 1;
  }
  if (armed == ipc->stop_armed)
    return;
  ipc->stop_armed = armed;
#ifdef LE_WAKE_ENABLED
  (void)le_wake_worker_set_stop_active(wake_worker, armed);
#else
  (void)wake_worker;
#endif
  fprintf(stderr, "waked: stop word %s\n", armed ? "armed" : "disarmed");
}

static void handle_control_client(struct waked_ipc *ipc,
                                  struct le_wake_worker *wake_worker,
                                  const struct waked_metrics *metrics,
                                  int client_fd) {
  char message[LE_ADAPTER_MSG_MAX];
  char command[64];
  char status[2048];
  char arbitration[320];
  char *args = NULL;
  unsigned long id = 0;

#ifndef LE_WAKE_ENABLED
  (void)wake_worker;
#endif
  if (read_request_line(client_fd, message, sizeof(message)) < 0 ||
      le_adapter_parse_request(message, command, sizeof(command), &args, &id) <
          0) {
    (void)respond(client_fd, id, 0, "malformed request");
    close(client_fd);
    return;
  }
  if (!strcmp(command, "status")) {
    int model_loaded = 0, inference_age_ms = -1, stop_loaded = 0;
    int capture_age_ms =
        le_wake_age_ms(monotonic_nanoseconds(), metrics->last_capture_ns);
    uint64_t dropped_blocks = 0;
    unsigned int max_inference_us = 0;
#ifdef LE_WAKE_ENABLED
    model_loaded = le_wake_worker_health(wake_worker, &inference_age_ms);
    stop_loaded = le_wake_worker_has_stop(wake_worker);
    /* The owner asked for these live: they used to appear only in the
     * shutdown summary, after the moment they are useful for. */
    (void)le_wake_worker_status(wake_worker, &dropped_blocks,
                                &max_inference_us);
#endif
    if (le_wake_arbiter_status_json(&ipc->arbiter, arbitration,
                                    sizeof(arbitration)) < 0)
      snprintf(arbitration, sizeof(arbitration), "null");
    snprintf(status, sizeof(status),
             "{\"enabled\":true,\"wake_word\":\"%s\","
             "\"model_status\":\"%s\",\"sensitivity\":%d,"
             "\"cooldown_ms\":1750,\"detected_count\":%u,"
             "\"cpu_cost\":17,\"memory_cost_mb\":6,"
             "\"vad_active\":%s,\"vad_floor_rms\":%u,"
             "\"vad_noise_energy\":%llu,\"aec_active\":%s,"
             "\"model_loaded\":%s,\"processed_frames\":%llu,"
             "\"capture_active\":%s,\"capture_age_ms\":%d,"
             "\"inference_active\":%s,\"inference_age_ms\":%d,"
             "\"dropped_blocks\":%llu,\"max_inference_us\":%u,"
             "\"knock_enabled\":%s,\"knock_count\":%u,\"knock_held_frames\":%u,"
             "\"smoke_alarm_enabled\":%s,\"smoke_alarm_count\":%u,"
             "\"false_wake_guard\":%s,\"false_wake_count\":%u,"
             "\"per_microphone_aec\":{\"active\":%s,\"lanes\":%u,"
             "\"aec3\":%s,\"aec_frames\":%lu},"
             "\"nearest_answers\":%s,"
             "\"stop_word\":\"%s\",\"stop_armed\":%s,\"stop_count\":%u,"
             "\"stop_sensitivity\":%d,"
             "\"model\":\"%s\"}",
             ipc->wake_phrase, model_loaded ? "loaded" : "unavailable",
             ipc->sensitivity, ipc->detected_count,
             metrics->vad_active ? "true" : "false", metrics->vad_floor_rms,
             (unsigned long long)metrics->vad_noise_energy,
             metrics->playback_active ? "true" : "false",
             model_loaded ? "true" : "false",
             (unsigned long long)metrics->processed_frames,
             metrics->processed_frames &&
                     le_wake_recent(capture_age_ms, LE_WAKE_CAPTURE_STALE_MS)
                 ? "true"
                 : "false",
             capture_age_ms,
             model_loaded && le_wake_recent(inference_age_ms,
                                            LE_WAKE_INFERENCE_STALE_MS)
                 ? "true"
                 : "false",
             inference_age_ms, (unsigned long long)dropped_blocks,
             max_inference_us, ipc->knock.enabled ? "true" : "false",
             ipc->knock_count, ipc->knock_held_frames,
             ipc->smoke_alarm.enabled ? "true" : "false",
             ipc->smoke_alarm_count,
             ipc->false_wake_guard.enabled ? "true" : "false",
             ipc->false_wake_count,
             mic_lanes_active ? "true" : "false",
             mic_lanes_active ? mic_lanes.count : 0U,
             mic_lanes_active && mic_lanes.aec3 ? "true" : "false",
             mic_lanes_active ? mic_lanes.aec_frames : 0UL, arbitration,
             stop_loaded ? "available" : "missing",
             ipc->stop_armed ? "true" : "false", ipc->stop_count,
             ipc->stop_sensitivity,
             ipc->wake_model);
    (void)respond(client_fd, id, 1, status);
  } else if (!strcmp(command, "subscribe")) {
    if (add_subscriber(ipc, client_fd) < 0) {
      (void)respond(client_fd, id, 0, "subscriber limit reached");
      close(client_fd);
      return;
    }
    if (respond(client_fd, id, 1, "{\"subscribed\":true}") < 0) {
      size_t i;
      for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
        if (ipc->subscribers[i] == client_fd)
          ipc->subscribers[i] = -1;
      }
      close(client_fd);
    }
    return;
  } else if (!strcmp(command, "stream_audio")) {
    if (add_audio_subscriber(ipc, client_fd) < 0) {
      (void)respond(client_fd, id, 0, "audio subscriber limit reached");
      close(client_fd);
      return;
    }
    if (respond(client_fd, id, 1,
                "{\"streaming\":true,\"format\":\"pcm_s16_le\","
                "\"sample_rate\":16000,\"channels\":1,"
                "\"frame_header_bytes\":24,"
                "\"sample_indexed\":true}") < 0) {
      size_t i;

      for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
        if (ipc->audio_subscribers[i] == client_fd)
          ipc->audio_subscribers[i] = -1;
      }
      close(client_fd);
    }
    return;
  } else if (!strcmp(command, "set_sensitivity")) {
    int sensitivity;

    if (parse_sensitivity(args, &sensitivity) < 0
#ifdef LE_WAKE_ENABLED
        || le_wake_worker_set_sensitivity(wake_worker, sensitivity) < 0
#endif
    )
      (void)respond(client_fd, id, 0, "invalid sensitivity");
    else {
      ipc->sensitivity = sensitivity;
      (void)respond(client_fd, id, 1, "{}");
    }
  } else if (!strcmp(command, "set_stop_sensitivity")) {
    int sensitivity;

    if (parse_sensitivity(args, &sensitivity) < 0
#ifdef LE_WAKE_ENABLED
        || le_wake_worker_set_stop_sensitivity(wake_worker, sensitivity) < 0
#endif
    )
      (void)respond(client_fd, id, 0, "invalid stop sensitivity");
    else {
      ipc->stop_sensitivity = sensitivity;
      (void)respond(client_fd, id, 1, "{}");
    }
  } else if (!strcmp(command, "tuner_watch")) {
    /* The control centre's tuner page is open: keep trace files and peak
     * audio under LIBREECHO_TUNER_DIR for another LE_TUNER_WATCH_MS. */
#ifdef LE_WAKE_ENABLED
    le_wake_worker_tuner_watch(wake_worker);
    (void)respond(client_fd, id, 1, "{\"watching\":true}");
#else
    (void)respond(client_fd, id, 0, "wake model runtime unavailable");
#endif
  } else if (!strcmp(command, "tuner_forget")) {
#ifdef LE_WAKE_ENABLED
    le_wake_worker_tuner_forget(wake_worker);
    (void)respond(client_fd, id, 1, "{\"forgotten\":true}");
#else
    (void)respond(client_fd, id, 0, "wake model runtime unavailable");
#endif
  } else if (!strcmp(command, "set_word")) {
    char word[16];
    size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;

    if (!args || length == LE_ADAPTER_MSG_MAX ||
        !json_valid_object(args, length) ||
        json_duplicate_key(args, length, "word") ||
        json_get_string_top_level(args, "word", word, sizeof(word)) != 1 ||
        (strcmp(word, "Alexa") && strcmp(word, "alexa")))
      (void)respond(client_fd, id, 0,
                    "only the Alexa development model is installed");
#ifdef LE_WAKE_ENABLED
    else if (le_wake_worker_reload(wake_worker) < 0)
      (void)respond(client_fd, id, 0, "wake model reload failed");
    else
      (void)respond(client_fd, id, 1, "{}");
#else
    else
      (void)respond(client_fd, id, 0, "wake model runtime unavailable");
#endif
  } else if (!strcmp(command, "set_knock")) {
    char reply[320];

    if (knock_request(&ipc->knock, args, reply, sizeof(reply)) < 0)
      (void)respond(client_fd, id, 0,
                    "enabled must be a single top-level boolean and "
                    "tuning values must be in range");
    else
      (void)respond(client_fd, id, 1, reply);
  } else if (!strcmp(command, "set_smoke_alarm")) {
    size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;
    int enabled = 0;

    if (!args || length == LE_ADAPTER_MSG_MAX ||
        !json_valid_object(args, length) ||
        json_duplicate_key(args, length, "enabled") ||
        json_get_top_level_bool(args, length, "enabled", &enabled) != 1)
      (void)respond(client_fd, id, 0,
                    "enabled must be a single top-level boolean");
    else {
      le_smoke_alarm_detector_set_enabled(&ipc->smoke_alarm, enabled);
      (void)respond(client_fd, id, 1,
                    enabled ? "{\"enabled\":true}" : "{\"enabled\":false}");
    }
  } else if (!strcmp(command, "set_false_wake_guard")) {
    size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;
    int enabled = 0;

    if (!args || length == LE_ADAPTER_MSG_MAX ||
        !json_valid_object(args, length) ||
        json_duplicate_key(args, length, "enabled") ||
        json_get_top_level_bool(args, length, "enabled", &enabled) != 1)
      (void)respond(client_fd, id, 0,
                    "enabled must be a single top-level boolean");
    else {
      le_false_wake_guard_set_enabled(&ipc->false_wake_guard, enabled);
      (void)respond(client_fd, id, 1,
                    enabled ? "{\"enabled\":true}" : "{\"enabled\":false}");
    }
  } else if (!strcmp(command, "set_stop")) {
    size_t length = args ? strnlen(args, LE_ADAPTER_MSG_MAX) : 0;
    char owner[16];
    int active = 0, slot = -1, i;

    if (args && length < LE_ADAPTER_MSG_MAX &&
        json_valid_object(args, length) &&
        !json_duplicate_key(args, length, "owner") &&
        !json_duplicate_key(args, length, "active") &&
        json_get_string_top_level(args, "owner", owner, sizeof(owner)) == 1 &&
        json_get_top_level_bool(args, length, "active", &active) == 1)
      for (i = 0; i < WAKE_STOP_OWNERS; ++i)
        if (!strcmp(owner, wake_stop_owner_names[i]))
          slot = i;
    if (slot < 0)
      (void)respond(client_fd, id, 0,
                    "set_stop needs an owner (esphome or timer) and a "
                    "boolean active");
    else {
      ipc->stop_until_ms[slot] =
          active ? monotonic_milliseconds() + WAKE_STOP_HOLD_MS : 0;
      stop_update(ipc, wake_worker);
      (void)respond(client_fd, id, 1,
                    ipc->stop_armed ? "{\"armed\":true}" : "{\"armed\":false}");
    }
  } else if (!strcmp(command, "test")) {
    const struct le_wake_event event = {metrics->processed_frames *
                                            LE_VOICE_AEC_FRAME_SAMPLES,
                                        1.0f, 1.0f, 0.0f, 0,
                                        "synthetic-test", 0};

    /* Settled like a real wake, so the owner can try the
     * nearest-device setting from any device. */
    wake_detected_here(ipc, &event);
    (void)respond(client_fd, id, 1, "{\"detected\":true}");
  } else if (!strcmp(command, "listen")) {
    /*
     * Push-to-talk (#372): the action button starts a turn as if the wake
     * word had been heard. Subscribers -- the on-device pipeline, the
     * Home Assistant satellite, a live session -- cannot tell it from a
     * detection, which is the point; the model name says where it came
     * from in the log and the voice history. The turn starts at the
     * current sample, so nothing before the press is sent as speech.
     */
    const struct le_wake_event event = {
        metrics->processed_frames * LE_VOICE_AEC_FRAME_SAMPLES, 1.0f, 1.0f,
        0.0f, metrics->playback_active, "button", 0};

    publish_wake_event(ipc, &event);
    (void)respond(client_fd, id, 1, "{\"listening\":true}");
  } else {
    (void)respond(client_fd, id, 0, "unknown command");
  }
  close(client_fd);
}

static int
process_frame(struct le_voice_aec *aec, struct le_voice_aec_guard *guard,
              struct le_voice_reference *reference, struct le_voice_vad *vad,
              struct le_wake_worker *wake_worker, struct waked_ipc *ipc,
              const int16_t *input, uint64_t frame_ns, int16_t *preroll,
              size_t *preroll_position, int dump_fd, uint64_t dump_limit,
              struct waked_metrics *metrics) {
  int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
  int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
  int16_t cancelled[LE_VOICE_AEC_FRAME_SAMPLES];
  struct le_voice_vad_result vad_result;
  float vad_score;
  uint64_t now_ns = monotonic_nanoseconds();
  int playback_active =
      le_voice_reference_active(reference, now_ns, REFERENCE_TIMEOUT_NS);
  size_t dump_count = LE_VOICE_AEC_FRAME_SAMPLES;
  int16_t beam[LE_VOICE_AEC_FRAME_SAMPLES];
  const int16_t *microphone = input;

  metrics->playback_active = playback_active;
  /* The guard places the reference by when this frame was captured, which
   * the main loop estimates from when its read burst arrived. */
  (void)le_voice_aec_guard_update(guard, aec, reference, playback_active,
                                  frame_ns);
  if (playback_active)
    le_voice_reference_read(reference, far_end, LE_VOICE_AEC_FRAME_SAMPLES);
  /* Lanes from micd: cancel on each microphone, then beamform here. */
  if (mic_lanes_active) {
    if (le_mic_lanes_process(&mic_lanes, input,
                             playback_active ? far_end : NULL,
                             playback_active, monotonic_milliseconds(),
                             beam))
      mic_beam_report(ipc->mic_socket);
    microphone = beam;
  }
  /* Microphone clipping before the deferred gain: real overload only. */
  le_false_wake_guard_observe(&ipc->false_wake_guard, microphone,
                              LE_VOICE_AEC_FRAME_SAMPLES);
  if (playback_active) {
    le_voice_aec_process(aec, microphone, far_end, clean);
    (void)le_voice_aec_guard_track(guard, aec, reference, microphone, far_end,
                                   clean, LE_VOICE_AEC_FRAME_SAMPLES, now_ns);
    /* After the guard: it judges the linear canceller alone. */
    le_voice_aec_post(aec, clean);
    ++metrics->aec_frames;
  } else {
    le_voice_aec_post_idle(aec);
    memset(far_end, 0, sizeof(far_end));
    memcpy(clean, microphone, sizeof(clean));
  }
  /* The capture keeps the canceller's view: mic and output at one scale. */
  memcpy(cancelled, clean, sizeof(cancelled));
  apply_deferred_gain(clean, LE_VOICE_AEC_FRAME_SAMPLES);
  vad_result = le_voice_vad_process(vad, clean, LE_VOICE_AEC_FRAME_SAMPLES);
  vad_score = vad_result.noise_energy
                  ? (float)vad_result.frame_energy /
                        (float)(vad_result.noise_energy * 6U)
                  : 0.0f;
  if (vad_score > 1.0f)
    vad_score = 1.0f;
  aec_capture_frame(microphone, far_end, cancelled, LE_VOICE_AEC_FRAME_SAMPLES,
                    playback_active, vad_result.active);
  metrics->vad_active = vad_result.active;
  metrics->vad_noise_energy = vad_result.noise_energy;
  if (vad_result.active)
    ++metrics->vad_active_frames;
  preroll_write(preroll, preroll_position, clean, LE_VOICE_AEC_FRAME_SAMPLES);
  ++metrics->processed_frames;
  ipc->samples_written = metrics->processed_frames * LE_VOICE_AEC_FRAME_SAMPLES;
  metrics->last_capture_ns = now_ns;
  publish_audio_frame(
      ipc, (metrics->processed_frames - 1U) * LE_VOICE_AEC_FRAME_SAMPLES, clean,
      LE_VOICE_AEC_FRAME_SAMPLES,
      (playback_active ? LE_VOICE_STREAM_FLAG_PLAYBACK : 0U) |
          (vad_result.active ? LE_VOICE_STREAM_FLAG_VOICE : 0U));
  /*
   * The device's own playback (a bass line, a drum hit, a chime) reaches the
   * microphones through the same body a knuckle does, and the echo canceller
   * does not remove it reliably at those frequencies. Knocks are therefore not
   * screened while the speaker plays, as the wake path already marks those
   * frames with LE_VOICE_STREAM_FLAG_PLAYBACK. A sequence half counted when
   * playback starts is dropped, so a beat plus a real knock is never a double.
   * The smoke alarm pattern keeps running: an alarm during music matters.
   */
  if (ipc->knock.enabled) {
    struct le_knock_event knock;

    if (playback_active) {
      if (!ipc->knock_held)
        le_knock_detector_set_enabled(&ipc->knock, 1);
      ipc->knock_held = 1;
      ++ipc->knock_held_frames;
    } else {
      ipc->knock_held = 0;
      if (le_knock_detector_process(&ipc->knock, clean, &knock))
        publish_knock_event(ipc, &knock);
    }
  }
  if (ipc->smoke_alarm.enabled) {
    struct le_smoke_alarm_event alarm;

    if (le_smoke_alarm_detector_process(&ipc->smoke_alarm, clean, &alarm))
      publish_smoke_alarm_event(ipc, &alarm);
  }

#ifdef LE_WAKE_ENABLED
  if (wake_worker && wake_worker->implementation) {
    const struct le_wake_observation observation = {
        metrics->processed_frames * LE_VOICE_AEC_FRAME_SAMPLES, vad_score,
        vad_result.active, playback_active};

    /*
     * The bounded worker keeps engine inference off the 10 ms AFE path.
     * Every frame, including silence, is submitted continuously.
     */
    if (le_wake_worker_submit(wake_worker, clean, LE_VOICE_AEC_FRAME_SAMPLES,
                              &observation) < 0)
      return -1;
  }
#else
  (void)wake_worker;
#endif

  if (dump_fd < 0 || metrics->dump_samples >= dump_limit)
    return 0;
  if (dump_count > dump_limit - metrics->dump_samples)
    dump_count = (size_t)(dump_limit - metrics->dump_samples);
  if (write_all(dump_fd, clean, dump_count * sizeof(clean[0])) < 0)
    return -1;
  metrics->dump_samples += dump_count;
  return metrics->dump_samples >= dump_limit ? 1 : 0;
}

static const char *wake_second_name(const char *directory) {
  const char *slash = strrchr(directory, '/');

  return slash ? slash + 1 : directory;
}

static int run_waked(const struct waked_config *config) {
  struct le_voice_reference reference;
  struct le_voice_aec aec;
  struct le_voice_aec_guard aec_guard;
  struct le_voice_vad vad;
  struct le_wake_worker wake_worker;
  struct le_wake_worker_metrics wake_metrics;
  struct waked_metrics metrics;
  struct waked_ipc ipc;
  unsigned char microphone_bytes[MIC_BUFFER_BYTES];
  size_t microphone_used = 0;
  int16_t *preroll = NULL;
  size_t preroll_position = 0;
  uint64_t dump_limit = (uint64_t)config->dump_seconds * LE_VOICE_AEC_RATE;
  int microphone_fd = -1;
  int dump_fd = -1;
  int result = -1;
  size_t i;

  memset(&reference, 0, sizeof(reference));
  reference.fd = -1;
  memset(&aec, 0, sizeof(aec));
  le_voice_aec_guard_init(&aec_guard, LE_VOICE_AEC_GUARD_STATUS_PATH);
  memset(&wake_worker, 0, sizeof(wake_worker));
  memset(&wake_metrics, 0, sizeof(wake_metrics));
  memset(&metrics, 0, sizeof(metrics));
  metrics.vad_floor_rms = config->vad_floor_rms;
  memset(&ipc, 0, sizeof(ipc));
  le_knock_detector_init(&ipc.knock);
  le_smoke_alarm_detector_init(&ipc.smoke_alarm);
  le_false_wake_guard_set_enabled(&ipc.false_wake_guard, 1);
  ipc.mic_socket = config->mic_socket;
  ipc.beam_lock_ms = config->beam_lock_ms;
  ipc.listen_fd = -1;
  ipc.event_pipe[0] = -1;
  ipc.event_pipe[1] = -1;
  if (le_wake_model_label(config->model_directory, ipc.wake_phrase,
                          sizeof(ipc.wake_phrase), ipc.wake_model,
                          sizeof(ipc.wake_model)) < 0) {
    snprintf(ipc.wake_phrase, sizeof(ipc.wake_phrase), "%s",
             LE_WAKE_MODEL_STOCK_PHRASE);
    snprintf(ipc.wake_model, sizeof(ipc.wake_model), "%s",
             LE_WAKE_MODEL_STOCK_NAME);
  }
  le_wake_arbiter_init(&ipc.arbiter, DEFAULT_WEB_CONFIG, DEFAULT_PEER_KEY, 1);
  le_wake_led_init(&ipc.led, config->led_socket);
  ipc.sensitivity = config->wake_sensitivity;
  ipc.stop_sensitivity = 50;
  for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i)
    ipc.subscribers[i] = -1;
  for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i)
    ipc.audio_subscribers[i] = -1;
  preroll = (int16_t *)calloc(PREROLL_SAMPLES, sizeof(*preroll));
  if (!preroll)
    goto out;
  ipc.preroll = preroll;
  ipc.preroll_position = &preroll_position;
  le_wake_arbiter_reload(&ipc.arbiter, monotonic_milliseconds());
  ipc.listen_fd = le_adapter_listen(config->socket_path);
  if (ipc.listen_fd < 0) {
    perror("waked: control socket");
    goto out;
  }
  if (pipe(ipc.event_pipe) < 0 || set_nonblocking(ipc.event_pipe[0]) < 0 ||
      set_nonblocking(ipc.event_pipe[1]) < 0) {
    perror("waked: event pipe");
    goto out;
  }
  if (le_voice_reference_open(&reference, config->reference_socket) < 0) {
    perror("waked: reference socket");
    goto out;
  }
  if (le_voice_aec_init(&aec, LE_VOICE_AEC_FRAME_SAMPLES,
                        LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) < 0) {
    fprintf(stderr, "waked: unable to initialize AEC\n");
    goto out;
  }
  /* Pick the canceller now so the first playback starts on it. */
  aec3_voice_poll(&aec);
  aec_engine_poll(&aec);
  if (aec.engine == LE_VOICE_AEC_ENGINE_SPEEX)
    fprintf(stderr, "waked: echo canceller speex\n");
  le_voice_vad_init(&vad);
  if (le_voice_vad_set_floor_rms(&vad, config->vad_floor_rms) < 0)
    goto out;
#ifdef LE_WAKE_ENABLED
  {
    const char *second_name = NULL;
    const char *second_path = NULL;

    if (config->second_model_directory) {
      second_name = wake_second_name(config->second_model_directory);
      second_path = config->second_model_directory;
      fprintf(stderr, "waked: second wake word %s\n", second_name);
    }
    if (le_wake_worker_start_words(&wake_worker, config->model_directory,
                                   config->wake_threads,
                                   config->wake_sensitivity, second_path,
                                   second_name, wake_event_received, &ipc) < 0)
      goto out;
  }
  if (le_wake_worker_set_near_miss(&wake_worker, WAKE_NEAR_MISS_FLOOR,
                                   wake_near_miss_received, NULL) < 0)
    goto out;
#endif
  microphone_fd = connect_mic_stream(config->mic_socket);
  if (microphone_fd < 0) {
    perror("waked: microphone stream");
    goto out;
  }
  mic_lanes_start(mic_stream_lanes_mask, le_voice_aec_aec3_voice(&aec));
  if (config->dump_path) {
    dump_fd = open(config->dump_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (dump_fd < 0) {
      perror("waked: dump output");
      goto out;
    }
  }
  fprintf(stderr,
          "waked: running (16 kHz, frame=10 ms, AEC tail=200 ms, "
          "preroll=3 s, vad-floor=%u RMS, wake=%s)\n",
          config->vad_floor_rms,
#ifdef LE_WAKE_ENGINE_MWW
          "microwakeword-tflm"
#else
          "disabled"
#endif
  );

#ifdef LE_WAKE_ENGINE_MWW
  uint64_t next_upload_retry_ms = 0;
#endif
  uint64_t next_capture_poll_ms = 0;
  uint64_t last_mic_notify_ms = 0;
  int mic_notified_playback = 0;

  while (running) {
    struct pollfd descriptors[5];
    int poll_result;
    int poll_timeout =
        le_wake_arbiter_timeout(&ipc.arbiter, monotonic_milliseconds());

    descriptors[0].fd = microphone_fd;
    descriptors[0].events = POLLIN;
    descriptors[0].revents = 0;
    descriptors[1].fd = le_voice_reference_fd(&reference);
    descriptors[1].events = POLLIN;
    descriptors[1].revents = 0;
    descriptors[2].fd = ipc.listen_fd;
    descriptors[2].events = POLLIN;
    descriptors[2].revents = 0;
    descriptors[3].fd = ipc.event_pipe[0];
    descriptors[3].events = POLLIN;
    descriptors[3].revents = 0;
    descriptors[4].fd = le_wake_arbiter_fd(&ipc.arbiter);
    descriptors[4].events = POLLIN;
    descriptors[4].revents = 0;
    if (poll_timeout < 0 || poll_timeout > 1000)
      poll_timeout = 1000;
    poll_result = poll(descriptors, 5, poll_timeout);
    if (poll_result < 0 && errno == EINTR)
      continue;
    if (poll_result < 0)
      break;
    if (le_wake_led_expire(&ipc.led, monotonic_nanoseconds()) != LE_ADAPTER_OK)
      fprintf(stderr, "waked: warning: unable to stop wake LED indicator\n");
#ifdef LE_WAKE_ENGINE_MWW
    /* Clips a server did not take wait in a queue (a trainer on a laptop that
     * left the house); retry it now and then, starting at boot. */
    if (monotonic_milliseconds() >= next_upload_retry_ms) {
      const char *clips = le_voice_clip_directory();

      next_upload_retry_ms =
          monotonic_milliseconds() + LE_VOICE_CLIP_UPLOAD_RETRY_MS;
      if (le_voice_clip_upload_pending(clips) &&
          le_voice_clip_upload_send(clips, NULL, 0) < 0)
        fprintf(stderr, "waked: queued clip upload could not be started\n");
    }
#endif
    if (monotonic_milliseconds() >= next_capture_poll_ms) {
      next_capture_poll_ms = monotonic_milliseconds() + 1000U;
      aec_capture_poll();
      aec_post_poll(&aec);
      aec3_voice_poll(&aec);
      aec_engine_poll(&aec);
      if (mic_lanes_active)
        le_mic_lanes_set_voice_scale(&mic_lanes,
                                     le_voice_aec_aec3_voice(&aec));
    }
    if (metrics.playback_active != mic_notified_playback ||
        (metrics.playback_active &&
         monotonic_milliseconds() - last_mic_notify_ms >=
             MIC_PLAYBACK_REFRESH_MS)) {
      mic_notified_playback = metrics.playback_active;
      last_mic_notify_ms = monotonic_milliseconds();
      mic_playback_notify(config->mic_socket, mic_notified_playback);
    }
    if (descriptors[1].revents & POLLIN)
      (void)le_voice_reference_drain(&reference);
    le_voice_aec_guard_status(&aec_guard, &reference,
                              le_voice_reference_active(&reference,
                                                        monotonic_nanoseconds(),
                                                        REFERENCE_TIMEOUT_NS),
                              metrics.aec_frames, monotonic_nanoseconds(), 0);
    if (descriptors[3].revents & POLLIN) {
      struct le_wake_event event;
      ssize_t count;

      while ((count = read(ipc.event_pipe[0], &event, sizeof(event))) ==
             (ssize_t)sizeof(event))
        if (event.stop)
          publish_stop_event(&ipc, &event);
        else if (!false_wake_refused(&ipc, &event))
          wake_detected_here(&ipc, &event);
    }
    stop_update(&ipc, &wake_worker);
    arbiter_tick(&ipc);
    reap_subscribers(&ipc);
    if (descriptors[2].revents & POLLIN) {
      int client_fd = le_adapter_accept(ipc.listen_fd);

      if (client_fd >= 0)
        handle_control_client(&ipc, &wake_worker, &metrics, client_fd);
    }
    if ((descriptors[0].revents & (POLLERR | POLLNVAL)) ||
        ((descriptors[0].revents & POLLHUP) &&
         !mic_stream_lanes_mask_may_switch()))
      break;
    if (descriptors[0].revents & (POLLIN | POLLHUP)) {
      ssize_t count = read(microphone_fd, microphone_bytes + microphone_used,
                           sizeof(microphone_bytes) - microphone_used);

      if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        continue;
      if (count <= 0 && mic_stream_lanes_mask_may_switch()) {
        /* micd ends the stream when the per-microphone setting changes;
         * reconnect for the other format. */
        int attempt;

        close(microphone_fd);
        microphone_fd = -1;
        microphone_used = 0;
        for (attempt = 0; attempt < 50 && running && microphone_fd < 0;
             ++attempt) {
          struct timespec pause = {0, 100000000L};

          nanosleep(&pause, NULL);
          microphone_fd = connect_mic_stream(config->mic_socket);
        }
        if (microphone_fd < 0)
          break;
        mic_lanes_start(mic_stream_lanes_mask, le_voice_aec_aec3_voice(&aec));
        continue;
      }
      if (count <= 0)
        break;
      microphone_used += (size_t)count;
      /* micd delivers its capture periods in bursts; the last whole frame
       * of a burst is the one just captured, earlier ones are 10 ms older
       * each. */
      uint64_t burst_ns = monotonic_nanoseconds();
      const size_t frame_bytes =
          LE_VOICE_AEC_FRAME_SAMPLES * sizeof(int16_t) *
          (mic_lanes_active ? mic_lanes.count : 1U);
      while (microphone_used >= frame_bytes) {
        int16_t microphone[LE_VOICE_AEC_FRAME_SAMPLES *
                           LE_VOICE_LOGICAL_CHANNELS];
        uint64_t frame_ns;
        int frame_result;

        memcpy(microphone, microphone_bytes, frame_bytes);
        memmove(microphone_bytes, microphone_bytes + frame_bytes,
                microphone_used - frame_bytes);
        microphone_used -= frame_bytes;
        frame_ns = burst_ns -
                   (uint64_t)(microphone_used / frame_bytes) * 10000000ULL;
        frame_result = process_frame(
            &aec, &aec_guard, &reference, &vad, &wake_worker, &ipc, microphone,
            frame_ns, preroll, &preroll_position, dump_fd, dump_limit,
            &metrics);
        if (frame_result < 0)
          goto out;
        if (frame_result > 0) {
          result = 0;
          goto out;
        }
      }
    }
  }
  result = running ? -1 : 0;

out:
  le_wake_arbiter_close(&ipc.arbiter);
  le_wake_led_shutdown(&ipc.led);
#ifdef LE_WAKE_ENABLED
  le_wake_worker_stop(&wake_worker, &wake_metrics);
  metrics.wake_scores = wake_metrics.scores;
  metrics.wake_events = wake_metrics.events;
  metrics.max_wake_score = wake_metrics.max_score;
  metrics.max_inference_us = wake_metrics.max_inference_us;
#endif
  le_voice_aec_guard_status(&aec_guard, &reference, 0, metrics.aec_frames,
                            monotonic_nanoseconds(), 1);
  fprintf(stderr,
          "waked: frames=%llu aec_frames=%llu vad_active_frames=%llu "
          "wake_scores=%llu wake_events=%llu max_wake_score=%.6f "
          "max_inference_us=%u wake_dropped_blocks=%llu "
          "wake_failed=%s "
          "ref_packets=%u ref_underflows=%u ref_overruns=%u "
          "ref_discontinuities=%u aec_resets=%u\n",
          (unsigned long long)metrics.processed_frames,
          (unsigned long long)metrics.aec_frames,
          (unsigned long long)metrics.vad_active_frames,
          (unsigned long long)metrics.wake_scores,
          (unsigned long long)metrics.wake_events, metrics.max_wake_score,
          metrics.max_inference_us,
          (unsigned long long)wake_metrics.dropped_blocks,
          wake_metrics.failed ? "true" : "false", reference.packets,
          reference.underflows, reference.overruns, reference.discontinuities,
          aec_guard.aec_resets);
  if (dump_fd >= 0)
    close(dump_fd);
  if (microphone_fd >= 0)
    close(microphone_fd);
  for (i = 0; i < MAX_WAKE_SUBSCRIBERS; ++i) {
    if (ipc.subscribers[i] >= 0)
      close(ipc.subscribers[i]);
  }
  for (i = 0; i < MAX_AUDIO_SUBSCRIBERS; ++i) {
    if (ipc.audio_subscribers[i] >= 0)
      close(ipc.audio_subscribers[i]);
  }
  if (ipc.event_pipe[0] >= 0)
    close(ipc.event_pipe[0]);
  if (ipc.event_pipe[1] >= 0)
    close(ipc.event_pipe[1]);
  if (ipc.listen_fd >= 0)
    close(ipc.listen_fd);
  unlink(config->socket_path);
  aec_capture_stop(0);
  le_voice_aec_destroy(&aec);
  le_voice_reference_close(&reference);
  free(preroll);
  return result;
}

int main(int argc, char **argv) {
  struct waked_config config = {DEFAULT_WAKE_SOCKET,
                                DEFAULT_LED_SOCKET,
                                DEFAULT_MIC_SOCKET,
                                DEFAULT_REFERENCE_SOCKET,
                                DEFAULT_MODEL_DIRECTORY,
                                NULL,
                                0,
                                2,
                                LE_VOICE_VAD_DEFAULT_FLOOR_RMS,
                                LE_WAKE_DEFAULT_SENSITIVITY,
                                NULL,
                                WAKE_BEAM_LOCK_DEFAULT_MS};
  int i;

  for (i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--foreground")) {
      continue;
    } else if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
      config.socket_path = argv[++i];
    } else if (!strcmp(argv[i], "--led-socket") && i + 1 < argc) {
      config.led_socket = argv[++i];
    } else if (!strcmp(argv[i], "--mic-socket") && i + 1 < argc) {
      config.mic_socket = argv[++i];
    } else if (!strcmp(argv[i], "--reference-socket") && i + 1 < argc) {
      config.reference_socket = argv[++i];
    } else if (!strcmp(argv[i], "--model-dir") && i + 1 < argc) {
      config.model_directory = argv[++i];
    } else if (!strcmp(argv[i], "--wake-threads") && i + 1 < argc) {
      long threads = strtol(argv[++i], NULL, 10);

      if (threads < 1 || threads > 4) {
        fprintf(stderr, "waked: invalid wake thread count\n");
        return 2;
      }
      config.wake_threads = (unsigned int)threads;
    } else if (!strcmp(argv[i], "--wake-sensitivity") && i + 1 < argc) {
      char *end = NULL;
      long sensitivity = strtol(argv[++i], &end, 10);

      if (!end || *end != '\0' || sensitivity < 0 || sensitivity > 100) {
        fprintf(stderr, "waked: invalid wake sensitivity\n");
        return 2;
      }
      config.wake_sensitivity = (int)sensitivity;
    } else if (!strcmp(argv[i], "--second-model-dir") && i + 1 < argc) {
      const char *name = wake_second_name(argv[++i]);

      if (!le_wake_model_name_valid(name)) {
        fprintf(stderr, "waked: invalid second wake model name\n");
        return 2;
      }
      config.second_model_directory = argv[i];
    } else if (!strcmp(argv[i], "--beam-lock-ms") && i + 1 < argc) {
      char *end = NULL;
      long hold = strtol(argv[++i], &end, 10);

      if (!end || *end != '\0' || hold < 0 || hold > 30000) {
        fprintf(stderr, "waked: beam lock must be 0..30000 ms\n");
        return 2;
      }
      config.beam_lock_ms = (unsigned int)hold;
    } else if (!strcmp(argv[i], "--vad-floor-rms") && i + 1 < argc) {
      char *end = NULL;
      long floor_rms = strtol(argv[++i], &end, 10);

      if (!end || *end != '\0' || floor_rms < 1) {
        fprintf(stderr, "waked: invalid VAD floor RMS\n");
        return 2;
      }
      /*
       * Clamp rather than refuse. This value arrives from a persisted
       * user setting by way of the init script, and the ceiling here
       * used to be 1024 while the API accepted up to
       * LE_VOICE_VAD_MAX_FLOOR_RMS -- so a floor set anywhere above
       * 1024 in the UI made this daemon exit at boot and the device
       * came back with no wake word at all. Losing wake entirely is
       * never the right answer to a number being too big.
       */
      if (floor_rms > (long)LE_VOICE_VAD_MAX_FLOOR_RMS) {
        fprintf(stderr,
                "waked: VAD floor %ld above maximum %u; "
                "clamping\n",
                floor_rms, (unsigned int)LE_VOICE_VAD_MAX_FLOOR_RMS);
        floor_rms = (long)LE_VOICE_VAD_MAX_FLOOR_RMS;
      }
      config.vad_floor_rms = (unsigned int)floor_rms;
    } else if (!strcmp(argv[i], "--dump-pcm") && i + 1 < argc) {
      config.dump_path = argv[++i];
    } else if (!strcmp(argv[i], "--dump-seconds") && i + 1 < argc) {
      long seconds = strtol(argv[++i], NULL, 10);

      if (seconds < 1 || seconds > 30) {
        fprintf(stderr, "waked: invalid dump duration\n");
        return 2;
      }
      config.dump_seconds = (unsigned int)seconds;
    } else {
      fprintf(stderr,
              "Usage: %s [--foreground] [--socket PATH] "
              "[--mic-socket PATH] "
              "[--reference-socket PATH] "
              "[--model-dir PATH] [--wake-threads 1..4] "
              "[--vad-floor-rms 1..16384] [--beam-lock-ms 0..30000] "
              "[--wake-sensitivity 0..100] "
              "[--second-model-dir PATH] "
              "[--dump-pcm PATH --dump-seconds N]\n",
              argv[0]);
      return 2;
    }
  }
  if ((config.dump_path == NULL) != (config.dump_seconds == 0)) {
    fprintf(stderr,
            "waked: --dump-pcm and --dump-seconds are required together\n");
    return 2;
  }
  signal(SIGINT, signal_handler);
  signal(SIGTERM, signal_handler);
  signal(SIGPIPE, SIG_IGN);
  return run_waked(&config);
}
