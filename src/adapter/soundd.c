/*
 * soundd: sound events for Home Assistant (see sound_events.h).
 *
 * Off unless the owner sets "sound_events": true. While off it holds no
 * stream, no model and no classifier memory: it only re-reads the
 * configuration every few seconds. While on, it reads waked's shared 16 kHz
 * stream (stream_audio), runs the classifier on windows the loudness gate
 * lets through, and reports each event to esphomed's button event socket as
 * the datagram "sound <event>", where it becomes the "Sound" event entity.
 * Muted input (the privacy switch) is never classified.
 *
 * Configuration (web configuration, all optional):
 *   sound_events                     bool, default false
 *   sound_events_gate_db             3-30, default 10
 *   sound_events_hits                1-4, default 2 (consecutive 0.5 s windows)
 *   sound_events_cooldown_seconds    5-600, default 30
 *   sound_threshold_<event>          5-95 (percent), per event
 */
#define _POSIX_C_SOURCE 200809L
#include "sound_events.h"
#include "sound_classifier.h"
#include "voice_stream.h"
#include "adapter.h"
#include "../json.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CONFIG_MAX 65536
#define CONFIG_POLL_MS 5000U
#define RETRY_MS 1000U
#define MODEL_RETRY_MS 60000U

static volatile sig_atomic_t running = 1, reload = 1;

struct daemon {
    const char *config_path, *wake_path, *button_path, *model_path, *privacy_path;
    int enabled;
    struct le_sound_tuning tuning;
    struct le_sound_state state;
    struct le_sound_classifier *classifier;
    int stream_fd, button_fd;
    uint64_t next_config_ms, next_connect_ms, next_model_ms, next_mute_ms;
    int muted;
    time_t config_mtime;
    off_t config_size;
    unsigned long events, windows;
    float window[LE_SOUND_WINDOW];
    float scores[LE_SOUND_CLASSES];
};

static void on_signal(int sig) { if (sig == SIGHUP) reload = 1; else running = 0; }

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}

