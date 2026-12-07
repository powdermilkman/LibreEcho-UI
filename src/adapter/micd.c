#include "adapter.h"
#include "log.h"
#include "mic_beamformer.h"
#include "mic_watch.h"
#include "voice_dsp.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define MIC_CARD 0
#define MIC_DEVICE 24
#define MIC_RATE LE_VOICE_RATE
#define MIC_RAW_CHANNELS LE_VOICE_RAW_CHANNELS
#define MIC_CAPTURE_CHANNELS LE_VOICE_LOGICAL_CHANNELS
#define MIC_LOGICAL_CHANNELS LE_VOICE_LOGICAL_CHANNELS
#define MIC_BITS 24
#define MICCAL_UNITY LE_VOICE_MICCAL_UNITY

struct micd_config {
    const char *socket_path;
    const char *idme_dir;
    const char *dt_idme_dir;
    const char *pcm_path;
    const char *capture_bin;
    const char *mixer_bin;
};

static volatile sig_atomic_t running = 1;

/*
 * Beam snapshot, shared between the stream worker that runs the beamformer
 * and the main process that answers "beams" requests.  The worker is a
 * forked child, so this lives in an anonymous shared mapping made before any
 * fork.  seq is odd while the worker is writing (a seqlock); readers retry.
 */
struct beam_view {
    volatile unsigned int seq;
    volatile int running;
    unsigned int beam_count;
    int azimuth_deg[LE_BEAM_MAX_BEAMS];
    float power[LE_BEAM_MAX_BEAMS];
    float floor[LE_BEAM_MAX_BEAMS];
    int selected_deg;
    int locked;
    unsigned long hops;
    unsigned long switches;
    long long updated_ms;
    /*
     * Per-lane watch: the lanes the last one-second window found dead or
     * covered, and each lane's level relative to the loudest one.  Zeroed
     * for lanes that are not in the current microphone set.
     */
    unsigned int lane_occluded;
    int lane_level_db[LE_MIC_WATCH_LANES];
    unsigned int lane_mask;
    unsigned long lane_windows;
    /* enum le_mic_mix, set by "set_mix" and read by the stream worker per hop */
    volatile unsigned int mix_mode;
    /* Array lane used by the "single" mode; -1 is automatic (lowest selected lane). */
    volatile int mix_lane;
    /*
     * "set_playback" from waked: while the speaker plays, the selection is
     * held (le_beamformer_hold) until this monotonic time.  waked refreshes
     * it every few seconds, so a waked that dies mid-song cannot leave the
     * beam held for good.
     */
    volatile long long playback_hold_until_ms;
    int hold;
    unsigned long held_switches;
    /* "set_null": the learned null (le_beamformer_null), read per hop. */
    volatile int null_enabled;
    int null_ready;
    float null_reduction_db;
    /*
     * Wake-direction lock, from "lock_beam" (waked sends it on each accepted
     * wake).  -1 is automatic selection.  The stream worker drops the lock
     * once lock_until_ms passes, so a wake with no follow-up does not leave
     * the array deaf to other directions.
     */
    volatile int lock_azimuth;
    volatile long long lock_until_ms;
    /*
     * Dev settings.  lane_aec: a client that can cancel echo itself on each
     * microphone (waked, built with AEC3) gets the lanes instead of the beam,
     * and runs the beamformer after cancelling; it reports its beam view
     * back with "beam_report" (ext below).  ring_follow: ledd points the ring
     * at the loudest beam whenever someone talks, no wake needed; micd only
     * keeps the flag and reports it with the beams.
     */
    volatile int lane_aec;
    volatile int ring_follow;
    /* Dev setting: how many microphones feed the beams, 4 (the stock speech
     * set, lanes 0, 1, 3 and 4), 6 (the ring) or 7 (ring and centre).
     * Streams end when it changes, so clients reconnect with the new set. */
    volatile int beam_mics;
    volatile int lanes_streaming;
    /* The client's beam view while it streams lanes; its own seqlock,
     * written only by the main process. */
    struct {
        volatile unsigned int seq;
        unsigned int beam_count;
        float power[LE_BEAM_MAX_BEAMS];
        float floor[LE_BEAM_MAX_BEAMS];
        int selected_deg;
        int locked;
        int hold;
        unsigned long switches;
        unsigned long held_switches;
        unsigned long reports;
        long long updated_ms;
    } ext;
};

static struct beam_view *beam_view;

/* How long one "set_playback" true holds the beam without a refresh. */
#define MICD_PLAYBACK_HOLD_MS 15000LL

static unsigned int current_mix_mode(void)
{
    return beam_view ? beam_view->mix_mode : LE_MIC_MIX_BEAMFORMER;
}

static int current_mix_lane(void)
{
    return beam_view ? beam_view->mix_lane : -1;
}

/*
 * The mode named by "key" in a JSON object: "beamformer", "average" or
 * "single".  Returns -1 when the key is absent or the value is unknown.
 */
static int mix_mode_from_json(const char *text, const char *key)
{
    char name[24];
    const char *p;
    size_t length = 0;

    if (!text || !key)
        return -1;
    if (!(p = strstr(text, key)))
        return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != '"')
        return -1;
    while (p[length] && p[length] != '"' && length < sizeof(name) - 1) {
        name[length] = p[length];
        ++length;
    }
    if (p[length] != '"')
        return -1;
    name[length] = '\0';
    return le_mic_mix_parse(name);
}

/* true/false named by "key" in a JSON object; -1 when absent or not a bool. */
static int bool_from_json(const char *text, const char *key, int *value)
{
    const char *p;

    if (!text || !key || !value || !(p = strstr(text, key)))
        return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (!strncmp(p, "true", 4)) {
        *value = 1;
        return 0;
    }
    if (!strncmp(p, "false", 5)) {
        *value = 0;
        return 0;
    }
    return -1;
}

/* The owner's saved mix settings from LE_MIC_CONFIG are read once at start-up. */
#define MIX_CONFIG_MAX_BYTES 16384

/*
 * A JSON array of numbers named by "key": up to max values into out.
 * Returns how many were read, or -1 when the key is absent or malformed.
 */
static int float_array_from_json(const char *text, const char *key,
                                 float *out, int max)
{
    const char *p;
    int count = 0;

    if (!text || !key || !out || !(p = strstr(text, key)))
        return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != '[')
        return -1;
    for (;;) {
        char *end;
        double value;

        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == ']')
            return count;
        if (count == max)
            return -1;
        errno = 0;
        value = strtod(p, &end);
        if (errno || end == p || value != value)
            return -1;
        out[count++] = (float)value;
        p = end;
        while (*p == ' ' || *p == '\t')
            ++p;
        if (*p == ',')
            ++p;
        else if (*p != ']')
            return -1;
    }
}

/*
 * The integer named by "key" in a JSON object, which must be within
 * [-1, MIC_LOGICAL_CHANNELS - 1]; -1 is the automatic lane.  Returns -1 when
 * the key is absent or the value is out of range, otherwise 0 with *lane set.
 */
/*
 * Optional integer member: 1 when present and in range, 0 when absent, -1
 * when present but malformed or out of range.  The key must be quoted.
 */
static int optional_int_from_json(const char *text, const char *key,
                                  long minimum, long maximum, int *out)
{
    const char *p;
    char *end;
    long value;

    if (!text || !key || !out || !(p = strstr(text, key)))
        return 0;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    errno = 0;
    value = strtol(p, &end, 10);
    if (errno || end == p || value < minimum || value > maximum)
        return -1;
    while (*end == ' ' || *end == '\t')
        ++end;
    if (*end != ',' && *end != '}')
        return -1;
    *out = (int)value;
    return 1;
}

static int lane_from_json(const char *text, const char *key, int *lane)
{
    const char *p;
    char *end;
    long value;

    if (!text || !key || !lane || !(p = strstr(text, key)))
        return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    errno = 0;
    value = strtol(p, &end, 10);
    if (errno || end == p || value < -1 || value >= MIC_LOGICAL_CHANNELS)
        return -1;
    *lane = (int)value;
    return 0;
}

/* 4, 6 or 7 beam microphones from key; -1 when absent or anything else. */
static int beam_mics_from_json(const char *text, const char *key, int *mics)
{
    const char *p;
    char *end;
    long value;

    if (!text || !key || !mics || !(p = strstr(text, key)))
        return -1;
    p += strlen(key);
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        ++p;
    errno = 0;
    value = strtol(p, &end, 10);
    if (errno || end == p || (value != 4 && value != 6 && value != 7))
        return -1;
    *mics = (int)value;
    return 0;
}

