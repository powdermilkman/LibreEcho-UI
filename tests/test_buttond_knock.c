#define _POSIX_C_SOURCE 200809L

/*
 * Host regression for knock commands in buttond. Includes buttond.c; ledd,
 * audiod, waked, radiod and timerd are small AF_UNIX mock servers that log
 * every request, and a datagram socket stands in for esphomed's button event
 * socket. Covers: what a double knock does (ringing timer first, then
 * play/pause), that three knocks only reach Home Assistant, the subscription
 * wire (subscribe reply, events split across reads, junk lines), and turning
 * the setting on and off. No microphone or hardware evidence is claimed.
 */
#include "buttond_fixture.h"
#define open buttond_fixture_open
static char test_config_path[256];
#define LE_BUTTOND_CONFIG test_config_path
#define main buttond_program_main
#include "../src/adapter/buttond.c"
#undef main
#undef open

#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

enum { MOCK_LED, MOCK_AUDIO, MOCK_WAKE, MOCK_RADIO, MOCK_TIMER, MOCK_COUNT };
static const char *mock_names[MOCK_COUNT] = {"led", "audio", "wake", "radio", "timer"};
static pid_t mock_pids[MOCK_COUNT], fixture_owner;
static char directory[] = "/tmp/libreecho-button-knock-XXXXXX";
static char sockets[MOCK_COUNT][256], logs[MOCK_COUNT][256];
static char state_path[256], event_path[256];
static int failures;

static void cleanup(void)
{
    int i;
    if (getpid() != fixture_owner) return;
    for (i = 0; i < MOCK_COUNT; ++i) {
        if (mock_pids[i] > 0) { kill(mock_pids[i], SIGTERM); waitpid(mock_pids[i], NULL, 0); }
        unlink(sockets[i]);
        unlink(logs[i]);
    }
    unlink(event_path);
    unlink(state_path);
    unlink(test_config_path);
    rmdir(directory);
}

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "knock check failed at line %d: %s\n", __LINE__, #condition); \
    failures++; } } while (0)
#define REQUIRE(condition) do { if (!(condition)) { \
    fprintf(stderr, "knock setup failed at line %d: %s\n", __LINE__, #condition); \
    exit(1); } } while (0)

static void bind_path(int fd, const char *path)
{
    struct sockaddr_un address;
    size_t n = strlen(path);

    REQUIRE(n < sizeof(address.sun_path));
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, n + 1);
    unlink(path);
    REQUIRE(bind(fd, (struct sockaddr *)&address,
                 (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1)) == 0);
}

/* "ringing radio_playing" as two integers. */
static void read_state(int *ringing, int *playing)
{
    FILE *f = fopen(state_path, "r");
    *ringing = *playing = 0;
    if (!f) return;
    if (fscanf(f, "%d %d", ringing, playing) != 2) *ringing = *playing = 0;
    fclose(f);
}

static void write_state(int ringing, int playing)
{
    FILE *f = fopen(state_path, "w");
    REQUIRE(f != NULL);
    fprintf(f, "%d %d\n", ringing, playing);
    REQUIRE(fclose(f) == 0);
}