static int read_file(const char *path, char *buffer, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t used = 0;

    if (fd < 0)
        return -1;
    while (used + 1 < cap) {
        ssize_t n = read(fd, buffer + used, cap - 1 - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    close(fd);
    buffer[used] = 0;
    return (int)used;
}

static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Reads the configuration when it changed (or on SIGHUP). Returns 1 when the
 * enabled flag or the tuning changed. */
static int load_config(struct daemon *d)
{
    static char buffer[CONFIG_MAX];
    struct stat st;
    struct le_sound_tuning t;
    int on = 0, v, changed;
    unsigned int e;

    if (!reload && stat(d->config_path, &st) == 0 &&
        st.st_mtime == d->config_mtime && st.st_size == d->config_size)
        return 0;
    reload = 0;
    if (stat(d->config_path, &st) == 0) {
        d->config_mtime = st.st_mtime;
        d->config_size = st.st_size;
    }
    le_sound_tuning_default(&t);
    if (read_file(d->config_path, buffer, sizeof(buffer)) > 0) {
        (void)json_get_bool(buffer, "sound_events", &on);
        if (json_get_int(buffer, "sound_events_gate_db", &v) > 0)
            t.gate_db = (float)clamp_int(v, 3, 30);
        if (json_get_int(buffer, "sound_events_hits", &v) > 0)
            t.hits = (unsigned int)clamp_int(v, 1, 4);
        if (json_get_int(buffer, "sound_events_cooldown_seconds", &v) > 0)
            t.cooldown_ms = (unsigned int)clamp_int(v, 5, 600) * 1000U;
        for (e = 0; e < LE_SOUND_EVENTS; e++) {
            char key[64];

            snprintf(key, sizeof(key), "sound_threshold_%s", le_sound_event_name(e));
            if (json_get_int(buffer, key, &v) > 0)
                t.threshold[e] = (float)clamp_int(v, 5, 95) / 100.0f;
        }
    }
    changed = (on != 0) != d->enabled || memcmp(&t, &d->tuning, sizeof(t)) != 0;
    if (changed) {
        d->enabled = on != 0;
        d->tuning = t;
        le_sound_retune(&d->state, &t);
        fprintf(stderr, "soundd: %s (gate %.0f dB, hits %u, cooldown %u s)\n",
                d->enabled ? "on" : "off", t.gate_db, t.hits, t.cooldown_ms / 1000U);
    }
    return changed;
}

static int muted(const struct daemon *d)
{
    char b[8];

    /* "1" is muted; a missing or unreadable switch counts as not muted on a
     * host, but the device always has it. */
    return read_file(d->privacy_path, b, sizeof(b)) > 0 && b[0] == '1';
}

static int connect_stream(const char *path)
{
    struct sockaddr_un a;
    char reply[512];
    size_t used = 0;
    int fd;
    static const char request[] = "{\"v\":1,\"id\":1,\"cmd\":\"stream_audio\",\"args\":{}}\n";

    if (strlen(path) >= sizeof(a.sun_path))
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path) + 1);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0 ||
        write(fd, request, sizeof(request) - 1) != (ssize_t)(sizeof(request) - 1))
        goto fail;
    {
        struct timeval tv = {2, 0};
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    /* The acknowledgement line only; LVS1 frames follow it. */
    while (used + 1 < sizeof(reply)) {
        ssize_t n = read(fd, reply + used, 1);
        if (n <= 0)
            goto fail;
        if (reply[used++] == '\n')
            break;
    }
    reply[used] = 0;
    {
        int ok = 0, rate = 0, header = 0;

        if (json_get_bool(reply, "ok", &ok) <= 0 || !ok ||
            json_get_int(reply, "sample_rate", &rate) <= 0 || rate != 16000 ||
            json_get_int(reply, "frame_header_bytes", &header) <= 0 || header != 24)
            goto fail;
    }
    {
        struct timeval tv = {0, 0};
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    return fd;
fail:
    close(fd);
    return -1;
}

static void report(struct daemon *d, int event, float score)
{
    struct sockaddr_un a;
    char msg[64];
    int n = snprintf(msg, sizeof(msg), "sound %s", le_sound_event_name((unsigned int)event));

    d->events++;
    fprintf(stderr, "soundd: %s (score %.2f, %u us)\n", le_sound_event_name((unsigned int)event),
            score, le_sound_classifier_last_us(d->classifier));
    if (d->button_fd < 0 || strlen(d->button_path) >= sizeof(a.sun_path))
        return;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, d->button_path, strlen(d->button_path) + 1);
    if (sendto(d->button_fd, msg, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL,
               (struct sockaddr *)&a, sizeof(a)) < 0)
        fprintf(stderr, "soundd: event socket: %s\n", strerror(errno));
}

static void stop(struct daemon *d)
{
    if (d->stream_fd >= 0)
        close(d->stream_fd);
    d->stream_fd = -1;
    if (d->classifier)
        le_sound_classifier_destroy(d->classifier);
    d->classifier = NULL;
    le_sound_init(&d->state, &d->tuning);
}

static void handle_frame(struct daemon *d, const struct le_voice_stream_frame *f)
{
    unsigned int flags = f->flags;
    size_t offset = 0;
    uint64_t t = now_ms();

    if (t >= d->next_mute_ms) {
        d->muted = muted(d);
        d->next_mute_ms = t + 500U;
    }
    if (d->muted)
        flags |= LE_VOICE_STREAM_FLAG_PLAYBACK; /* treated as unusable audio */
    while (offset < f->sample_count) {
        size_t chunk = f->sample_count - offset;

        if (chunk > LE_SOUND_BLOCK)
            chunk = LE_SOUND_BLOCK;
        if (le_sound_feed(&d->state, f->samples + offset, chunk, flags, t, d->window)) {
            float score = 0.0f;
            int event;

            d->windows++;
            if (le_sound_classifier_run(d->classifier, d->window, d->scores) < 0)
                return;
            event = le_sound_scores(&d->state, d->scores, now_ms(), &score);
            if (event >= 0)
                report(d, event, score);
        }
        offset += chunk;
    }
}