/* The owner's saved mix mode, lane and null from LE_MIC_CONFIG, read once at start-up. */
static void saved_mix_settings(int *mode, int *lane, int *null_enabled,
                               int *lane_aec, int *ring_follow,
                               int *beam_mics)
{
    const char *path = getenv("LE_MIC_CONFIG");
    static char text[MIX_CONFIG_MAX_BYTES];
    size_t used = 0;
    FILE *file;
    int value;

    *mode = LE_MIC_MIX_BEAMFORMER;
    *lane = -1;
    *null_enabled = 0;
    /* On unless the owner turned it off: measured 2026-12-07 on the dev Echo,
     * wakes over music scored ~0.91 (median) against ~0.79 with one
     * canceller after the beam, for ~66% of one core in waked (was ~38%). */
    *lane_aec = 1;
    *ring_follow = 0;
    *beam_mics = 4;
    if (path && path[0] && (file = fopen(path, "r"))) {
        used = fread(text, 1, sizeof(text) - 1, file);
        (void)fclose(file);
    }
    text[used] = '\0';
    value = mix_mode_from_json(text, "\"microphone_mix\"");
    if (value >= 0)
        *mode = (int)value;
    if (lane_from_json(text, "\"microphone_lane\"", &value) == 0)
        *lane = value;
    if (bool_from_json(text, "\"microphone_null\"", &value) == 0)
        *null_enabled = value;
    if (bool_from_json(text, "\"microphone_lane_aec\"", &value) == 0)
        *lane_aec = value;
    if (bool_from_json(text, "\"ring_follow_voice\"", &value) == 0)
        *ring_follow = value;
    if (beam_mics_from_json(text, "\"microphone_beam_mics\"", &value) == 0)
        *beam_mics = value;
}

