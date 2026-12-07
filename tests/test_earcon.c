#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

/*
 * Voice earcons (src/adapter/earcon.h) and audiod's "earcon" command.
 *
 * The renderer half checks the rules the sounds are written to: no click at
 * either end, quiet peaks, the listening sounds decay fast, each sound has
 * its own contour (listen rises, end and error fall) and a follow-up is
 * shorter than a wake. The daemon half drives the real request handler
 * against a local FIFO (never ALSA) and checks that exactly the rendered
 * samples reach the system bus, as stereo, and that bad names are refused.
 */
#ifndef LE_AUDIOD_SOURCE
#define LE_AUDIOD_SOURCE "../src/adapter/audiod.c"
#endif
#define main audiod_program_main
#include LE_AUDIOD_SOURCE
#undef main

#include <stdio.h>

#define CHECK(condition) do {                                               \
    if (!(condition)) {                                                     \
        fprintf(stderr, "earcon: check failed at %s:%d: %s\n",             \
                __FILE__, __LINE__, #condition);                            \
        return 1;                                                           \
    }                                                                       \
} while (0)

static int16_t pcm[LE_EARCON_MAX_FRAMES];

static double peak_dbfs(const int16_t *s, size_t from, size_t to)
{
    int peak = 0;
    size_t i;

    for (i = from; i < to; ++i)
        if (abs(s[i]) > peak)
            peak = abs(s[i]);
    return peak ? 20.0 * log10(peak / 32767.0) : -200.0;
}

/* Zero crossings per second over a window: a rough pitch, enough for contour. */
static double crossings_hz(const int16_t *s, size_t from, size_t to)
{
    size_t i, n = 0;

    for (i = from + 1; i < to; ++i)
        if ((s[i - 1] < 0) != (s[i] < 0))
            ++n;
    return (double)n * LE_EARCON_RATE / 2.0 / (double)(to - from);
}

#define MS(x) ((size_t)LE_EARCON_RATE * (x) / 1000U)

static int check_renderer(void)
{
    size_t lengths[LE_EARCON_COUNT];
    int id;

    for (id = 0; id < LE_EARCON_COUNT; ++id) {
        size_t n = le_earcon_render(id, pcm, LE_EARCON_MAX_FRAMES);
        double peak = peak_dbfs(pcm, 0, n);

        CHECK(n > MS(100) && n <= LE_EARCON_MAX_FRAMES);
        CHECK(le_earcon_index(le_earcons[id].name) == id);
        /* No click: silent first sample, ramps at both ends. */
        CHECK(pcm[0] == 0);
        CHECK(abs(pcm[n - 1]) < 64);
        CHECK(peak_dbfs(pcm, 0, 5) < -40.0);
        /* Quiet, but audible. */
        CHECK(peak < -14.0 && peak > -24.0);
        lengths[id] = n;
    }
    CHECK(le_earcon_index("chirp") < 0 && le_earcon_index(NULL) < 0);
    CHECK(le_earcon_render(LE_EARCON_COUNT, pcm, LE_EARCON_MAX_FRAMES) == 0);
    CHECK(le_earcon_render(LE_EARCON_LISTEN, pcm, 10) == 0);

    /* The sounds that play while the microphone is open die away fast. */
    CHECK(lengths[LE_EARCON_FOLLOWUP] < lengths[LE_EARCON_LISTEN]);
    le_earcon_render(LE_EARCON_LISTEN, pcm, LE_EARCON_MAX_FRAMES);
    CHECK(peak_dbfs(pcm, MS(220), lengths[LE_EARCON_LISTEN]) < -40.0);
    CHECK(crossings_hz(pcm, MS(5), MS(60)) + 150.0 < crossings_hz(pcm, MS(80), MS(160)));
    le_earcon_render(LE_EARCON_FOLLOWUP, pcm, LE_EARCON_MAX_FRAMES);
    CHECK(peak_dbfs(pcm, MS(150), lengths[LE_EARCON_FOLLOWUP]) < -40.0);
    le_earcon_render(LE_EARCON_END, pcm, LE_EARCON_MAX_FRAMES);
    CHECK(crossings_hz(pcm, MS(5), MS(70)) > crossings_hz(pcm, MS(90), MS(180)) + 150.0);
    le_earcon_render(LE_EARCON_ERROR, pcm, LE_EARCON_MAX_FRAMES);
    CHECK(crossings_hz(pcm, MS(5), MS(150)) > crossings_hz(pcm, MS(170), MS(320)) + 40.0);
    CHECK(crossings_hz(pcm, MS(5), MS(150)) < 700.0);
    return 0;
}