static void mock_daemon(int listen_fd, int kind)
{
    FILE *log = fopen(logs[kind], "a");

    if (!log) _exit(2);
    for (;;) {
        char request[4096], response[512];
        ssize_t used = 0;
        int ringing, playing;
        int fd = accept(listen_fd, NULL, NULL);

        if (fd < 0) _exit(2);
        while (used < (ssize_t)sizeof(request) - 1) {
            ssize_t n = read(fd, request + used, sizeof(request) - 1 - (size_t)used);
            if (n <= 0) break;
            used += n;
            if (memchr(request, '\n', (size_t)used)) break;
        }
        request[used > 0 ? used : 0] = '\0';
        fputs(request, log);
        fflush(log);
        read_state(&ringing, &playing);
        snprintf(response, sizeof(response), "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{}}\n");
        if (kind == MOCK_TIMER && strstr(request, "\"cmd\":\"dismiss_all\"")) {
            snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"dismissed\":%d}}\n", ringing);
            write_state(0, playing);
        } else if (kind == MOCK_AUDIO && strstr(request, "\"cmd\":\"status\"")) {
            snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"volume\":50,\"muted\":false,"
                     "\"noise_active\":false}}\n");
        } else if (kind == MOCK_RADIO && strstr(request, "\"cmd\":\"status\"")) {
            snprintf(response, sizeof(response),
                     "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{\"playing\":%s,\"paused\":false}}\n",
                     playing ? "true" : "false");
        } else if (kind == MOCK_RADIO && strstr(request, "\"cmd\":\"pause\"")) {
            write_state(ringing, 0);
        } else if (kind == MOCK_WAKE && strstr(request, "\"cmd\":\"subscribe\"")) {
            /* Hold the subscription: reply, then keep the socket open. */
            snprintf(response, sizeof(response), "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{}}\n");
            if (write(fd, response, strlen(response)) < 0) _exit(2);
            /* A child holds it until buttond hangs up. */
            if (!fork()) { char sink[64]; while (read(fd, sink, sizeof(sink)) > 0) {} _exit(0); }
            close(fd);
            continue;
        }
        if (write(fd, response, strlen(response)) != (ssize_t)strlen(response)) _exit(2);
        close(fd);
    }
}

static int count_in(int kind, const char *needle)
{
    char data[32768];
    FILE *file = fopen(logs[kind], "r");
    size_t n;
    int count = 0;
    const char *p;

    if (!file) return 0;
    n = fread(data, 1, sizeof(data) - 1, file);
    fclose(file);
    data[n] = '\0';
    for (p = data; (p = strstr(p, needle)); p += strlen(needle))
        count++;
    return count;
}

/* The mock logs after the client has moved on; give it a moment. */
static int eventually(int kind, const char *needle, int want)
{
    int tries;
    for (tries = 0; tries < 100 && count_in(kind, needle) != want; ++tries)
    {
        struct timespec pause_for = {0, 10000000L};
        nanosleep(&pause_for, NULL);
    }
    return count_in(kind, needle) == want;
}

static void truncate_logs(void)
{
    int i;
    for (i = 0; i < MOCK_COUNT; ++i) {
        FILE *f = fopen(logs[i], "r+");
        if (f) { if (ftruncate(fileno(f), 0) != 0) failures++; fclose(f); }
    }
}

/* Every datagram esphomed would have received, joined by '|'. */
static void drain_events(int fd, char *out, size_t size)
{
    char message[64];
    ssize_t n;

    out[0] = '\0';
    while ((n = recv(fd, message, sizeof(message) - 1, MSG_DONTWAIT)) > 0) {
        message[n] = '\0';
        if (out[0]) strncat(out, "|", size - strlen(out) - 1);
        strncat(out, message, size - strlen(out) - 1);
    }
}