static long long monotonic_ms(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void beam_view_publish(const struct le_beamformer *bf)
{
    unsigned int b;

    if (!beam_view)
        return;
    beam_view->seq++;
    __sync_synchronize();
    beam_view->running = 1;
    beam_view->beam_count = bf->beam_count;
    for (b = 0; b < bf->beam_count && b < LE_BEAM_MAX_BEAMS; ++b) {
        beam_view->azimuth_deg[b] = bf->azimuth_deg[b];
        beam_view->power[b] = bf->power[b];
        beam_view->floor[b] = bf->floor[b];
    }
    beam_view->selected_deg = le_beamformer_selected_azimuth(bf);
    beam_view->locked = bf->locked >= 0;
    beam_view->hops++;
    beam_view->switches = bf->switches;
    beam_view->hold = bf->hold;
    beam_view->held_switches = bf->held_switches;
    beam_view->null_ready = bf->null_ready;
    beam_view->null_reduction_db = le_beamformer_null_reduction_db(bf);
    beam_view->updated_ms = monotonic_ms();
    __sync_synchronize();
    beam_view->seq++;
}

static void beam_view_stop(void)
{
    if (!beam_view)
        return;
    beam_view->seq++;
    __sync_synchronize();
    beam_view->running = 0;
    __sync_synchronize();
    beam_view->seq++;
}

/*
 * Lane levels share the beam snapshot and its seqlock: one worker publishes
 * both, and a reader must see the beam and lane picture from the same
 * instant, not a mixture of two updates.
 */
static void lane_view_publish(const struct le_mic_watch *watch,
                              unsigned int mask)
{
    int lane;

    if (!beam_view)
        return;
    beam_view->seq++;
    __sync_synchronize();
    beam_view->lane_mask = mask;
    beam_view->lane_occluded = le_mic_watch_occluded(watch);
    for (lane = 0; lane < LE_MIC_WATCH_LANES; ++lane)
        beam_view->lane_level_db[lane] =
            le_mic_watch_level_db(watch, lane);
    beam_view->lane_windows = le_mic_watch_windows(watch);
    __sync_synchronize();
    beam_view->seq++;
}

static unsigned int current_occluded_lanes(void)
{
    unsigned int seq;
    unsigned int mask;

    if (!beam_view)
        return 0;
    do {
        seq = beam_view->seq;
        __sync_synchronize();
        mask = beam_view->lane_occluded;
        __sync_synchronize();
    } while ((seq & 1U) || seq != beam_view->seq);
    return mask;
}

static void format_lane_mask_json(unsigned int mask, char *out, size_t size);

/* Hann-windowed full-scale tone, summed over the scoring band: 0 dB. */
#define BEAM_FULL_SCALE_DB 126.4

static double beam_db(float power)
{
    return 10.0 * log10((double)power + 1.0) - BEAM_FULL_SCALE_DB;
}

/*
 * Rough direction of arrival: the strongest beam, refined by fitting a
 * parabola through it and its two neighbours (beams wrap around).  The
 * contrast is how far the peak stands above the average beam, which says
 * how directional the sound field is; diffuse noise gives close to 0 dB.
 */
static int format_beams(char *buffer, size_t size)
{
    struct beam_view v;
    unsigned int seq, b, peak = 0, tries;
    double db[LE_BEAM_MAX_BEAMS], mean = 0.0, doa, offset = 0.0;
    size_t used;
    int n;

    if (!beam_view)
        return -1;
    for (tries = 0; tries < 100; ++tries) {
        seq = beam_view->seq;
        __sync_synchronize();
        memcpy(&v, (const void *)beam_view, sizeof(v));
        __sync_synchronize();
        if (!(seq & 1U) && seq == beam_view->seq)
            break;
    }
    if (tries == 100)
        return -1;
    /* Lanes streamed to a client that cancels per microphone: its beam
     * view, while it keeps reporting. */
    if (v.running && v.lanes_streaming) {
        int fresh = 0;

        for (tries = 0; tries < 100; ++tries) {
            seq = beam_view->ext.seq;
            __sync_synchronize();
            fresh = beam_view->ext.reports > 0 &&
                    monotonic_ms() - beam_view->ext.updated_ms < 1000 &&
                    beam_view->ext.beam_count == v.beam_count;
            if (fresh) {
                memcpy(v.power, (const void *)beam_view->ext.power,
                       sizeof(v.power));
                memcpy(v.floor, (const void *)beam_view->ext.floor,
                       sizeof(v.floor));
                v.selected_deg = beam_view->ext.selected_deg;
                v.locked = beam_view->ext.locked;
                v.hold = beam_view->ext.hold;
                v.switches = beam_view->ext.switches;
                v.held_switches = beam_view->ext.held_switches;
                v.hops = beam_view->ext.reports;
                v.updated_ms = beam_view->ext.updated_ms;
            }
            __sync_synchronize();
            if (!(seq & 1U) && seq == beam_view->ext.seq)
                break;
        }
        if (!fresh)
            v.running = 0;
    }
    if (!v.running || v.beam_count == 0 || v.beam_count > LE_BEAM_MAX_BEAMS) {
        n = snprintf(buffer, size,
                     "{\"running\":false,\"ring_follow\":%s,"
                     "\"reason\":\"no beamformed stream is "
                     "running; the wake word service starts one\"}",
                     v.ring_follow ? "true" : "false");
        return n < 0 || (size_t)n >= size ? -1 : n;
    }
    for (b = 0; b < v.beam_count; ++b) {
        db[b] = beam_db(v.power[b]);
        mean += db[b];
        if (db[b] > db[peak])
            peak = b;
    }
    mean /= v.beam_count;
    {
        double l = db[(peak + v.beam_count - 1) % v.beam_count];
        double c = db[peak], r = db[(peak + 1) % v.beam_count];
        double curve = l - 2.0 * c + r;
        if (curve < -1e-9)
            offset = 0.5 * (l - r) / curve;
        if (offset > 0.5) offset = 0.5;
        if (offset < -0.5) offset = -0.5;
    }
    doa = v.azimuth_deg[peak] + offset * (360.0 / v.beam_count);
    while (doa < 0.0) doa += 360.0;
    while (doa >= 360.0) doa -= 360.0;
    n = snprintf(buffer, size,
                 "{\"running\":true,\"ring_follow\":%s,\"source\":\"%s\","
                 "\"age_ms\":%lld,\"hops\":%lu,"
                 "\"hop_ms\":8,\"switches\":%lu,"
                 "\"reference\":\"0 deg front (volume down), clockwise viewed "
                 "from above\",\"selected_deg\":%d,\"locked\":%s,"
                 "\"playback_hold\":%s,\"held_switches\":%lu,"
                 "\"null\":{\"enabled\":%s,\"active\":%s,"
                 "\"reduction_db\":%.1f},"
                 "\"doa_deg\":%.1f,\"peak_db\":%.1f,\"contrast_db\":%.1f,"
                 "\"beams\":[",
                 v.ring_follow ? "true" : "false",
                 v.lanes_streaming ? "per-microphone-aec" : "micd",
                 monotonic_ms() - v.updated_ms, v.hops, v.switches,
                 v.selected_deg, v.locked ? "true" : "false",
                 v.hold ? "true" : "false", v.held_switches,
                 v.null_enabled ? "true" : "false",
                 v.null_enabled && v.null_ready ? "true" : "false",
                 v.null_enabled ? v.null_reduction_db : 0.0f,
                 doa, db[peak], db[peak] - mean);
    if (n < 0 || (size_t)n >= size)
        return -1;
    used = (size_t)n;
    for (b = 0; b < v.beam_count; ++b) {
        n = snprintf(buffer + used, size - used,
                     "%s{\"deg\":%d,\"power_db\":%.1f,\"snr_db\":%.1f}",
                     b ? "," : "", v.azimuth_deg[b], db[b],
                     10.0 * log10(((double)v.power[b] + 1.0) /
                                  ((double)v.floor[b] + 1.0)));
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
    }
    {
        char lanes_json[16];

        format_lane_mask_json(v.lane_occluded, lanes_json,
                              sizeof(lanes_json));
        n = snprintf(buffer + used, size - used,
                     "],\"lane_windows\":%lu,\"occluded_lanes\":%s,"
                     "\"lane_levels\":[",
                     v.lane_windows, lanes_json);
        if (n < 0 || (size_t)n >= size - used)
            return -1;
        used += (size_t)n;
    }
    {
        int lane;
        int first = 1;

        for (lane = 0; lane < LE_VOICE_LOGICAL_CHANNELS; ++lane) {
            if (!(v.lane_mask & (1U << lane)))
                continue;
            n = snprintf(buffer + used, size - used,
                         "%s{\"lane\":%d,\"db\":%d}",
                         first ? "" : ",", lane, v.lane_level_db[lane]);
            if (n < 0 || (size_t)n >= size - used)
                return -1;
            used += (size_t)n;
            first = 0;
        }
    }
    n = snprintf(buffer + used, size - used, "]}");
    if (n < 0 || (size_t)n >= size - used)
        return -1;
    used += (size_t)n;
    return (int)used;
}
static volatile sig_atomic_t child_changed = 0;

static void stop_handler(int signo)
{
    (void)signo;
    running = 0;
}

static void child_handler(int signo)
{
    (void)signo;
    child_changed = 1;
}

static int write_all(int fd, const void *buffer, size_t size)
{
    const char *p = buffer;

    while (size > 0) {
        ssize_t written = send(fd, p, size, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return -1;
        p += written;
        size -= (size_t)written;
    }
    return 0;
}

static int read_request_line(int fd, char *buffer, size_t size)
{
    size_t used = 0;

    while (used + 1 < size) {
        struct pollfd descriptor;
        ssize_t count;

        descriptor.fd = fd;
        descriptor.events = POLLIN;
        descriptor.revents = 0;
        if (poll(&descriptor, 1, 3000) <= 0)
            return -1;
        count = read(fd, buffer + used, 1);
        if (count <= 0)
            return -1;
        if (buffer[used++] == '\n') {
            buffer[used - 1] = '\0';
            return 0;
        }
    }
    return -1;
}

static int read_miccal_file(const char *path, int *value)
{
    FILE *file;

    file = fopen(path, "r");
    if (!file)
        return 0;
    if (fscanf(file, "%d", value) != 1 || *value < 0 || *value > 65535) {
        fclose(file);
        return 0;
    }
    fclose(file);
    return 1;
}

static int read_miccal_list(const char *path, int values[7])
{
    FILE *file;
    int count = 0;
    int i;

    file = fopen(path, "r");
    if (!file)
        return 0;
    for (i = 0; i < MIC_LOGICAL_CHANNELS; ++i) {
        int value;

        if (fscanf(file, "%d", &value) != 1 ||
            value < 0 || value > 65535)
            break;
        values[i] = value;
        ++count;
    }
    fclose(file);
    return count;
}

static int read_miccal(const char *idme_dir, const char *dt_idme_dir,
                       int values[7])
{
    char path[256];
    int count = 0;
    int i;

    for (i = 0; i < MIC_LOGICAL_CHANNELS; ++i) {
        int value;

        values[i] = MICCAL_UNITY;
        if (snprintf(path, sizeof(path), "%s/miccal.%d",
                     idme_dir, i) >= (int)sizeof(path))
            continue;
        if (read_miccal_file(path, &value)) {
            values[i] = value;
            ++count;
        }
    }
    if (count != 0)
        return count;

    if (snprintf(path, sizeof(path), "%s/miccal",
                 idme_dir) >= (int)sizeof(path))
        return 0;
    {
        count = read_miccal_list(path, values);
    }
    if (count != 0)
        return count;

    for (i = 0; i < MIC_LOGICAL_CHANNELS; ++i) {
        int value;

        if (snprintf(path, sizeof(path), "%s/miccal.%d/value",
                     dt_idme_dir, i) >= (int)sizeof(path))
            continue;
        if (read_miccal_file(path, &value)) {
            values[i] = value;
            ++count;
        }
    }
    return count;
}

static const char *miccal_source(const char *idme_dir,
                                 const char *dt_idme_dir)
{
    static char source[256];
    char path[256];
    int i;

    for (i = 0; i < MIC_LOGICAL_CHANNELS; ++i) {
        if (snprintf(path, sizeof(path), "%s/miccal.%d",
                     idme_dir, i) < (int)sizeof(path) &&
            access(path, R_OK) == 0) {
            snprintf(source, sizeof(source), "%s/miccal.N", idme_dir);
            return source;
        }
    }
    if (snprintf(path, sizeof(path), "%s/miccal", idme_dir) <
            (int)sizeof(path) && access(path, R_OK) == 0) {
        snprintf(source, sizeof(source), "%s/miccal", idme_dir);
        return source;
    }
    for (i = 0; i < MIC_LOGICAL_CHANNELS; ++i) {
        if (snprintf(path, sizeof(path), "%s/miccal.%d/value",
                     dt_idme_dir, i) < (int)sizeof(path) &&
            access(path, R_OK) == 0) {
            snprintf(source, sizeof(source), "%s/miccal.N/value",
                     dt_idme_dir);
            return source;
        }
    }
    return "unavailable";
}

struct mixer_setting {
    const char *control;
    const char *value;
    const char *value2;
};

static int apply_mixer_setting(const char *mixer_bin,
                               const struct mixer_setting *setting)
{
    pid_t child;
    int status;

    child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        char *const argv[] = {
            (char *)"tinymix", (char *)"set",
            (char *)setting->control, (char *)setting->value,
            (char *)setting->value2, NULL
        };
        int null_fd = open("/dev/null", O_WRONLY);

        if (null_fd >= 0) {
            (void)dup2(null_fd, STDOUT_FILENO);
            (void)dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO)
                close(null_fd);
        }
        execv(mixer_bin, argv);
        _exit(127);
    }
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/*
 * Post-mixdown digital gain for the calibrated mono stream.
 *
 * The analogue PGA cannot reach the level the wake model needs.  Scoring
 * the device's own capture through the reference wake model, the
 * stream peaks at 0.41 against a 0.45 accept gate with one supporting
 * frame where two are required -- a near miss on every attempt.  The same
 * audio amplified scores 0.70 at three times and 0.80 at six, both of
 * which fire.  Raising the PGA further does not work: measured on
 * hardware, MICPGA 110 is about seven times quieter than 80, so the
 * control is not monotonic across its nominal range.
 *
 * Applying the gain here instead reproduces exactly what was measured,
 * and it lands on both consumers of this stream -- the wake detector and
 * speech recognition, which was transcribing single characters from the
 * same too-quiet audio.
 *
 * Digital gain does not improve signal to noise; it scales both.  That is
 * fine for a level-sensitive model, but it means any VAD floor configured
 * against the old level has to scale with it, or end-of-speech detection
 * breaks in the way it did before.
 */
#define MIC_DIGITAL_GAIN_UNITY 100U
#define MIC_DIGITAL_GAIN_DEFAULT 400U
#define MIC_DIGITAL_GAIN_MAX 1600U

static unsigned int digital_gain_from_environment(void)
{
    const char *text = getenv("LE_MIC_DIGITAL_GAIN");
    char *end;
    unsigned long parsed;

    if (!text || !text[0])
        return MIC_DIGITAL_GAIN_DEFAULT;
    errno = 0;
    parsed = strtoul(text, &end, 10);
    if (errno || *end || parsed < MIC_DIGITAL_GAIN_UNITY ||
        parsed > MIC_DIGITAL_GAIN_MAX)
        return MIC_DIGITAL_GAIN_DEFAULT;
    return (unsigned int)parsed;
}

/*
 * Microphones fed to the fixed beams.  The default is the stock speech set
 * (lanes 0, 1, 3 and 4); the beam_mics dev setting picks the six ring
 * microphones or all seven.  LE_MIC_BEAM_MICS="all" or a list such as
 * "0,1,3,4,6" overrides both for experiments.  An invalid value falls back
 * rather than failing the stream.
 */
static unsigned int beam_mic_mask(void)
{
    unsigned int mask = le_beamformer_parse_mics(getenv("LE_MIC_BEAM_MICS"));

    if (mask && (mask & (mask - 1U)))
        return mask;
    if (beam_view && beam_view->beam_mics == 6)
        return 0x3FU;
    if (beam_view && beam_view->beam_mics == 7)
        return LE_BEAM_ALL_MIC_MASK;
    return LE_BEAM_DEFAULT_MIC_MASK;
}

/* Writes the selected lanes as "0,1,3,4"; needs 14 bytes for all seven. */
static void format_mic_list(unsigned int mask, char *out, size_t size)
{
    size_t used = 0;
    unsigned int i;

    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS && used + 2 < size; ++i) {
        if (!(mask & (1U << i)))
            continue;
        if (used)
            out[used++] = ',';
        out[used++] = (char)('0' + i);
    }
    out[used] = '\0';
}