int main(int argc, char **argv)
{
    static struct daemon d;
    struct sigaction sa;
    int i;

    memset(&d, 0, sizeof(d));
    d.config_path = getenv("LE_CONFIG_PATH");
    if (!d.config_path || !d.config_path[0])
        d.config_path = "/etc/libreecho/web-config.json";
    d.wake_path = LE_ADAPTER_WAKEWORD_SOCK;
    d.button_path = LE_ADAPTER_BUTTON_EVENT_SOCK;
    d.model_path = "/usr/share/libreecho/sound/yamnet.onnx";
    d.privacy_path = "/sys/devices/platform/amz_privacy/privacy_state";
    for (i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--config")) d.config_path = argv[i + 1];
        else if (!strcmp(argv[i], "--wake-socket")) d.wake_path = argv[i + 1];
        else if (!strcmp(argv[i], "--button-socket")) d.button_path = argv[i + 1];
        else if (!strcmp(argv[i], "--model")) d.model_path = argv[i + 1];
        else if (!strcmp(argv[i], "--privacy-state")) d.privacy_path = argv[i + 1];
        else { fprintf(stderr, "soundd: unknown option %s\n", argv[i]); return 2; }
    }
    if (i < argc && strcmp(argv[i], "--foreground")) {
        fprintf(stderr, "soundd: unknown option %s\n", argv[i]);
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    d.stream_fd = -1;
    d.button_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    le_sound_tuning_default(&d.tuning);
    le_sound_init(&d.state, &d.tuning);
    /* Below waked and the audio path: a late sound event costs nothing, a
     * late wake word or a dropped audio period does. */
    if (setpriority(PRIO_PROCESS, 0, 10) < 0)
        fprintf(stderr, "soundd: cannot lower priority: %s\n", strerror(errno));
    fprintf(stderr, "soundd: started (model %s)\n", d.model_path);

    while (running) {
        uint64_t t = now_ms();
        struct pollfd p;
        int rc;

        if (t >= d.next_config_ms || reload) {
            if (load_config(&d) && !d.enabled)
                stop(&d);
            d.next_config_ms = t + CONFIG_POLL_MS;
        }
        if (d.enabled && !d.classifier && t >= d.next_model_ms) {
            d.classifier = le_sound_classifier_create(d.model_path);
            if (!d.classifier) {
                fprintf(stderr, "soundd: cannot load %s; retrying in a minute\n", d.model_path);
                d.next_model_ms = t + MODEL_RETRY_MS;
            }
        }
        if (d.enabled && d.classifier && d.stream_fd < 0 && t >= d.next_connect_ms) {
            d.stream_fd = connect_stream(d.wake_path);
            d.next_connect_ms = t + RETRY_MS;
            if (d.stream_fd >= 0)
                le_sound_init(&d.state, &d.tuning);
        }
        if (d.stream_fd < 0) {
            struct timespec pause = {0, 200 * 1000000L};
            nanosleep(&pause, NULL);
            continue;
        }
        p.fd = d.stream_fd;
        p.events = POLLIN;
        rc = poll(&p, 1, 1000);
        if (rc < 0 && errno != EINTR)
            break;
        if (rc > 0) {
            struct le_voice_stream_frame frame;

            int got = le_voice_stream_read_frame(d.stream_fd, &frame);

            if (got <= 0) {
                fprintf(stderr, "soundd: stream %s; reconnecting\n", got ? "error" : "closed");
                close(d.stream_fd);
                d.stream_fd = -1;
                continue;
            }
            handle_frame(&d, &frame);
        }
    }
    stop(&d);
    if (d.button_fd >= 0)
        close(d.button_fd);
    fprintf(stderr, "soundd: stopped (%lu windows, %lu events)\n", d.windows, d.events);
    return 0;
}