static int fifo_fd = -1;

static size_t drain(unsigned char *out, size_t cap)
{
    size_t got = 0;
    int quiet = 0;

    while (quiet < 20) {
        struct pollfd ready = { fifo_fd, POLLIN, 0 };
        ssize_t n;

        if (poll(&ready, 1, 20) <= 0) {
            ++quiet;
            continue;
        }
        n = read(fifo_fd, out + got, cap - got);
        if (n > 0) {
            got += (size_t)n;
            quiet = 0;
        } else {
            ++quiet;
            usleep(20 * 1000);
        }
    }
    return got;
}

static int request(struct audio_hw *audio, const char *args, char *response, size_t size)
{
    char line[256];

    snprintf(line, sizeof(line), "{\"v\":1,\"id\":1,\"cmd\":\"earcon\",\"args\":%s}", args);
    handle_request(audio, line, response, size);
    return strstr(response, "\"ok\":true") != NULL;
}

int main(void)
{
    char directory[] = "/tmp/libreecho-earcon-XXXXXX";
    char fifo_path[256], response[1024];
    static unsigned char bus[LE_EARCON_MAX_FRAMES * 4 + 4096];
    struct audio_hw audio;
    size_t frames, got, i;
    int status = 1;

    if (check_renderer())
        return 1;
    if (!mkdtemp(directory))
        return 1;
    snprintf(fifo_path, sizeof(fifo_path), "%s/system.pcm", directory);
    /* No owner sounds in this directory, so the built-in earcons play. */
    setenv(LE_EVENT_SOUND_DIR_ENV, directory, 1);
    if (mkfifo(fifo_path, 0600) < 0 ||
        (fifo_fd = open(fifo_path, O_RDONLY | O_NONBLOCK)) < 0)
        goto done;
    memset(&audio, 0, sizeof(audio));
    audio.output_available = 1;
    snprintf(audio.system_audio_bus, sizeof(audio.system_audio_bus), "%s", fifo_path);

    if (!request(&audio, "{\"name\":\"followup\"}", response, sizeof(response))) {
        fprintf(stderr, "earcon: followup refused: %s\n", response);
        goto done;
    }
    got = drain(bus, sizeof(bus));
    frames = le_earcon_render(LE_EARCON_FOLLOWUP, pcm, LE_EARCON_MAX_FRAMES);
    if (got != frames * 4) {
        fprintf(stderr, "earcon: wrote %zu bytes, expected %zu\n", got, frames * 4);
        goto done;
    }
    for (i = 0; i < frames; ++i) {
        int16_t left, right;

        memcpy(&left, bus + i * 4, 2);
        memcpy(&right, bus + i * 4 + 2, 2);
        if (left != pcm[i] || right != pcm[i]) {
            fprintf(stderr, "earcon: frame %zu differs\n", i);
            goto done;
        }
    }
    if (request(&audio, "{\"name\":\"chirp\"}", response, sizeof(response)) ||
        request(&audio, "{}", response, sizeof(response))) {
        fprintf(stderr, "earcon: unknown name accepted\n");
        goto done;
    }
    usleep(300 * 1000);
    if (!request(&audio, "{\"name\":\"error\"}", response, sizeof(response)) ||
        drain(bus, sizeof(bus)) != le_earcon_render(LE_EARCON_ERROR, pcm, LE_EARCON_MAX_FRAMES) * 4) {
        fprintf(stderr, "earcon: error sound not written whole\n");
        goto done;
    }
    puts("earcon: renderer rules and audiod command: PASS");
    status = 0;
done:
    if (fifo_fd >= 0)
        close(fifo_fd);
    unlink(fifo_path);
    rmdir(directory);
    return status;
}