/* Writes a lane bit mask as a JSON array, e.g. "[0,4]" or "[]". */
static void format_lane_mask_json(unsigned int mask, char *out, size_t size)
{
    size_t used = 0;
    unsigned int i;

    if (size < 3) {
        if (size)
            out[0] = '\0';
        return;
    }
    out[used++] = '[';
    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS && used + 3 < size; ++i) {
        if (!(mask & (1U << i)))
            continue;
        if (out[used - 1] != '[')
            out[used++] = ',';
        out[used++] = (char)('0' + i);
    }
    out[used++] = ']';
    out[used] = '\0';
}

static void apply_digital_gain(int16_t *samples, size_t count,
                               unsigned int gain_hundredths)
{
    size_t i;

    if (gain_hundredths == MIC_DIGITAL_GAIN_UNITY)
        return;
    for (i = 0; i < count; ++i) {
        int32_t scaled = (int32_t)((samples[i] * (int32_t)gain_hundredths) /
                                   (int32_t)MIC_DIGITAL_GAIN_UNITY);

        if (scaled > INT16_MAX)
            scaled = INT16_MAX;
        else if (scaled < INT16_MIN)
            scaled = INT16_MIN;
        samples[i] = (int16_t)scaled;
    }
}

/*
 * Map the owner's 0..100 microphone gain onto the codec's MICPGA control.
 *
 * The four MICPGA volumes were fixed at 40, and configure_capture_path()
 * runs on every capture start -- not just at boot -- so anything that set
 * the gain elsewhere was overwritten as soon as the wake word listener
 * reopened the stream.  Restoring the level in audiod could never hold for
 * that reason, whatever order the daemons started in.
 *
 * 50 maps to 40 so an unconfigured device keeps exactly the level it had,
 * and the scale runs to 80 at 100, which is the control's maximum:
 *
 *   ADC_A MICPGA Volume Ctrl   080, 80  (range 0->80)
 *
 * Do not raise this ceiling.  An earlier attempt at 110 was out of range,
 * and rather than being clamped it left the capture about seven times
 * quieter than 80 -- so an out-of-range write here is not a no-op, it is
 * actively harmful.  Level beyond this comes from the digital stage above.  The upper half only
 * became usable once the 24-bit capture scaling was fixed; before that the
 * stream saturated regardless of any gain.
 *
 * The top of the range matters.  Scoring real captured audio through the
 * reference wake model, the device's own stream peaked at 0.41 against
 * a 0.45 gate with a single supporting frame -- a near miss on every
 * attempt.  The same audio amplified three times scores 0.70 with two
 * supporting frames and would fire, and six times scores 0.80.  The word
 * was being recognised all along and simply arriving too quiet.
 */
#define MICPGA_DEFAULT_VOLUME 40
#define MICPGA_MAX_VOLUME 80

#define MIC_CONFIG_MAX_BYTES 16384

/*
 * The owner's saved gain, read from the persisted web configuration named by
 * LE_MIC_CONFIG, or -1.  This is read on every capture start rather than once
 * at boot: LE_MIC_CAPTURE_GAIN is fixed when micd starts, so a gain changed
 * afterwards was reverted to the boot-time value the next time the wake
 * listener reopened the stream.
 */