int main(void)
{
    struct context ctx;
    char events[256];
    int event_fd, pair[2], i;

    fixture_owner = getpid();
    REQUIRE(atexit(cleanup) == 0);
    REQUIRE(mkdtemp(directory) != NULL);
    snprintf(state_path, sizeof(state_path), "%s/state", directory);
    snprintf(test_config_path, sizeof(test_config_path), "%s/config.json", directory);
    snprintf(event_path, sizeof(event_path), "%s/events.sock", directory);
    write_state(0, 0);
    for (i = 0; i < MOCK_COUNT; ++i) {
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        snprintf(sockets[i], sizeof(sockets[i]), "%s/%s.sock", directory, mock_names[i]);
        snprintf(logs[i], sizeof(logs[i]), "%s/%s.log", directory, mock_names[i]);
        bind_path(fd, sockets[i]);
        REQUIRE(listen(fd, 8) == 0);
        mock_pids[i] = fork();
        REQUIRE(mock_pids[i] >= 0);
        if (!mock_pids[i]) mock_daemon(fd, i);
        close(fd);
    }
    event_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    REQUIRE(event_fd >= 0);
    bind_path(event_fd, event_path);

    memset(&ctx, 0, sizeof(ctx));
    ctx.audio_sock = sockets[MOCK_AUDIO];
    ctx.led_sock = sockets[MOCK_LED];
    ctx.wake_sock = sockets[MOCK_WAKE];
    ctx.radio_sock = sockets[MOCK_RADIO];
    ctx.timer_sock = sockets[MOCK_TIMER];
    ctx.event_sock = event_path;
    ctx.knock_fd = -1;
    ctx.volume = -1;
    ctx.muted = -1;
    ctx.indicated_mute = -1;
    ctx.action_brightness = 70;

    /* Double knock with a timer ringing: dismissed, nothing else touched. */
    write_state(1, 1);
    knock_event(&ctx, 2);
    CHECK(count_in(MOCK_TIMER, "\"cmd\":\"dismiss_all\"") == 1);
    CHECK(count_in(MOCK_RADIO, "\"cmd\":\"pause\"") == 0);
    CHECK(count_in(MOCK_LED, "\"owner\":\"action\"") == 1);
    drain_events(event_fd, events, sizeof(events));
    CHECK(!strcmp(events, "knock double_knock"));

    /* Nothing ringing, radio playing: play/pause pauses it. */
    truncate_logs();
    knock_event(&ctx, 2);
    CHECK(count_in(MOCK_RADIO, "\"cmd\":\"pause\"") == 1);
    CHECK(count_in(MOCK_LED, "\"owner\":\"action\"") == 1);

    /* Nothing to do at all: silent -- no refused tone, no flash. */
    write_state(0, 0);
    truncate_logs();
    ctx.paused_source = PAUSED_NONE;
    knock_event(&ctx, 2);
    CHECK(count_in(MOCK_AUDIO, "\"cmd\":\"cue\"") == 0);
    CHECK(count_in(MOCK_LED, "\"owner\":\"action\"") == 0);
    drain_events(event_fd, events, sizeof(events));
    CHECK(!strcmp(events, "knock double_knock|knock double_knock"));

    /* Three knocks: Home Assistant only. */
    write_state(1, 1);
    truncate_logs();
    knock_event(&ctx, 3);
    CHECK(count_in(MOCK_TIMER, "dismiss_all") == 0);
    CHECK(count_in(MOCK_RADIO, "pause") == 0);
    drain_events(event_fd, events, sizeof(events));
    CHECK(!strcmp(events, "knock triple_knock"));

    /* The wire: subscribe reply, then events split across reads and junk. */
    write_state(0, 1);
    truncate_logs();
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    REQUIRE(fcntl(pair[0], F_SETFL, O_NONBLOCK) == 0);
    ctx.knock_enabled = 1;
    ctx.smoke_enabled = 0;
    ctx.knock_fd = pair[0];
    ctx.knock_ready = 0;
    ctx.knock_rx_n = 0;
    {
        const char *wire[] = {
            "{\"v\":1,\"id\":1,\"ok\":true,\"data\":{}}\n{\"event\":\"wake_det",
            "ected\",\"data\":{\"detection_sample\":1}}\n{\"event\":\"knock_detected\",",
            "\"data\":{\"detection_sample\":5,\"knocks\":2}}\n",
            "{\"event\":\"smoke_alarm_detected\",\"data\":{\"pulses\":3}}\nnot json\n"
            "{\"event\":\"knock_detected\",\"data\":{\"knocks\":1}}\n"
        };
        size_t w;
        for (w = 0; w < sizeof(wire) / sizeof(wire[0]); ++w) {
            REQUIRE(write(pair[1], wire[w], strlen(wire[w])) == (ssize_t)strlen(wire[w]));
            knock_read(&ctx);
        }
    }
    CHECK(ctx.knock_ready == 1);
    CHECK(ctx.knock_fd == pair[0]);
    CHECK(count_in(MOCK_RADIO, "\"cmd\":\"pause\"") == 1);
    drain_events(event_fd, events, sizeof(events));
    CHECK(!strcmp(events, "knock double_knock"));   /* smoke ignored: sound events off */

    /* With sound events on, waked's smoke alarm pattern goes to the sound
       event entity; knocks are ignored while knock commands are off. */
    ctx.knock_enabled = 0;
    ctx.smoke_enabled = 1;
    {
        const char *line = "{\"event\":\"knock_detected\",\"data\":{\"knocks\":2}}\n"
                           "{\"event\":\"smoke_alarm_detected\",\"data\":{\"pulses\":3}}\n";
        REQUIRE(write(pair[1], line, strlen(line)) == (ssize_t)strlen(line));
        knock_read(&ctx);
    }
    drain_events(event_fd, events, sizeof(events));
    CHECK(!strcmp(events, "sound smoke_alarm"));
    CHECK(count_in(MOCK_RADIO, "\"cmd\":\"pause\"") == 1);
    ctx.knock_enabled = 1;
    ctx.smoke_enabled = 0;
    /* waked going away closes the subscription for a retry. */
    close(pair[1]);
    knock_read(&ctx);
    CHECK(ctx.knock_fd == -1);

    /* A refused subscription is closed, not treated as events. */
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    REQUIRE(fcntl(pair[0], F_SETFL, O_NONBLOCK) == 0);
    ctx.knock_fd = pair[0];
    ctx.knock_ready = 0;
    ctx.knock_rx_n = 0;
    REQUIRE(write(pair[1], "{\"ok\":false,\"error\":\"subscriber limit reached\"}\n", 48) == 48);
    knock_read(&ctx);
    CHECK(ctx.knock_fd == -1);
    close(pair[1]);

    /* Setting on: set_knock then subscribe; off: closed and switched off. */
    truncate_logs();
    {
        FILE *f = fopen(test_config_path, "w");
        REQUIRE(f != NULL);
        fputs("{\"knock_commands\":true}", f);
        REQUIRE(fclose(f) == 0);
    }
    refresh_tone_setting(&ctx);
    CHECK(ctx.knock_enabled == 1);
    ctx.knock_retry_ms = 0;
    knock_maintain(&ctx, 1000);
    CHECK(ctx.knock_fd >= 0);
    CHECK(count_in(MOCK_WAKE, "\"cmd\":\"set_knock\",\"args\":{\"enabled\":true}") == 1);
    CHECK(eventually(MOCK_WAKE, "\"cmd\":\"subscribe\"", 1));
    knock_maintain(&ctx, 1001);   /* already subscribed: nothing more */
    CHECK(count_in(MOCK_WAKE, "\"cmd\":\"set_knock\"") == 1);
    {
        FILE *f = fopen(test_config_path, "w");
        REQUIRE(f != NULL);
        fputs("{\"knock_commands\":false}", f);
        REQUIRE(fclose(f) == 0);
    }
    refresh_tone_setting(&ctx);
    knock_maintain(&ctx, 1002);
    CHECK(ctx.knock_fd == -1);
    CHECK(eventually(MOCK_WAKE, "\"enabled\":false", 1));

    /* sound_events alone holds the subscription for the smoke alarm detector. */
    truncate_logs();
    {
        FILE *f = fopen(test_config_path, "w");
        REQUIRE(f != NULL);
        fputs("{\"knock_commands\":false,\"sound_events\":true}", f);
        REQUIRE(fclose(f) == 0);
    }
    refresh_tone_setting(&ctx);
    CHECK(ctx.smoke_enabled == 1 && ctx.knock_enabled == 0);
    ctx.knock_retry_ms = 0;
    knock_maintain(&ctx, 2000);
    CHECK(ctx.knock_fd >= 0);
    CHECK(eventually(MOCK_WAKE, "\"cmd\":\"set_smoke_alarm\",\"args\":{\"enabled\":true}", 1));
    CHECK(count_in(MOCK_WAKE, "\"cmd\":\"set_knock\"") == 0);
    {
        FILE *f = fopen(test_config_path, "w");
        REQUIRE(f != NULL);
        fputs("{\"sound_events\":false}", f);
        REQUIRE(fclose(f) == 0);
    }
    refresh_tone_setting(&ctx);
    knock_maintain(&ctx, 2001);
    CHECK(ctx.knock_fd == -1);
    CHECK(eventually(MOCK_WAKE, "\"cmd\":\"set_smoke_alarm\",\"args\":{\"enabled\":false}", 1));

    close(event_fd);
    if (failures) {
        fprintf(stderr, "buttond knock: %d check(s) failed\n", failures);
        return 1;
    }
    puts("buttond knock: ok");
    return 0;
}