static long saved_capture_gain(void)
{
    const char *path = getenv("LE_MIC_CONFIG");
    char text[MIC_CONFIG_MAX_BYTES];
    const char *p;
    char *end;
    long percent;
    size_t used;
    FILE *file;

    if (!path || !path[0] || !(file = fopen(path, "r")))
        return -1;
    used = fread(text, 1, sizeof(text) - 1, file);
    (void)fclose(file);
    text[used] = '\0';
    if (!(p = strstr(text, "\"microphone_gain\"")))
        return -1;
    p += strlen("\"microphone_gain\"");
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        ++p;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        ++p;
    if (*p < '0' || *p > '9')
        return -1;
    errno = 0;
    percent = strtol(p, &end, 10);
    if (errno || percent > 100 || (*end != ',' && *end != '}' &&
        *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n'))
        return -1;
    return percent;
}

static int micpga_volume_from_environment(void)
{
    const char *text = getenv("LE_MIC_CAPTURE_GAIN");
    char *end;
    long percent = saved_capture_gain();

    if (percent >= 0)
        return (int)(percent * MICPGA_MAX_VOLUME / 100);
    if (!text || !text[0])
        return MICPGA_DEFAULT_VOLUME;
    errno = 0;
    percent = strtol(text, &end, 10);
    if (errno || *end || percent < 0 || percent > 100)
        return MICPGA_DEFAULT_VOLUME;
    return (int)(percent * MICPGA_MAX_VOLUME / 100);
}

static int configure_capture_path(const struct micd_config *config)
{
    char micpga[8];
    char default_micpga[8];
    struct mixer_setting micpga_settings[4];
    static const char *const micpga_controls[4] = {
        "ADC_A MICPGA Volume Ctrl", "ADC_B MICPGA Volume Ctrl",
        "ADC_C MICPGA Volume Ctrl", "ADC_D MICPGA Volume Ctrl"
    };
    static const struct mixer_setting settings[] = {
        {"Mic PGA Switch", "1", "1"},
        {"ADCFGA Left Mute Switch", "0", NULL},
        {"ADCFGA Right Mute Switch", "0", NULL},
        {"ADC_A Left Ip Select ADC_A DIF1_L switch", "1", NULL},
        {"ADC_A Right Ip Select ADC_A DIF1_R switch", "1", NULL},
        {"ADC_B Left Ip Select ADC_B DIF1_L switch", "1", NULL},
        {"ADC_B Right Ip Select ADC_B DIF1_R switch", "1", NULL},
        {"ADC_C Left Ip Select ADC_C DIF1_L switch", "1", NULL},
        {"ADC_C Right Ip Select ADC_C DIF1_R switch", "1", NULL},
        {"ADC_D Left Ip Select ADC_D DIF1_L switch", "1", NULL},
        {"ADC_D Right Ip Select ADC_D DIF1_R switch", "1", NULL},
        {"ADC_A DIF1_L Input Gain", "1", NULL},
        {"ADC_A DIF1_R Input Gain", "1", NULL},
        {"ADC_B DIF1_L Input Gain", "1", NULL},
        {"ADC_B DIF1_R Input Gain", "1", NULL},
        {"ADC_C DIF1_L Input Gain", "1", NULL},
        {"ADC_C DIF1_R Input Gain", "1", NULL},
        {"ADC_D DIF1_L Input Gain", "1", NULL},
        {"ADC_D DIF1_R Input Gain", "1", NULL},
        {"SpiTimeStamps", "0", NULL}
    };
    size_t i;

    for (i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        if (apply_mixer_setting(config->mixer_bin, &settings[i]) < 0) {
            le_log_error("unable to apply microphone mixer control: %s",
                         settings[i].control);
            return -1;
        }
    }
    (void)snprintf(micpga, sizeof(micpga), "%d",
                   micpga_volume_from_environment());
    (void)snprintf(default_micpga, sizeof(default_micpga), "%d",
                   MICPGA_DEFAULT_VOLUME);
    for (i = 0; i < 4; ++i) {
        micpga_settings[i].control = micpga_controls[i];
        micpga_settings[i].value = micpga;
        micpga_settings[i].value2 = micpga;
        if (apply_mixer_setting(config->mixer_bin, &micpga_settings[i]) < 0) {
            /*
             * The control's usable maximum is a property of the codec, not
             * of this scale.  If a value is refused, fall back to the level
             * the capture path used before rather than failing the whole
             * profile -- an unusable microphone is far worse than a quiet
             * one, and configure_capture_path() failing leaves the device
             * with no capture at all.
             */
            struct mixer_setting fallback;

            le_log_warn("micd: capture PGA %s refused for %s; using %d",
                        micpga, micpga_controls[i], MICPGA_DEFAULT_VOLUME);
            fallback.control = micpga_controls[i];
            fallback.value = default_micpga;
            fallback.value2 = default_micpga;
            if (apply_mixer_setting(config->mixer_bin, &fallback) < 0) {
                le_log_error("unable to apply microphone mixer control: %s",
                             micpga_controls[i]);
                return -1;
            }
        }
    }
    le_log_info("micd: capture PGA set to %s", micpga);
    return 0;
}

static int format_status(char *buffer, size_t size,
                         const struct micd_config *config,
                         int capture_active, int capture_configured)
{
    int values[MIC_LOGICAL_CHANNELS];
    int count = read_miccal(config->idme_dir, config->dt_idme_dir, values);
    int available = access(config->pcm_path, R_OK) == 0;
    char mics[16];
    char occluded[16];
    int n;

    format_mic_list(beam_mic_mask(), mics, sizeof(mics));
    format_lane_mask_json(current_occluded_lanes(), occluded,
                          sizeof(occluded));
    n = snprintf(
        buffer, size,
        "{\"available\":%s,\"simulated\":false,"
        "\"sources\":[{\"id\":\"0:24\",\"card\":0,\"device\":24,"
        "\"name\":\"Amazon MT8163 microphone array\","
        "\"rate\":16000,\"channels\":9,\"bits\":24,\"valid_bits\":16,"
        "\"encoding\":\"pcm_s24_3le\","
        "\"microphones\":["
        "{\"channel\":0,\"name\":\"Array microphone 1\"},"
        "{\"channel\":1,\"name\":\"Array microphone 2\"},"
        "{\"channel\":2,\"name\":\"Array microphone 3\"},"
        "{\"channel\":3,\"name\":\"Array microphone 4\"},"
        "{\"channel\":4,\"name\":\"Array microphone 5\"},"
        "{\"channel\":5,\"name\":\"Array microphone 6\"},"
        "{\"channel\":6,\"name\":\"Array microphone 7\"}]}],"
        "\"raw_channels\":9,\"active_microphone_channels\":7,"
        "\"inactive_transport_channels\":[7,8],\"logical_channels\":7,"
        "\"capture\":{\"active\":%s,\"owner\":%s},"
        "\"hardware_profile\":{\"name\":\"radar-audio-device-v4.02\","
        "\"configured\":%s,\"adc_codecs\":4,\"analog_pga_db\":20},"
        "\"calibration\":{\"q14\":[%d,%d,%d,%d,%d,%d,%d],"
        "\"fallback\":16384,\"source\":\"%s\","
        "\"values_found\":%d,\"complete\":%s,"
        "\"selected_logical_mics\":[%s],"
        "\"polarity\":\"all-positive-measured\","
        "\"applied_to_raw_stream\":false,"
        "\"applied_to_calibrated_stream\":true,"
        "\"mapping_available\":true,"
        "\"mapping\":\"measured; lane n is physical microphone n\","
        "\"geometry\":{\"reference\":\"0 deg front (volume down), clockwise viewed from above\",\"ring_lanes\":[0,1,2,3,4,5],\"ring_azimuth_deg\":[150,210,270,330,30,90],\"centre_lane\":6,\"ring_radius_mm\":36,\"lane_skew\":\"none measured\"},"
        "\"relative_delay_samples\":{}},"
        "\"pipeline\":{\"stage\":\"fixed-beam-select\","
        "\"microphone_mix\":\"%s\",\"microphone_lane\":%d,"
        "\"microphone_null\":%s,"
        "\"microphone_lane_aec\":%s,\"lanes_streaming\":%s,"
        "\"ring_follow_voice\":%s,\"microphone_beam_mics\":%d,"
        "\"beams\":%d,\"fft\":%d,\"hop\":%d,"
        "\"beam_design\":\"superdirective, white-noise gain >= -3 dB\","
        "\"highpass_hz\":80,\"highpass_order\":2,"
        "\"vad\":\"native-energy-baseline\","
        "\"occluded_lanes\":%s,"
        "\"aec\":false,\"beamforming\":true,\"wake_word\":false}}",
        available ? "true" : "false",
        capture_active ? "true" : "false",
        capture_active ? "\"raw-stream\"" : "null",
        capture_configured ? "true" : "false",
        values[0], values[1], values[2], values[3],
        values[4], values[5], values[6],
        miccal_source(config->idme_dir, config->dt_idme_dir),
        count, count == MIC_LOGICAL_CHANNELS ? "true" : "false",
        mics, le_mic_mix_name(current_mix_mode()), current_mix_lane(),
        beam_view && beam_view->null_enabled ? "true" : "false",
        beam_view && beam_view->lane_aec ? "true" : "false",
        beam_view && beam_view->lanes_streaming ? "true" : "false",
        beam_view && beam_view->ring_follow ? "true" : "false",
        beam_view && beam_view->beam_mics ? beam_view->beam_mics : 4,
        LE_BEAM_DEFAULT_BEAMS, LE_BEAM_FFT, LE_BEAM_HOP, occluded);
    return n < 0 || (size_t)n >= size ? -1 : n;
}

static int parse_channel(const char *args, int *channel)
{
    const char *key;
    const char *colon;
    char *end;
    long value;

    if (!args || !channel)
        return -1;
    key = strstr(args, "\"channel\"");
    if (!key)
        return -1;
    colon = strchr(key + 9, ':');
    if (!colon)
        return -1;
    errno = 0;
    value = strtol(colon + 1, &end, 10);
    if (errno || end == colon + 1 || value < 0 ||
        value >= MIC_CAPTURE_CHANNELS)
        return -1;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
        ++end;
    if (*end != ',' && *end != '}')
        return -1;
    *channel = (int)value;
    return 0;
}

static int relay_capture(int client_fd, const struct micd_config *config)
{
    int pipe_fds[2];
    pid_t capture;
    char buffer[8192];
    ssize_t count;

    if (pipe(pipe_fds) < 0)
        return -1;
    capture = fork();
    if (capture < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return -1;
    }
    if (capture == 0) {
        char *const argv[] = {
            (char *)"tinycap", (char *)"--",
            (char *)"-D", (char *)"0",
            (char *)"-d", (char *)"24",
            (char *)"-c", (char *)"9",
            (char *)"-r", (char *)"16000",
            (char *)"-b", (char *)"24",
            (char *)"-p", (char *)"640",
            /*
             * 640 frames is 40 ms at 16 kHz.  Four periods consume the
             * Amazon SPI PCM driver's full 69120-byte ring and provide
             * enough scheduling headroom for the wake inference thread.
             */
            (char *)"-n", (char *)"4",
            NULL
        };
        close(pipe_fds[0]);
        if (dup2(pipe_fds[1], STDOUT_FILENO) < 0)
            _exit(127);
        close(pipe_fds[1]);
        execv(config->capture_bin, argv);
        _exit(127);
    }
    close(pipe_fds[1]);
    while ((count = read(pipe_fds[0], buffer, sizeof(buffer))) > 0) {
        if (write_all(client_fd, buffer, (size_t)count) < 0)
            break;
    }
    close(pipe_fds[0]);
    kill(capture, SIGTERM);
    while (waitpid(capture, NULL, 0) < 0 && errno == EINTR)
        ;
    return count < 0 ? -1 : 0;
}

/* The child closes the client's socket and the pipe's read end, so the
   client sees the stream end as soon as the worker closes its copy, even if
   something the capture started outlives it. */
static pid_t start_capture(const struct micd_config *config, int output_fd,
                           int client_fd, int read_fd)
{
    pid_t capture = fork();

    if (capture != 0)
        return capture;
    {
        char *const argv[] = {
            (char *)"tinycap", (char *)"--",
            (char *)"-D", (char *)"0",
            (char *)"-d", (char *)"24",
            (char *)"-c", (char *)"9",
            (char *)"-r", (char *)"16000",
            (char *)"-b", (char *)"24",
            (char *)"-p", (char *)"640",
            (char *)"-n", (char *)"4",
            NULL
        };

        if (client_fd > STDERR_FILENO)
            close(client_fd);
        if (read_fd > STDERR_FILENO)
            close(read_fd);
        if (dup2(output_fd, STDOUT_FILENO) < 0)
            _exit(127);
        if (output_fd != STDOUT_FILENO)
            close(output_fd);
        execv(config->capture_bin, argv);
        _exit(127);
    }
}

/*
 * Streams calibrated mono audio. The OK header is the only success signal a
 * client gets, so it is written once tinycap has delivered its first period.
 * If tinycap exits first (the PCM is busy or missing), the client gets an
 * error and not an OK header followed by an empty stream.
 */
static int relay_capture_mono(int client_fd, unsigned long id,
                              const char *header, size_t header_size,
                              const struct micd_config *config,
                              int defer_gain, int lanes_ok, int lanes)
{
    static const uint8_t identity_map[LE_VOICE_LOGICAL_CHANNELS] =
        {0, 1, 2, 3, 4, 5, 6};
    static struct le_beamformer beamformer;
    struct le_voice_calibration calibration;
    struct le_voice_lane_highpass highpass;
    int wake_lock = -1;
    struct le_mic_watch lane_watch;
    unsigned long lane_windows_seen = 0;
    unsigned int lane_occluded_seen = 0;
    unsigned int mix_lanes;
    unsigned char input[LE_VOICE_RAW_FRAME_BYTES * 256];
    /* One sample per frame, or one per selected lane in lanes mode. */
    int16_t output[256 * LE_VOICE_LOGICAL_CHANNELS];
    unsigned int lane_count = 1;
    int miccal[LE_VOICE_LOGICAL_CHANNELS];
    size_t pending = 0;
    int pipe_fds[2];
    pid_t capture;
    ssize_t count = 0;
    /* A client that asked to defer the gain (waked, which runs the echo
     * canceller first) gets the unscaled stream and the gain in the header. */
    unsigned int digital_gain = defer_gain ? MIC_DIGITAL_GAIN_UNITY
                                           : digital_gain_from_environment();
    unsigned int mix_mask = LE_BEAM_DEFAULT_MIC_MASK;
    int result = -1;

    if (pipe(pipe_fds) < 0)
        return -1;
    capture = start_capture(config, pipe_fds[1], client_fd, pipe_fds[0]);
    if (capture < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return -1;
    }
    close(pipe_fds[1]);

    /*
     * This pinned tinycap treats "--" as a raw-stdout transport, so the
     * first byte read here is microphone PCM rather than a WAV header.
     */
    (void)read_miccal(config->idme_dir, config->dt_idme_dir, miccal);
    le_voice_calibration_init(
        &calibration, miccal, identity_map,
        LE_VOICE_CALIBRATION_DIRECT_Q14);
    if (le_beamformer_init(&beamformer, beam_mic_mask(),
                           LE_BEAM_DEFAULT_BEAMS) < 0) {
        close(pipe_fds[0]);
        kill(capture, SIGTERM);
        while (waitpid(capture, NULL, 0) < 0 && errno == EINTR)
            ;
        return -1;
    }
    le_voice_lane_highpass_init(&highpass);
    le_mic_watch_init(&lane_watch);
    mix_mask = beam_mic_mask();
    mix_lanes = mix_mask;
    if (lanes) {
        unsigned int lane;

        lane_count = 0;
        for (lane = 0; lane < LE_VOICE_LOGICAL_CHANNELS; ++lane)
            if (mix_mask & (1U << lane))
                ++lane_count;
        /* The client beamforms; publish once so the beams report keeps
         * micd's beam directions, then the client's reports fill it in. */
        beam_view_publish(&beamformer);
        if (beam_view) {
            beam_view->ext.reports = 0;
            beam_view->lanes_streaming = 1;
        }
    }

    count = read(pipe_fds[0], input, sizeof(input));
    if (count <= 0) {
        /* tinycap exited before its first period: no capture, say so. */
        char error[LE_ADAPTER_MSG_MAX];
        int n = le_adapter_respond_err(error, sizeof(error), id,
                                       "microphone capture unavailable");

        if (n > 0)
            (void)write_all(client_fd, error, (size_t)n);
    } else if (write_all(client_fd, header, header_size) == 0) {
        while (count > 0) {
            size_t available = pending + (size_t)count;
            size_t frames = available / LE_VOICE_RAW_FRAME_BYTES;
            size_t consumed = frames * LE_VOICE_RAW_FRAME_BYTES;

            if (frames > 0) {
                size_t frame;

                for (frame = 0; frame < frames; ++frame) {
                    int16_t logical[LE_VOICE_LOGICAL_CHANNELS];

                    le_voice_decode_calibrated(
                        input + frame * LE_VOICE_RAW_FRAME_BYTES,
                        &calibration, logical);
                    /*
                     * High-pass each lane before the array processing, as
                     * the stock MicPreProcess does.  Filtering the mixed
                     * output instead leaves rumble and correlated
                     * low-frequency energy in the beam covariance and in the
                     * average and single mixes.
                     */
                    le_voice_lane_highpass_process(&highpass, logical);
                    /* The beamformer runs in every mode, so its selection
                       and beam view stay warm; the mode only picks the
                       output.  In lanes mode the client runs it. */
                    unsigned int mode = current_mix_mode();
                    int16_t mixed = lanes ? 0
                                          : le_beamformer_sample(&beamformer,
                                                                 logical);

                    /*
                     * Watch what each lane actually hears.  The beamformer
                     * keeps the microphone set it was designed for, but a
                     * lane that has been covered or has failed must not
                     * drag the average or the automatic single-lane mix.
                     */
                    (void)le_mic_watch_feed(&lane_watch, logical, mix_mask);
                    if (le_mic_watch_windows(&lane_watch) !=
                        lane_windows_seen) {
                        unsigned int occluded;

                        lane_windows_seen =
                            le_mic_watch_windows(&lane_watch);
                        occluded = le_mic_watch_occluded(&lane_watch);
                        mix_lanes = mix_mask & ~occluded;
                        if (mix_lanes == 0)
                            mix_lanes = mix_mask;
                        lane_view_publish(&lane_watch, mix_mask);
                        if (occluded != lane_occluded_seen) {
                            char lanes[16];

                            lane_occluded_seen = occluded;
                            if (occluded) {
                                format_mic_list(occluded, lanes,
                                                sizeof(lanes));
                                le_log_warn(
                                    "micd: microphone lane(s) %s more than "
                                    "12 dB below the array; excluded from "
                                    "the average mix", lanes);
                            } else {
                                le_log_info(
                                    "micd: all microphone lanes back at "
                                    "array level");
                            }
                        }
                    }

                    if (lanes) {
                        unsigned int lane, k = 0;

                        for (lane = 0; lane < LE_VOICE_LOGICAL_CHANNELS;
                             ++lane)
                            if (mix_mask & (1U << lane))
                                output[frame * lane_count + k++] =
                                    logical[lane];
                        continue;
                    }
                    if (mode == LE_MIC_MIX_AVERAGE)
                        mixed = le_mic_mix_average(logical, mix_lanes);
                    else if (mode == LE_MIC_MIX_SINGLE)
                        mixed = le_mic_mix_single(logical, mix_lanes,
                                                  current_mix_lane());
                    output[frame] = mixed;
                    if (beamformer.fill == 0) {
                        le_beamformer_hold(
                            &beamformer,
                            beam_view && beam_view->playback_hold_until_ms >
                                             monotonic_ms());
                        le_beamformer_null(&beamformer,
                                           beam_view &&
                                               beam_view->null_enabled);
                        {
                            int lock = beam_view ? beam_view->lock_azimuth : -1;
                            int want = lock >= 0 &&
                                               monotonic_ms() <
                                                   beam_view->lock_until_ms
                                           ? lock
                                           : -1;

                            /* Only touch the lock on a change, and only the
                             * wake lock this worker set. */
                            if (want != wake_lock) {
                                le_beamformer_lock(&beamformer, want);
                                wake_lock = want;
                            }
                        }
                        beam_view_publish(&beamformer);
                    }
                }
                apply_digital_gain(output, frames * lane_count, digital_gain);
                if (write_all(client_fd, output,
                              frames * lane_count * sizeof(output[0])) < 0)
                    break;
                /* The per-microphone setting changed: end the stream so the
                 * client reconnects and gets the other format. */
                if (lanes_ok && beam_view &&
                    (beam_view->lane_aec ? 1 : 0) != lanes)
                    break;
                /* Likewise for the beam microphone set: the beamformer (here
                 * or in the client) is designed for one set. */
                if (beam_mic_mask() != mix_mask)
                    break;
            }
            pending = available - consumed;
            if (pending > 0)
                memmove(input, input + consumed, pending);
            count = read(pipe_fds[0], input + pending,
                         sizeof(input) - pending);
        }
        result = count < 0 ? -1 : 0;
    }
    beam_view_stop();
    if (lanes && beam_view)
        beam_view->lanes_streaming = 0;

    close(pipe_fds[0]);
    kill(capture, SIGTERM);
    while (waitpid(capture, NULL, 0) < 0 && errno == EINTR)
        ;
    return result;
}

static void run_stream_worker(int client_fd, unsigned long id, int channel,
                              int calibrated_mono, int defer_gain,
                              int lanes_ok, const struct micd_config *config)
{
    char data[512];
    char response[768];
    int lanes = lanes_ok && beam_view && beam_view->lane_aec;
    int n;

    if (calibrated_mono && lanes) {
        char mics[16];
        unsigned int mask = beam_mic_mask(), lane, count = 0;

        for (lane = 0; lane < LE_VOICE_LOGICAL_CHANNELS; ++lane)
            if (mask & (1U << lane))
                ++count;
        format_mic_list(mask, mics, sizeof(mics));
        n = snprintf(
            data, sizeof(data),
            "{\"format\":\"pcm_s16_le\",\"rate\":16000,"
            "\"channels\":%u,\"bits\":16,\"valid_bits\":16,"
            "\"selected_logical_mics\":[%s],\"lanes\":true,"
            "\"mic_mask\":%u,"
            "\"calibration_applied\":true,"
            "\"calibration_mode\":\"direct_q14\","
            "\"logical_map\":\"measured\","
            "\"beamforming\":\"client\","
            "\"beams\":%d,"
            "\"highpass_hz\":80,\"highpass_order\":2,\"digital_gain\":%u,"
            "\"digital_gain_applied\":%s}", count, mics, mask,
            LE_BEAM_DEFAULT_BEAMS, digital_gain_from_environment(),
            defer_gain ? "false" : "true");
    } else if (calibrated_mono) {
        char mics[16];

        format_mic_list(beam_mic_mask(), mics, sizeof(mics));
        n = snprintf(
            data, sizeof(data),
            "{\"format\":\"pcm_s16_le\",\"rate\":16000,"
            "\"channels\":1,\"bits\":16,\"valid_bits\":16,"
            "\"selected_logical_mics\":[%s],"
            "\"calibration_applied\":true,"
            "\"calibration_mode\":\"direct_q14\","
            "\"logical_map\":\"measured\","
            "\"beamforming\":\"fixed_beam_select\","
            "\"beams\":%d,\"latency_samples\":%d,"
            "\"highpass_hz\":80,\"highpass_order\":2,\"digital_gain\":%u,"
            "\"digital_gain_applied\":%s}", mics, LE_BEAM_DEFAULT_BEAMS,
            LE_BEAM_FFT, digital_gain_from_environment(),
            defer_gain ? "false" : "true");
    } else {
        n = snprintf(data, sizeof(data),
                     "{\"format\":\"pcm_s24_3le\",\"rate\":16000,"
                     "\"channels\":9,\"bits\":24,\"valid_bits\":16,"
                     "\"selected_raw_channel\":%d,"
                     "\"calibration_applied\":false}", channel);
    }
    if (n > 0 && (size_t)n < sizeof(data))
        n = le_adapter_respond_ok(response, sizeof(response), id, data);
    else
        n = -1;
    if (n > 0) {
        if (calibrated_mono) {
            /* relay_capture_mono sends this header once capture has started. */
            (void)relay_capture_mono(client_fd, id, response, (size_t)n,
                                     config, defer_gain, lanes_ok, lanes);
        } else if (write_all(client_fd, response, (size_t)n) == 0) {
            (void)relay_capture(client_fd, config);
        }
    }
    close(client_fd);
}

static int respond(int client_fd, unsigned long id, int ok,
                   const char *payload)
{
    char response[LE_ADAPTER_MSG_MAX];
    int n = ok
        ? le_adapter_respond_ok(response, sizeof(response), id, payload)
        : le_adapter_respond_err(response, sizeof(response), id, payload);

    return n < 0 ? -1 : write_all(client_fd, response, (size_t)n);
}

int main(int argc, char **argv)
{
    struct micd_config config = {
        LE_ADAPTER_MIC_SOCK,
        "/proc/idme",
        "/sys/firmware/devicetree/base/idme",
        "/dev/snd/pcmC0D24c",
        "/sbin/tinycap",
        "/sbin/tinymix"
    };
    pid_t stream_worker = -1;
    int capture_configured = 0;
    int listen_fd;
    int i;

    le_log_init("micd", argc, argv);
    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--foreground")) {
            continue;
        } else if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
            config.socket_path = argv[++i];
        } else if (!strcmp(argv[i], "--idme-dir") && i + 1 < argc) {
            config.idme_dir = argv[++i];
        } else if (!strcmp(argv[i], "--dt-idme-dir") && i + 1 < argc) {
            config.dt_idme_dir = argv[++i];
        } else if (!strcmp(argv[i], "--pcm-path") && i + 1 < argc) {
            config.pcm_path = argv[++i];
        } else if (!strcmp(argv[i], "--capture-bin") && i + 1 < argc) {
            config.capture_bin = argv[++i];
        } else if (!strcmp(argv[i], "--mixer-bin") && i + 1 < argc) {
            config.mixer_bin = argv[++i];
        } else if (!strcmp(argv[i], "--verbose") ||
                   !strcmp(argv[i], "--debug") ||
                   !strcmp(argv[i], "--quiet") ||
                   !strcmp(argv[i], "--syslog")) {
            continue;
        } else {
            fprintf(stderr, "Usage: %s [--foreground] [--socket PATH] "
                    "[--idme-dir DIR] [--pcm-path PATH] "
                    "[--dt-idme-dir DIR] "
                    "[--capture-bin PATH] [--mixer-bin PATH]\n", argv[0]);
            return 2;
        }
    }

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    signal(SIGCHLD, child_handler);
    signal(SIGPIPE, SIG_IGN);
    if (access(config.pcm_path, R_OK) == 0) {
        capture_configured = configure_capture_path(&config) == 0;
        if (capture_configured)
            le_log_info("Radar microphone mixer profile configured");
        else
            le_log_warn("microphone endpoint exists but mixer setup failed");
    }
    beam_view = mmap(NULL, sizeof(*beam_view), PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (beam_view == MAP_FAILED)
        beam_view = NULL;
    else {
        int mode, lane, null_enabled, lane_aec, ring_follow, beam_mics;

        memset(beam_view, 0, sizeof(*beam_view));
        saved_mix_settings(&mode, &lane, &null_enabled, &lane_aec,
                           &ring_follow, &beam_mics);
        beam_view->beam_mics = beam_mics;
        beam_view->lane_aec = lane_aec;
        beam_view->ring_follow = ring_follow;
        beam_view->mix_mode = (unsigned int)mode;
        beam_view->mix_lane = lane;
        beam_view->null_enabled = null_enabled;
        beam_view->lock_azimuth = -1;
    }
    listen_fd = le_adapter_listen(config.socket_path);
    if (listen_fd < 0) {
        le_log_perr("unable to listen on %s", config.socket_path);
        return 1;
    }
    le_log_info("microphone daemon listening on %s (capture idle)",
                config.socket_path);

    while (running) {
        struct pollfd descriptor;
        int client_fd;
        char message[LE_ADAPTER_MSG_MAX];
        char command[64];
        char status[LE_ADAPTER_MSG_MAX];
        char *args = NULL;
        unsigned long id = 0;

        if (child_changed || stream_worker > 0) {
            int child_status;
            pid_t result = 0;

            child_changed = 0;
            /*
             * -1 means "any child" to waitpid and "no worker" here, so the
             * old unconditional call waited on whatever else had exited:
             * configuring the capture path forks and reaps tinymix, and a
             * SIGCHLD from one of those made waitpid return -1 (ECHILD),
             * which compared equal to the sentinel and logged a false
             * "raw microphone stream stopped" at every boot.  Ask only
             * about a worker that actually exists.
             */
            if (stream_worker > 0)
                result = waitpid(stream_worker, &child_status, WNOHANG);
            if (stream_worker > 0 && result == stream_worker) {
                /* A worker that died mid-write must not leave stale beams. */
                if (beam_view) {
                    beam_view->running = 0;
                    beam_view->seq = (beam_view->seq + 1U) & ~1U;
                }
                le_log_info("raw microphone stream stopped");
                stream_worker = -1;
            }
        }
        descriptor.fd = listen_fd;
        descriptor.events = POLLIN;
        descriptor.revents = 0;
        if (poll(&descriptor, 1, 500) <= 0)
            continue;
        client_fd = le_adapter_accept(listen_fd);
        if (client_fd < 0)
            continue;
        if (read_request_line(client_fd, message, sizeof(message)) < 0 ||
            le_adapter_parse_request(message, command, sizeof(command),
                                     &args, &id) < 0) {
            (void)respond(client_fd, id, 0, "malformed request");
            close(client_fd);
            continue;
        }

        if (!strcmp(command, "status")) {
            if (format_status(status, sizeof(status), &config,
                              stream_worker > 0,
                              capture_configured) < 0)
                (void)respond(client_fd, id, 0, "status unavailable");
            else
                (void)respond(client_fd, id, 1, status);
            close(client_fd);
        } else if (!strcmp(command, "beams")) {
            if (format_beams(status, sizeof(status)) < 0)
                (void)respond(client_fd, id, 0, "beam state unavailable");
            else
                (void)respond(client_fd, id, 1, status);
            close(client_fd);
        } else if (!strcmp(command, "set_mix")) {
            int mode = mix_mode_from_json(args, "\"mode\"");

            if (mode < 0) {
                (void)respond(client_fd, id, 0,
                              "invalid microphone mix mode");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0,
                              "microphone mix is unavailable");
            } else {
                beam_view->mix_mode = (unsigned int)mode;
                le_log_info("microphone mix set to %s", le_mic_mix_name(mode));
                (void)snprintf(status, sizeof(status),
                               "{\"microphone_mix\":\"%s\"}",
                               le_mic_mix_name(mode));
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "set_playback")) {
            /* {"active":true|false}; see beam_view.playback_hold_until_ms. */
            int active = 0;

            if (bool_from_json(args, "\"active\"", &active) < 0) {
                (void)respond(client_fd, id, 0, "invalid playback state");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0,
                              "beam selection is unavailable");
            } else {
                beam_view->playback_hold_until_ms =
                    active ? monotonic_ms() + MICD_PLAYBACK_HOLD_MS : 0;
                (void)snprintf(status, sizeof(status),
                               "{\"playback_hold\":%s}",
                               active ? "true" : "false");
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "lock_beam")) {
            /*
             * {"hold_ms":0..30000,"azimuth_deg":-1..359}: pin the array to a
             * direction (default: the beam selected now, where the wake word
             * was just heard) so a TV or a second talker cannot take the beam
             * mid-request.  hold_ms 0 returns to automatic selection.
             */
            int hold_ms = 8000;
            int azimuth_deg = -1;
            int hold_rc = optional_int_from_json(args, "\"hold_ms\"", 0,
                                                 30000, &hold_ms);
            int azimuth_rc = optional_int_from_json(args, "\"azimuth_deg\"",
                                                    -1, 359, &azimuth_deg);

            if (hold_rc < 0 || azimuth_rc < 0) {
                (void)respond(client_fd, id, 0,
                              "hold_ms must be 0..30000 and azimuth_deg "
                              "-1..359");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0, "beam lock is unavailable");
            } else if (hold_ms == 0) {
                beam_view->lock_azimuth = -1;
                (void)respond(client_fd, id, 1, "{\"locked\":false}");
            } else {
                /* With lanes streamed, the client's beam is the one in use. */
                if (azimuth_deg < 0)
                    azimuth_deg = beam_view->lanes_streaming &&
                                          beam_view->ext.reports > 0
                                      ? beam_view->ext.selected_deg
                                      : beam_view->selected_deg;
                beam_view->lock_until_ms = monotonic_ms() + hold_ms;
                beam_view->lock_azimuth = azimuth_deg;
                le_log_info("beam locked to %d deg for %d ms", azimuth_deg,
                            hold_ms);
                (void)snprintf(status, sizeof(status),
                               "{\"locked\":true,\"azimuth_deg\":%d,"
                               "\"hold_ms\":%d}",
                               azimuth_deg, hold_ms);
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "unlock_beam")) {
            if (!beam_view) {
                (void)respond(client_fd, id, 0, "beam lock is unavailable");
            } else {
                beam_view->lock_azimuth = -1;
                (void)respond(client_fd, id, 1, "{\"locked\":false}");
            }
            close(client_fd);
        } else if (!strcmp(command, "set_null")) {
            /* {"enabled":true|false}; see le_beamformer_null. */
            int enabled = 0;

            if (bool_from_json(args, "\"enabled\"", &enabled) < 0) {
                (void)respond(client_fd, id, 0, "invalid null setting");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0,
                              "beam selection is unavailable");
            } else {
                beam_view->null_enabled = enabled;
                le_log_info("learned null %s", enabled ? "on" : "off");
                (void)snprintf(status, sizeof(status),
                               "{\"microphone_null\":%s}",
                               enabled ? "true" : "false");
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "set_lane_aec") ||
                   !strcmp(command, "set_ring_follow")) {
            /* Dev settings, {"enabled":true|false}; see struct beam_view. */
            int lane_aec = !strcmp(command, "set_lane_aec");
            int enabled = 0;

            if (bool_from_json(args, "\"enabled\"", &enabled) < 0) {
                (void)respond(client_fd, id, 0, "invalid setting");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0,
                              "beam selection is unavailable");
            } else {
                if (lane_aec)
                    beam_view->lane_aec = enabled;
                else
                    beam_view->ring_follow = enabled;
                le_log_info("%s %s",
                            lane_aec ? "per-microphone echo cancelling"
                                     : "ring follows voice",
                            enabled ? "on" : "off");
                (void)snprintf(status, sizeof(status),
                               lane_aec ? "{\"microphone_lane_aec\":%s}"
                                        : "{\"ring_follow_voice\":%s}",
                               enabled ? "true" : "false");
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "set_beam_mics")) {
            /* Dev setting, {"mics":4|6|7}; see struct beam_view. */
            int mics = 0;

            if (beam_mics_from_json(args, "\"mics\"", &mics) < 0) {
                (void)respond(client_fd, id, 0,
                              "mics must be 4, 6 or 7");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0,
                              "beam selection is unavailable");
            } else {
                beam_view->beam_mics = mics;
                le_log_info("beam microphones: %d", mics);
                (void)snprintf(status, sizeof(status),
                               "{\"microphone_beam_mics\":%d}", mics);
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "beam_report")) {
            /* The lanes client's beam view; see format_beams. */
            float power[LE_BEAM_MAX_BEAMS], floor_power[LE_BEAM_MAX_BEAMS];
            int count = float_array_from_json(args, "\"power\"", power,
                                              LE_BEAM_MAX_BEAMS);
            int floors = float_array_from_json(args, "\"floor\"",
                                               floor_power,
                                               LE_BEAM_MAX_BEAMS);
            int selected = -1, locked = 0, hold = 0, switches = 0,
                held = 0;

            if (!beam_view || !beam_view->lanes_streaming) {
                (void)respond(client_fd, id, 0, "no lanes stream is running");
            } else if (count < 1 || floors != count ||
                       optional_int_from_json(args, "\"selected_deg\"", 0,
                                              359, &selected) != 1) {
                (void)respond(client_fd, id, 0, "invalid beam report");
            } else {
                (void)bool_from_json(args, "\"locked\"", &locked);
                (void)bool_from_json(args, "\"hold\"", &hold);
                (void)optional_int_from_json(args, "\"switches\"", 0,
                                             INT_MAX, &switches);
                (void)optional_int_from_json(args, "\"held_switches\"", 0,
                                             INT_MAX, &held);
                beam_view->ext.seq++;
                __sync_synchronize();
                beam_view->ext.beam_count = (unsigned int)count;
                memcpy(beam_view->ext.power, power,
                       sizeof(float) * (size_t)count);
                memcpy(beam_view->ext.floor, floor_power,
                       sizeof(float) * (size_t)count);
                beam_view->ext.selected_deg = selected;
                beam_view->ext.locked = locked;
                beam_view->ext.hold = hold;
                beam_view->ext.switches = (unsigned long)switches;
                beam_view->ext.held_switches = (unsigned long)held;
                beam_view->ext.reports++;
                beam_view->ext.updated_ms = monotonic_ms();
                __sync_synchronize();
                beam_view->ext.seq++;
                (void)respond(client_fd, id, 1, "{}");
            }
            close(client_fd);
        } else if (!strcmp(command, "set_lane")) {
            int lane;

            if (lane_from_json(args, "\"lane\"", &lane) < 0) {
                (void)respond(client_fd, id, 0, "invalid microphone lane");
            } else if (!beam_view) {
                (void)respond(client_fd, id, 0,
                              "microphone lane is unavailable");
            } else {
                beam_view->mix_lane = lane;
                le_log_info("microphone lane set to %d", lane);
                (void)snprintf(status, sizeof(status),
                               "{\"microphone_lane\":%d}", lane);
                (void)respond(client_fd, id, 1, status);
            }
            close(client_fd);
        } else if (!strcmp(command, "stream_raw")) {
            int channel;
            pid_t worker;
            if (parse_channel(args, &channel) < 0) {
                (void)respond(client_fd, id, 0,
                              "invalid raw microphone channel");
                close(client_fd);
                continue;
            }
            if (access(config.pcm_path, R_OK) != 0) {
                (void)respond(client_fd, id, 0,
                              "microphone capture endpoint unavailable");
                close(client_fd);
                continue;
            }
            if (stream_worker > 0) {
                (void)respond(client_fd, id, 0,
                              "microphone capture is already in use");
                close(client_fd);
                continue;
            }
            capture_configured = configure_capture_path(&config) == 0;
            if (!capture_configured) {
                (void)respond(client_fd, id, 0,
                              "microphone mixer configuration failed");
                close(client_fd);
                continue;
            }
            worker = fork();
            if (worker < 0) {
                (void)respond(client_fd, id, 0,
                              "unable to start microphone stream");
                close(client_fd);
                continue;
            }
            if (worker == 0) {
                close(listen_fd);
                run_stream_worker(client_fd, id, channel, 0, 0, 0, &config);
                _exit(0);
            }
            stream_worker = worker;
            close(client_fd);
            le_log_info("raw microphone stream started (lane=%d)", channel);
        } else if (!strcmp(command, "stream_mono")) {
            pid_t worker;
            /*
             * "defer_gain": the client applies the digital gain itself.
             * waked does, after its echo canceller: at the stream's 4x the
             * device's own loud music clipped before the canceller saw it,
             * and clipped echo cannot be cancelled.
             */
            int defer_gain = 0;
            /*
             * "lanes": the client can cancel echo on each microphone and
             * beamform itself; it gets the lanes while the per-microphone
             * dev setting is on, the beam otherwise.
             */
            int lanes_ok = 0;

            if (!args || bool_from_json(args, "\"defer_gain\"", &defer_gain) < 0)
                defer_gain = 0;
            if (!args || bool_from_json(args, "\"lanes\"", &lanes_ok) < 0)
                lanes_ok = 0;
            if (access(config.pcm_path, R_OK) != 0) {
                (void)respond(client_fd, id, 0,
                              "microphone capture endpoint unavailable");
                close(client_fd);
                continue;
            }
            if (stream_worker > 0) {
                (void)respond(client_fd, id, 0,
                              "microphone capture is already in use");
                close(client_fd);
                continue;
            }
            capture_configured = configure_capture_path(&config) == 0;
            if (!capture_configured) {
                (void)respond(client_fd, id, 0,
                              "microphone mixer configuration failed");
                close(client_fd);
                continue;
            }
            worker = fork();
            if (worker < 0) {
                (void)respond(client_fd, id, 0,
                              "unable to start calibrated microphone stream");
                close(client_fd);
                continue;
            }
            if (worker == 0) {
                close(listen_fd);
                run_stream_worker(client_fd, id, 0, 1, defer_gain, lanes_ok,
                                  &config);
                _exit(0);
            }
            stream_worker = worker;
            close(client_fd);
            le_log_info("calibrated mono microphone stream started");
        } else if (!strcmp(command, "stream_logical")) {
            (void)respond(client_fd, id, 0,
                          "logical microphone mapping is not available");
            close(client_fd);
        } else {
            (void)respond(client_fd, id, 0, "unknown command");
            close(client_fd);
        }
    }

    if (stream_worker > 0) {
        kill(stream_worker, SIGTERM);
        while (waitpid(stream_worker, NULL, 0) < 0 && errno == EINTR)
            ;
    }
    close(listen_fd);
    unlink(config.socket_path);
    le_log_info("microphone daemon stopped");
    return 0;
}
