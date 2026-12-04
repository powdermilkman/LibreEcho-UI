#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#define LE_AIRPLAY_ACTIVE_PATH "/tmp/libreecho-audiod-review-airplay.active"
#define LE_AIRPLAY_RESTORE_PATH "/tmp/libreecho-audiod-review-airplay.restore"
#define LE_AIRPLAY_MASTER_ACK_PATH "/tmp/libreecho-audiod-review-airplay.master"
#define LE_MASTER_VOLUME_DIR "/tmp/libreecho-audiod-review-runtime"
#define LE_MASTER_VOLUME_PATH LE_MASTER_VOLUME_DIR "/master.volume"
#define LE_SOUND_DIR "/tmp/libreecho-audiod-review-sounds"
#define LE_VOLUME_LEVELING_PATH "/tmp/libreecho-audiod-review-volume-leveling"
#define LE_REPLY_VOLUME_PATH "/tmp/libreecho-audiod-review-reply-volume"
#define LE_VOLUME_SAVE_PATH "/tmp/libreecho-audiod-review-volume"
#define LE_REPLY_VOLUME_RUNTIME_PATH LE_MASTER_VOLUME_DIR "/reply.volume"
#define LE_DUCK_PERCENT_PATH "/tmp/libreecho-audiod-review-duck-percent"
#define LE_DUCK_PERCENT_RUNTIME_PATH LE_MASTER_VOLUME_DIR "/duck.volume"
#define LE_TONE_PATH "/tmp/libreecho-audiod-review-tone"
#define LE_BOOST_PATH "/tmp/libreecho-audiod-review-speaker-boost"
#define LE_TONE_RUNTIME_PATH LE_MASTER_VOLUME_DIR "/tone.conf"
#define LE_BOOST_RUNTIME_PATH LE_MASTER_VOLUME_DIR "/boost.conf"
#define LE_ROOM_PATH "/tmp/libreecho-audiod-review-room-eq"
#define LE_ROOM_RUNTIME_PATH LE_MASTER_VOLUME_DIR "/room.conf"
#define LE_AVL_DISABLED_DIR "/tmp/libreecho-audiod-review-run"
#define LE_AVL_DISABLED_PATH LE_AVL_DISABLED_DIR "/avl.disabled"
#include <sys/syscall.h>
#include <stdarg.h>
static int review_ioctl(int fd, unsigned long request, ...);
#define ioctl review_ioctl
#define main audiod_program_main
#include "../src/adapter/audiod.c"
#undef main
#undef ioctl

#include <stdio.h>
#include <dirent.h>

static void require_condition(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "audiod review regression: %s\n", message);
        _exit(1);
    }
}

static int codec_raw, codec_writes, codec_fail;
static int review_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    void *arg;
    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (fd != 100000) return (int)syscall(SYS_ioctl, fd, request, arg);
    if (codec_fail) { errno = EIO; return -1; }
    if (request == SNDRV_CTL_IOCTL_ELEM_READ) {
        ((struct snd_ctl_elem_value *)arg)->value.integer.value[0] = codec_raw;
        return 0;
    }
    if (request == SNDRV_CTL_IOCTL_ELEM_WRITE) {
        codec_raw = (int)((struct snd_ctl_elem_value *)arg)->value.integer.value[0];
        codec_writes++;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

static void fixture_restart_codec(struct audio_hw *audio)
{
    audio->ctl_fd = 100000;
    audio->master.found = audio->master.writable = 1;
    audio->master.info.type = SNDRV_CTL_ELEM_TYPE_INTEGER;
    audio->master.info.value.integer.min = 0;
    audio->master.info.value.integer.max = 151;
    audio->master.info.count = 1;
    snprintf(audio->master.name, sizeof(audio->master.name), "PCM Playback Volume");
}

static void fixture_codec(struct audio_hw *audio)
{
    codec_raw = 0; codec_writes = 0; codec_fail = 0;
    fixture_restart_codec(audio);
}

static void assert_published(int value, const char *message)
{
    char text[8], expected[8];
    int fd = open(LE_MASTER_VOLUME_PATH, O_RDONLY | O_NOFOLLOW);
    ssize_t n;
    require_condition(fd >= 0, message);
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    require_condition(n > 0, message);
    text[n] = '\0';
    snprintf(expected, sizeof(expected), "%d\n", value);
    require_condition(!strcmp(text, expected), message);
}

static void test_startup_runtime_and_reference(void)
{
    struct audio_hw audio;
    unlink(LE_MASTER_VOLUME_PATH); rmdir(LE_MASTER_VOLUME_DIR);
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    require_condition(audio_set_volume(&audio, 50) == 0, "cold startup creates runtime directory");
    assert_published(50, "cold startup publishes logical level");
    require_condition(codec_raw == 127 && codec_writes == 1, "one raw unity write");
    require_condition(audio_set_volume(&audio, 25) == 0 && codec_writes == 1,
                      "ordinary callback only publishes software level");
    assert_published(25, "button change published");
    codec_raw = 0;
    refresh_state(&audio);
    require_condition(codec_raw == 127 && codec_writes == 2,
                      "guard restores disturbed physical reference once");
    require_condition(audio_set_volume(&audio, 26) == 0 && codec_writes == 2,
                      "logical change after guard does not rewrite codec");
    assert_published(26, "logical change after guard published");
    unlink(LE_MASTER_VOLUME_PATH); rmdir(LE_MASTER_VOLUME_DIR);
    require_condition(symlink("/tmp", LE_MASTER_VOLUME_DIR) == 0, "symlink runtime fixture");
    require_condition(audio_set_volume(&audio, 31) < 0 && audio.volume == 26,
                      "symlink runtime refuses publication");
    unlink(LE_MASTER_VOLUME_DIR);
    require_condition(audio_set_volume(&audio, 31) == 0,
                      "publication retries when runtime directory returns");
    assert_published(31, "retry publishes requested level");
    codec_fail = 1;
    require_condition(audio_set_volume(&audio, 41) < 0 && audio.volume == 31,
                      "reference becoming unavailable refuses callback before status poll");
    refresh_state(&audio);
    require_condition(audio_set_volume(&audio, 40) < 0 && audio.volume == 31,
                      "unavailable reference refuses logical success");
    assert_published(31, "unavailable reference preserves publication");
    codec_fail = 0;
    audio.reference_ready = 0;
    snprintf(audio.master.name, sizeof(audio.master.name), "Unknown Playback Volume");
    require_condition(audio_set_volume(&audio, 40) < 0 && codec_writes == 2,
                      "unknown control refuses percentage fallback");
    snprintf(audio.master.name, sizeof(audio.master.name), "PCM Playback Volume");
    audio.master.info.value.integer.max = 126;
    require_condition(audio_set_volume(&audio, 40) < 0 && codec_writes == 2,
                      "codec without raw unity refuses unsafe write");
    audio.master.info.value.integer.max = 151;
    require_condition(audio_set_volume(&audio, 40) == 0 && codec_writes == 2,
                      "known already-unity PCM needs no physical write");
    assert_published(40, "already-unity PCM publishes logical gain");
}

static int saved_volume_file(void)
{
    char text[8] = "";
    FILE *f = fopen(LE_VOLUME_SAVE_PATH, "r");
    int value = -1;
    if (!f) return -1;
    if (fgets(text, sizeof(text), f) && parse_level_text(text, &value) < 0) value = -2;
    fclose(f);
    return value;
}

/* Volume across reboots: settle delay, one write per ramp, no 0, not while an
 * AirPlay sender owns the level, flush on exit, and boot precedence. */
static void test_volume_survives_reboot(void)
{
    struct audio_hw audio;
    long long now;
    FILE *f;
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    audio.have_card_info = 1;
    unlink(LE_VOLUME_SAVE_PATH); unlink(LE_AIRPLAY_ACTIVE_PATH);
    unsetenv("LE_AUDIO_VOLUME");
    require_condition(audio_set_volume(&audio, 30) == 0 && audio.volume_save_at_ms > 0,
                      "a new level schedules a save");
    now = monotonic_millis();
    volume_save_poll(&audio, now, 0);
    require_condition(saved_volume_file() == -1, "level saved before it settled");
    require_condition(audio_set_volume(&audio, 35) == 0 && audio_set_volume(&audio, 40) == 0,
                      "ramp fixture");
    require_condition(audio.volume_save_at_ms >= now + LE_VOLUME_SAVE_DELAY_MS,
                      "each change restarts the settle delay");
    volume_save_poll(&audio, audio.volume_save_at_ms - 1, 0);
    require_condition(saved_volume_file() == -1, "ramp saved early");
    volume_save_poll(&audio, audio.volume_save_at_ms, 0);
    require_condition(saved_volume_file() == 40 && audio.volume_saved == 40 &&
                      audio.volume_save_at_ms == 0, "settled level was not saved once");
    /* Back at the saved level, or at 0: nothing to write. */
    require_condition(audio_set_volume(&audio, 45) == 0 && audio_set_volume(&audio, 40) == 0 &&
                      audio.volume_save_at_ms == 0, "returning to the saved level still schedules");
    require_condition(audio_set_volume(&audio, 0) == 0 && audio.volume_save_at_ms == 0,
                      "volume 0 schedules a save");
    volume_save_poll(&audio, monotonic_millis() + 60000, 1);
    require_condition(saved_volume_file() == 40, "volume 0 was saved");
    /* An AirPlay sender's level is not saved; the owner's is, afterwards. */
    require_condition(audio_set_volume(&audio, 80) == 0, "sender level fixture");
    f = fopen(LE_AIRPLAY_ACTIVE_PATH, "w"); require_condition(f != NULL, "active fixture"); fclose(f);
    now = audio.volume_save_at_ms;
    volume_save_poll(&audio, now, 0);
    require_condition(saved_volume_file() == 40 && audio.volume_save_at_ms == now + LE_VOLUME_SAVE_DELAY_MS,
                      "level saved during an AirPlay session");
    volume_save_poll(&audio, now, 1);
    require_condition(saved_volume_file() == 40, "exit saved an AirPlay sender level");
    unlink(LE_AIRPLAY_ACTIVE_PATH);
    require_condition(audio_set_volume(&audio, 55) == 0, "owner level fixture");
    /* Exit writes a pending level without waiting. */
    volume_save_poll(&audio, 0, 1);
    require_condition(saved_volume_file() == 55, "pending level lost at exit");
    /* Boot: runtime file gone, saved level outranks the web config's. */
    require_condition(setenv("LE_AUDIO_VOLUME", "70", 1) == 0, "config fixture");
    unlink(LE_MASTER_VOLUME_PATH);
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    audio.have_card_info = 1; audio.volume = 50;
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 55 && audio.volume_saved == 55,
                      "saved level not restored at boot");
    /* Restart: the runtime file still outranks both. */
    require_condition(audio_set_volume(&audio, 20) == 0, "runtime fixture");
    audio.volume = 50; audio.volume_saved = 0;
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 20 && audio.volume_saved == 55,
                      "runtime level lost to the saved one on restart");
    /* Malformed, zero or symlinked saves are ignored. */
    unlink(LE_MASTER_VOLUME_PATH);
    {
        static const char *const bad[] = { "0\n", "101\n", "abc\n", "", "5 5\n" };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            f = fopen(LE_VOLUME_SAVE_PATH, "w"); require_condition(f != NULL, "bad fixture");
            fputs(bad[k], f); fclose(f);
            memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
            audio.have_card_info = 1; audio.volume = 50;
            apply_persisted_levels(&audio);
            require_condition(audio.volume == 70 && audio.volume_saved == 0,
                              "malformed saved volume was used");
        }
    }
    unlink(LE_VOLUME_SAVE_PATH);
    require_condition(symlink(LE_MASTER_VOLUME_DIR "/elsewhere", LE_VOLUME_SAVE_PATH) == 0, "symlink fixture");
    f = fopen(LE_MASTER_VOLUME_DIR "/elsewhere", "w"); require_condition(f != NULL, "target fixture");
    fputs("33\n", f); fclose(f);
    audio.volume = 50; apply_persisted_levels(&audio);
    require_condition(audio.volume == 70, "symlinked saved volume was followed");
    unlink(LE_VOLUME_SAVE_PATH); unlink(LE_MASTER_VOLUME_DIR "/elsewhere");
    unlink(LE_MASTER_VOLUME_PATH); unsetenv("LE_AUDIO_VOLUME");
}

static void test_restart_precedence(void)
{
    struct audio_hw audio;
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    audio.have_card_info = 1;
    require_condition(setenv("LE_AUDIO_VOLUME", "50", 1) == 0, "persisted fixture");
    require_condition(audio_set_volume(&audio, 25) == 0, "runtime 25 fixture");
    audio.volume = 50;
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 25, "runtime 25 outranks persisted 50");
    assert_published(25, "persisted config did not overwrite runtime");
    unlink(LE_MASTER_VOLUME_PATH);
    audio.volume = 25;
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 50, "absent runtime uses persisted config");
    require_condition(access(LE_MASTER_VOLUME_PATH, F_OK) != 0,
                      "persisted fallback selected without premature publication");
    require_condition(audio_set_volume(&audio, audio.volume) == 0,
                      "publish fallback after restoration inspection");
    assert_published(50, "persisted fallback published");
    {
        int fd = open(LE_MASTER_VOLUME_PATH, O_WRONLY | O_TRUNC);
        require_condition(fd >= 0 && write(fd, "bad\n", 4) == 4,
                          "invalid runtime fixture");
        close(fd);
    }
    audio.volume = 42;
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 50, "invalid runtime uses persisted config");
    {
        int fd = open(LE_MASTER_VOLUME_PATH, O_RDONLY);
        char text[8] = {0};
        require_condition(fd >= 0 && read(fd, text, sizeof(text) - 1) == 4 &&
                          !strcmp(text, "bad\n"), "invalid runtime not prematurely overwritten");
        close(fd);
    }
    require_condition(audio_set_volume(&audio, audio.volume) == 0,
                      "publish fallback after invalid runtime inspection");
    assert_published(50, "invalid runtime replaced with persisted fallback");
    require_condition(setenv("LE_AUDIO_VOLUME", "invalid", 1) == 0, "invalid env fixture");
    unlink(LE_MASTER_VOLUME_PATH);
    audio.volume = 42;
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 42 && access(LE_MASTER_VOLUME_PATH, F_OK) != 0,
                      "invalid environment is not published");
    unsetenv("LE_AUDIO_VOLUME");
}

static void test_startup_retry_cadence(void)
{
    struct audio_hw audio;
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    unlink(LE_MASTER_VOLUME_PATH); rmdir(LE_MASTER_VOLUME_DIR);
    require_condition(symlink("/tmp", LE_MASTER_VOLUME_DIR) == 0, "blocked startup fixture");
    audio.volume = 39; audio.volume_publish_pending = 1;
    retry_startup_volume(&audio, 1000);
    require_condition(audio.volume_publish_pending, "startup failure remains pending");
    require_condition(unlink(LE_MASTER_VOLUME_DIR) == 0, "unblock startup runtime");
    retry_startup_volume(&audio, 1100);
    require_condition(audio.volume_publish_pending && access(LE_MASTER_VOLUME_PATH, F_OK) != 0,
                      "retry does not spin before bounded interval");
    audio.airplay_restore_pending = 1;
    retry_startup_volume(&audio, 1250);
    require_condition(audio.volume_publish_pending, "pending AirPlay restore wins retry order");
    audio.airplay_restore_pending = 0;
    retry_startup_volume(&audio, 1250);
    require_condition(!audio.volume_publish_pending, "retry recovers after runtime returns");
    assert_published(39, "retry publishes startup selection");
}

struct marker_fixture { char label[96], identity[96]; };
static struct marker_fixture markers[24];
static size_t marker_count;

/* Keep the existing ordering cases, but transmit real live marker identities. */
static void activate_marker(const char *label)
{
    struct stat st;
    struct timespec delay = {0, 2000000};
    int fd, n;
    require_condition(marker_count < sizeof(markers) / sizeof(markers[0]), "marker fixture capacity");
    require_condition(unlink(LE_AIRPLAY_ACTIVE_PATH) == 0 || errno == ENOENT,
                      "remove prior marker");
    nanosleep(&delay, NULL);
    fd = open(LE_AIRPLAY_ACTIVE_PATH, O_WRONLY | O_CREAT | O_EXCL, 0600);
    require_condition(fd >= 0 && fstat(fd, &st) == 0, "create regular marker");
    close(fd);
    snprintf(markers[marker_count].label, sizeof(markers[marker_count].label), "%s", label);
    n = snprintf(markers[marker_count].identity, sizeof(markers[marker_count].identity),
                 "%llu:%llu:%lld:%ld", (unsigned long long)st.st_dev,
                 (unsigned long long)st.st_ino, (long long)st.st_ctim.tv_sec,
                 st.st_ctim.tv_nsec);
    require_condition(n > 0 && n < (int)sizeof(markers[marker_count].identity),
                      "canonical marker identity");
    marker_count++;
}

static void mock_audiod_ipc(struct audio_hw *audio, const char *request,
                            char *response, size_t size)
{
    int pair[2];
    char wire[256], translated[384];
    const char *session = strstr(request, "\"session\":\"");
    size_t i;
    ssize_t n;
    /* Replace only the session field; callback IDs remain independent. */
    if (session) {
        const char *value = session + strlen("\"session\":\"");
        const char *end = strchr(value, '"');
        require_condition(end != NULL, "session field terminator");
        for (i = 0; i < marker_count; i++) {
            if (strlen(markers[i].label) == (size_t)(end - value) &&
                !strncmp(value, markers[i].label, (size_t)(end - value))) {
                int written = snprintf(translated, sizeof(translated), "%.*s%s%s",
                                       (int)(value - request), request,
                                       markers[i].identity, end);
                require_condition(written > 0 && written < (int)sizeof(translated),
                                  "translated IPC request fits");
                request = translated;
                break;
            }
        }
    }
    require_condition(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "IPC socketpair");
    require_condition(write(pair[0], request, strlen(request)) == (ssize_t)strlen(request),
                      "IPC request write");
    n = read(pair[1], wire, sizeof(wire) - 1);
    require_condition(n > 0, "IPC request read");
    wire[n] = '\0';
    n = handle_request(audio, wire, response, size);
    require_condition(n > 0 && write(pair[1], response, (size_t)n) == n,
                      "IPC response write");
    n = read(pair[0], response, size - 1);
    require_condition(n > 0, "IPC response read");
    response[n] = '\0';
    close(pair[0]); close(pair[1]);
}

static void test_physical_reference_range(void)
{
    require_condition(speaker_value_for_percent(0, 151, 100) == 127,
                      "codec reference is raw 0 dB, never boosted maximum");
    require_condition(speaker_value_for_percent(0, 126, 100) < 0,
                      "codec lacking unity must not claim an available reference");
}

static void test_logical_restart_input(void)
{
    struct audio_hw audio;
    char victim[] = "/tmp/libreecho-audiod-review-volume-victim";
    int fd;
    unlink(LE_MASTER_VOLUME_PATH); unlink(victim);
    fd = open(LE_MASTER_VOLUME_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require_condition(fd >= 0 && write(fd, "25\n", 3) == 3, "restart file fixture");
    close(fd);
    memset(&audio, 0, sizeof(audio)); audio.volume = 50;
    require_condition(audio_load_logical_volume(&audio) == 0 && audio.volume == 25,
                      "restart recovers logical volume");
    unlink(LE_MASTER_VOLUME_PATH);
    fd = open(victim, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require_condition(fd >= 0 && write(fd, "0\n", 2) == 2, "symlink target fixture");
    close(fd);
    require_condition(symlink(victim, LE_MASTER_VOLUME_PATH) == 0, "symlink fixture");
    audio.volume = 50;
    require_condition(audio_load_logical_volume(&audio) < 0 && audio.volume == 50,
                      "restart refuses symlink input");
    unlink(LE_MASTER_VOLUME_PATH); unlink(victim);
    require_condition(mkfifo(LE_MASTER_VOLUME_PATH, 0600) == 0, "FIFO fixture");
    require_condition(audio_load_logical_volume(&audio) < 0 && audio.volume == 50,
                      "restart does not block on FIFO");
    unlink(LE_MASTER_VOLUME_PATH);
}

static void test_logical_master_status(void)
{
    struct audio_hw audio;
    char response[1024], request[] = "{\"v\":1,\"id\":1,\"cmd\":\"status\"}";
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    require_condition(audio_set_volume(&audio, 25) == 0, "set logical level");
    assert_published(25, "published pre-DSP logical level");
    require_condition(codec_raw == 127 && codec_writes == 1,
                      "codec stays at raw physical reference");
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"volume\":25") != NULL,
                      "status uses logical master without codec readback");
    audio.have_card_info = 1;
    snprintf(audio.pcm_path, sizeof(audio.pcm_path), "%s", LE_MASTER_VOLUME_PATH);
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"output_available\":true") != NULL,
                      "known PCM reference and present output report available");
    codec_fail = 1;
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"volume\":25") &&
                      strstr(response, "\"output_available\":false"),
                      "missing physical reference reports unavailable, not fabricated level");
    codec_fail = 0;
    unlink(LE_MASTER_VOLUME_PATH);
}

/* Drive real audiod request parsing with a host-only amixer recorder. */
static void test_airplay_restore(void)
{
    struct audio_hw audio;
    char request[256], response[1024];
    FILE *file;
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    audio.volume = 42;
    audio.requested_volume = 42;
#define REQUEST(text) do { \
    snprintf(request, sizeof(request), "{\"v\":1,\"id\":1,\"cmd\":%s}", text); \
    mock_audiod_ipc(&audio, request, response, sizeof(response)); \
    require_condition(strstr(response, "\"ok\":true") != NULL, text); \
} while (0)
#define REJECT(text) do { \
    snprintf(request, sizeof(request), "{\"v\":1,\"id\":1,\"cmd\":%s}", text); \
    mock_audiod_ipc(&audio, request, response, sizeof(response)); \
    require_condition(strstr(response, "\"ok\":false") != NULL, text); \
} while (0)
    activate_marker("1:1:1:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:1:1:1\",\"callback\":\"1:1:1:1\",\"volume\":0}");
    require_condition(audio.volume == 0, "sender mute");
    assert_published(0, "sender mute published zero software gain");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:1:1:1\"}");
    require_condition(audio.volume == 42, "stop restores pre-playback master");
    assert_published(42, "stop publishes pre-playback master");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:1:1:1\",\"callback\":\"1:2:1:2\",\"volume\":0}");
    require_condition(audio.volume == 42, "ended marker cannot be reacknowledged");
    activate_marker("1:2:2:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:2:2:1\",\"callback\":\"1:2:2:1\",\"volume\":0}");
    REQUEST("\"set_volume\",\"args\":{\"volume\":25}");
    assert_published(25, "button override publishes 25");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:2:2:1\",\"callback\":\"1:3:2:2\",\"volume\":70}");
    assert_published(70, "new sender callback changes playback without rebasing button baseline");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:2:2:1\"}");
    require_condition(audio.volume == 25, "latest local choice survives later sender callback");
    assert_published(25, "stop retains button override in software gain");
    activate_marker("1:4:3:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:4:3:1\",\"callback\":\"1:4:3:1\",\"volume\":10}");
    activate_marker("1:5:4:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:5:4:1\",\"callback\":\"1:5:4:1\",\"volume\":60}");
    assert_published(60, "replacement sender publishes 60");
    file = fopen(LE_AIRPLAY_MASTER_ACK_PATH, "w");
    require_condition(file != NULL && fclose(file) == 0, "replacement ack fixture");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:4:3:1\"}");
    require_condition(audio.volume == 60 && access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) == 0,
                      "old session cannot end or revoke replacement");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:5:4:1\"}");
    require_condition(access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0,
                      "replacement end revokes its acknowledgment");
    require_condition(audio.volume == 25, "replacement restores baseline");
    assert_published(25, "replacement stop publishes baseline");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:5:4:1\"}");
    require_condition(audio.volume == 25, "duplicate end is harmless");
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":1,\"cmd\":\"airplay_volume\",\"args\":{\"session\":\"bad/one\",\"volume\":80}}");
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"ok\":false") && audio.volume == 25,
                      "invalid session rejected without mixer write");
    /* The first response is deliberately discarded by the caller: audiod
     * already applied it, so a retry cannot undo a later local choice. */
    activate_marker("1:6:5:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:6:5:1\",\"callback\":\"1:6:5:1\",\"volume\":0}");
    REQUEST("\"set_volume\",\"args\":{\"volume\":31}");
    assert_published(31, "mute followed by local button publishes 31");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:6:5:1\",\"callback\":\"1:6:5:1\",\"volume\":0}");
    require_condition(audio.volume == 31, "lost response retry preserves button");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:6:5:1\",\"callback\":\"1:7:5:3\",\"volume\":65}");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:6:5:1\",\"callback\":\"1:6:5:1\",\"volume\":0}");
    require_condition(audio.volume == 65, "old retry cannot supersede new callback");
    assert_published(65, "new sender callback publishes 65");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:6:5:1\"}");
    require_condition(audio.volume == 31, "stop after unknown response restores local choice");
    assert_published(31, "stop after lost reply publishes 31");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:6:5:1\",\"callback\":\"1:8:5:4\",\"volume\":0}");
    require_condition(audio.volume == 31, "late delivery after stop cannot remute");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:9:6:1\"}");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:9:6:1\",\"callback\":\"1:9:6:1\",\"volume\":0}");
    require_condition(audio.volume == 31, "end before first delivery tombstones session");
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":1,\"cmd\":\"airplay_volume\",\"args\":{\"session\":\"badcallback\",\"callback\":\"1:2:3:1000000000\",\"volume\":0}}");
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"ok\":false") && audio.volume == 31,
                      "out-of-range callback timestamp rejected");
    /* No request was delivered for this callback before this first retry. */
    activate_marker("1:10:7:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:10:7:1\",\"callback\":\"1:10:7:1\",\"volume\":18}");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:10:7:1\",\"callback\":\"1:10:7:1\",\"volume\":18}");
    require_condition(audio.volume == 18, "undelivered first write applies exactly once");
    assert_published(18, "sender retry leaves exact 18 published");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:10:7:1\"}");
    /* A ends, B starts and ends: neither a late A write nor an A end may
     * resurrect the old session or invalidate B's tombstone. */
    activate_marker("1:11:8:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:11:8:1\",\"callback\":\"1:11:8:2\",\"volume\":0}");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:11:8:1\"}");
    activate_marker("1:12:9:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:12:9:1\",\"callback\":\"1:12:9:2\",\"volume\":60}");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:12:9:1\"}");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:11:8:1\"}");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:11:8:1\",\"callback\":\"1:11:8:3\",\"volume\":0}");
    require_condition(audio.volume == 31, "A cannot remute after B ends");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:12:9:1\",\"callback\":\"1:12:9:3\",\"volume\":0}");
    require_condition(audio.volume == 31, "B remains ended after late A end");
    /* A delayed callback must not displace an active newer session. */
    activate_marker("1:13:10:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:13:10:1\",\"callback\":\"1:13:10:2\",\"volume\":64}");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:11:8:1\",\"callback\":\"1:11:8:4\",\"volume\":0}");
    require_condition(audio.volume == 64, "delayed A cannot replace active C");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:13:10:1\"}");
    require_condition(audio.volume == 31, "newer C restores local baseline");
    /* Unknown write result: end arrives before the first volume is delivered.
     * Even after another end advances the watermark, the late write is stale. */
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:14:11:1\"}");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:15:12:1\"}");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:14:11:1\",\"callback\":\"1:14:11:2\",\"volume\":0}");
    require_condition(audio.volume == 31, "unknown end then late volume stays stale");
    activate_marker("1:16:13:1");
    REQUEST("\"airplay_volume\",\"args\":{\"session\":\"1:16:13:1\",\"callback\":\"1:16:13:2\",\"volume\":76}");
    require_condition(audio.volume == 76, "newer session after unknown end still works");
    REJECT("\"airplay_volume\",\"args\":{\"session\":\"1:17:12:1\",\"callback\":\"1:17:12:2\",\"volume\":0}");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:17:13:1\"}");
    require_condition(audio.volume == 76, "clock rollback and equal-time collision fail closed");
    REQUEST("\"airplay_end\",\"args\":{\"session\":\"1:16:13:1\"}");
    require_condition(audio.volume == 31, "newer session restores local choice");
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":1,\"cmd\":\"airplay_end\",\"args\":{\"session\":\"1:99:014:1\"}}");
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"ok\":false") && audio.volume == 31,
                      "noncanonical session rejected without state change");
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":1,\"cmd\":\"airplay_end\",\"args\":{\"session\":\"1:99:9223372036854775808:1\"}}");
    mock_audiod_ipc(&audio, request, response, sizeof(response));
    require_condition(strstr(response, "\"ok\":false") && audio.volume == 31,
                      "overflowed session timestamp rejected");
#undef REQUEST
    require_condition(codec_writes == 1 && codec_raw == 127,
                      "AirPlay callbacks never rewrite physical reference");
}

static void test_airplay_restart_recovery(void)
{
    struct audio_hw audio, restarted, fresh;
    char request[256], response[1024];
    FILE *file;
    int controller;
    char controller_path[128];
    const char *sender = "\"airplay_volume\",\"args\":{\"session\":\"1:22:100:1\",\"callback\":\"1:23:100:2\",\"volume\":0}";
    char dir[] = "/tmp/libreecho-restart-XXXXXX";
    require_condition(mkdtemp(dir) != NULL, "restart fixture");
    unlink(LE_AIRPLAY_RESTORE_PATH);
    activate_marker("1:22:100:1");
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    audio.volume = audio.requested_volume = 42;
#define RESTART_REQUEST(a, text) do { \
    snprintf(request, sizeof(request), "{\"v\":1,\"id\":1,\"cmd\":%s}", text); \
    mock_audiod_ipc(a, request, response, sizeof(response)); \
    require_condition(strstr(response, "\"ok\":true") != NULL, text); \
} while (0)
#define RESTART_REJECT(a, text) do { \
    snprintf(request, sizeof(request), "{\"v\":1,\"id\":1,\"cmd\":%s}", text); \
    mock_audiod_ipc(a, request, response, sizeof(response)); \
    require_condition(strstr(response, "\"ok\":false") != NULL, text); \
} while (0)
    RESTART_REQUEST(&audio, sender);
    require_condition(audio.volume == 0, "sender muted mixer");
    memset(&restarted, 0, sizeof(restarted)); fixture_restart_codec(&restarted);
    restarted.volume = restarted.requested_volume = 42;
    restarted.have_card_info = 1;
    require_condition(setenv("LE_AUDIO_VOLUME", "50", 1) == 0, "stale restart config");
    apply_persisted_levels(&restarted);
    assert_published(0, "active sender runtime outranks stale config");
    airplay_restore_load(&restarted);
    require_condition(restarted.volume == 0 && restarted.airplay_baseline == 42,
                      "active restart recovers sender and original local baseline");
    assert_published(0, "active restart retains sender mute publication");
    /* SIGKILL leaves the bridge and its marker alive, but kills the controller socket. */
    snprintf(restarted.airplay_controller_socket, sizeof(restarted.airplay_controller_socket),
             "%s/controller.sock", dir);
    file = fopen(LE_AIRPLAY_MASTER_ACK_PATH, "w");
    require_condition(file != NULL && fclose(file) == 0, "orphan ack fixture");
    airplay_restore_poll(&restarted);
    require_condition(access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0 &&
                      restarted.airplay_session[0],
                      "orphan sender media gated while controller loss is checked");
    restarted.airplay_controller_missing_since_ms = monotonic_millis() - 1001;
    airplay_restore_poll(&restarted);
    require_condition(restarted.volume == 42 && !restarted.airplay_session[0],
                      "sustained controller death restores alarms");
    assert_published(42, "controller death publishes baseline");
    /* A controller restarted against the orphan marker must not get a success
     * response or publish a fresh master acknowledgment after restoration. */
    RESTART_REJECT(&restarted, sender);
    require_condition(restarted.volume == 42 && access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0,
                      "orphan callback refused without republishing acknowledgment");
    memset(&fresh, 0, sizeof(fresh)); fixture_restart_codec(&fresh);
    fresh.volume = fresh.requested_volume = 42;
    airplay_restore_load(&fresh);
    RESTART_REJECT(&fresh, sender);
    require_condition(fresh.volume == 42 && access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0,
                      "orphan callback after audiod restart refused with marker present");
    /* Controller dies without an end; audiod's own clock must restore. */
    unlink(LE_AIRPLAY_ACTIVE_PATH);
    airplay_restore_poll(&restarted);
    require_condition(restarted.volume == 42 && !restarted.airplay_session[0],
                      "restart plus controller death restores baseline");
    airplay_restore_poll(&audio);
    require_condition(audio.volume == 42 && !audio.airplay_session[0], "controller death restores baseline");
    /* The ended watermark survives restart even without a live marker. */
    memset(&restarted, 0, sizeof(restarted)); fixture_restart_codec(&restarted);
    restarted.volume = restarted.requested_volume = 42;
    airplay_restore_load(&restarted);
    RESTART_REJECT(&restarted, sender);
    require_condition(restarted.volume == 42 && restarted.airplay_newest_ended &&
                      !restarted.airplay_session[0],
                      "late write after audiod restart cannot recreate active snapshot");
    /* Restart while the original callback is acknowledged; local choice wins. */
    snprintf(controller_path, sizeof(controller_path), "%s/controller.sock", dir);
    controller = le_adapter_listen(controller_path);
    require_condition(controller >= 0, "live controller fixture");
    activate_marker("1:24:101:1");
    memset(&fresh, 0, sizeof(fresh)); fixture_restart_codec(&fresh);
    fresh.volume = fresh.requested_volume = 42;
    RESTART_REJECT(&fresh, sender);
    require_condition(fresh.volume == 42, "old callback refused with different live marker");
    RESTART_REQUEST(&audio, "\"airplay_volume\",\"args\":{\"session\":\"1:24:101:1\",\"callback\":\"1:25:101:2\",\"volume\":0}");
    RESTART_REQUEST(&audio, "\"set_volume\",\"args\":{\"volume\":27}");
    memset(&restarted, 0, sizeof(restarted)); fixture_restart_codec(&restarted);
    restarted.volume = restarted.requested_volume = 0;
    snprintf(restarted.airplay_controller_socket, sizeof(restarted.airplay_controller_socket),
             "%s", controller_path);
    airplay_restore_load(&restarted);
    require_condition(restarted.airplay_baseline == 27 && restarted.airplay_session[0] &&
                      restarted.volume == 27, "restart retains local override");
    assert_published(27, "restart retains exact local override publication");
    RESTART_REQUEST(&restarted, "\"airplay_volume\",\"args\":{\"session\":\"1:24:101:1\",\"callback\":\"1:25:101:2\",\"volume\":0}");
    require_condition(restarted.volume == 27, "acknowledged callback not replayed");
    airplay_restore_poll(&restarted);
    require_condition(restarted.airplay_session[0], "live controller does not end session");
    /* A busy controller fills its accept queue (EAGAIN). That is not loss:
     * neither the session nor the media acknowledgment may be revoked. */
    {
        struct sockaddr_un busy_address;
        int queued[64], queued_count = 0, saturated = 0;
        memset(&busy_address, 0, sizeof(busy_address));
        busy_address.sun_family = AF_UNIX;
        require_condition(strlen(controller_path) < sizeof(busy_address.sun_path), "short controller path");
        memcpy(busy_address.sun_path, controller_path, strlen(controller_path) + 1);
        while (queued_count < 64) {
            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
            require_condition(fd >= 0, "backlog fixture socket");
            if (connect(fd, (struct sockaddr *)&busy_address, sizeof(busy_address)) < 0) {
                saturated = errno == EAGAIN || errno == EWOULDBLOCK;
                close(fd);
                break;
            }
            queued[queued_count++] = fd;
        }
        require_condition(saturated, "controller accept queue saturated");
        file = fopen(LE_AIRPLAY_MASTER_ACK_PATH, "w");
        require_condition(file != NULL && fclose(file) == 0, "busy ack fixture");
        restarted.airplay_controller_missing_since_ms = 0;
        airplay_restore_poll(&restarted);
        require_condition(restarted.airplay_session[0] &&
                          restarted.airplay_controller_missing_since_ms == 0 &&
                          access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) == 0,
                          "busy controller keeps AirPlay session and media admission");
        while (queued_count > 0) close(queued[--queued_count]);
        {
            int drained, flags = fcntl(controller, F_GETFL, 0);
            require_condition(flags >= 0 && fcntl(controller, F_SETFL, flags | O_NONBLOCK) == 0,
                              "nonblocking drain");
            while ((drained = accept(controller, NULL, NULL)) >= 0) close(drained);
            require_condition(fcntl(controller, F_SETFL, flags) == 0, "restore listener flags");
        }
    }
    /* A single failed controller connect can coincide with a live callback.
     * It must not permanently tombstone this still-active marker. */
    file = fopen(LE_AIRPLAY_MASTER_ACK_PATH, "w");
    require_condition(file != NULL && fclose(file) == 0, "transient ack fixture");
    close(controller); unlink(controller_path);
    airplay_restore_poll(&restarted);
    require_condition(restarted.airplay_session[0] && restarted.volume == 27,
                      "transient controller failure must not end live AirPlay");
    controller = le_adapter_listen(controller_path);
    require_condition(controller >= 0, "controller reconnect fixture");
    airplay_restore_poll(&restarted);
    require_condition(restarted.airplay_session[0], "controller reconnect retains session");
    close(controller); unlink(controller_path);
    airplay_restore_poll(&restarted);
    require_condition(restarted.airplay_session[0] &&
                      access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0,
                      "repeated controller loss stays gated during grace");
    restarted.airplay_controller_missing_since_ms = monotonic_millis() - 1001;
    airplay_restore_poll(&restarted);
    require_condition(restarted.volume == 27 && !restarted.airplay_session[0],
                      "sustained controller death preserves latest button with orphan marker");
    memset(&fresh, 0, sizeof(fresh)); fixture_restart_codec(&fresh);
    fresh.volume = fresh.requested_volume = 27;
    airplay_restore_load(&fresh);
    RESTART_REJECT(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:24:101:1\",\"callback\":\"1:26:101:3\",\"volume\":0}");
    require_condition(fresh.volume == 27, "ended restart rejects late callback with marker present");
    activate_marker("1:27:102:1");
    RESTART_REQUEST(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:27:102:1\",\"callback\":\"1:27:102:2\",\"volume\":60}");
    require_condition(fresh.volume == 60, "newer marker works after persisted end");
    file = fopen(LE_AIRPLAY_MASTER_ACK_PATH, "w");
    require_condition(file != NULL && fclose(file) == 0, "live acknowledgment fixture");
    RESTART_REQUEST(&fresh, "\"airplay_end\",\"args\":{\"session\":\"1:27:102:1\"}");
    require_condition(access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0,
                      "explicit end revokes acknowledgment while marker remains live");
    memset(&fresh, 0, sizeof(fresh)); fixture_restart_codec(&fresh);
    fresh.volume = fresh.requested_volume = 27;
    airplay_restore_load(&fresh);
    RESTART_REJECT(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:27:102:1\",\"callback\":\"1:28:102:3\",\"volume\":0}");
    require_condition(fresh.volume == 27 && fresh.airplay_newest_ended,
                      "explicit end survives restart with marker present");
    activate_marker("1:29:103:1");
    RESTART_REQUEST(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:29:103:1\",\"callback\":\"1:29:103:2\",\"volume\":55}");
    require_condition(fresh.volume == 55, "newer session works after explicit end restart");
    RESTART_REQUEST(&fresh, "\"airplay_end\",\"args\":{\"session\":\"1:29:103:1\"}");
    unlink(LE_AIRPLAY_ACTIVE_PATH);
    airplay_restore_poll(&restarted);
    require_condition(restarted.volume == 27, "restart stop restores local override");
    RESTART_REQUEST(&restarted, "\"airplay_end\",\"args\":{\"session\":\"1:24:101:1\"}");
    /* A failed mixer restore must retain both the end and its baseline
     * through another restart; no callback can replace pending restoration. */
    activate_marker("1:30:104:1");
    RESTART_REQUEST(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:30:104:1\",\"callback\":\"1:30:104:2\",\"volume\":0}");
    file = fopen(LE_AIRPLAY_MASTER_ACK_PATH, "w");
    require_condition(file != NULL && fclose(file) == 0, "pending acknowledgment fixture");
    codec_fail = 1; fresh.reference_ready = 0;
    RESTART_REJECT(&fresh, "\"airplay_end\",\"args\":{\"session\":\"1:30:104:1\"}");
    require_condition(fresh.airplay_restore_pending &&
                      access(LE_AIRPLAY_MASTER_ACK_PATH, F_OK) != 0,
                      "pending restoration revokes media acknowledgment");
    memset(&fresh, 0, sizeof(fresh)); fixture_restart_codec(&fresh);
    fresh.volume = fresh.requested_volume = 0;
    fresh.have_card_info = 1;
    apply_persisted_levels(&fresh);
    assert_published(0, "pending sender runtime outranks stale config");
    airplay_restore_load(&fresh);
    require_condition(fresh.airplay_restore_pending && fresh.airplay_baseline == 27,
                      "pending baseline survives restart during mixer outage");
    assert_published(0, "pending restore has not fabricated 27 publication");
    RESTART_REJECT(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:30:104:1\",\"callback\":\"1:31:104:3\",\"volume\":0}");
    activate_marker("1:33:105:1");
    RESTART_REJECT(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:33:105:1\",\"callback\":\"1:33:105:2\",\"volume\":50}");
    RESTART_REJECT(&fresh, "\"set_volume\",\"args\":{\"volume\":12}");
    require_condition(fresh.airplay_restore_pending && fresh.airplay_baseline == 27,
                      "pending restoration cannot lose its baseline");
    codec_fail = 0;
    airplay_restore_poll(&fresh);
    require_condition(fresh.volume == 27 && !fresh.airplay_restore_pending,
                      "pending restoration completes when mixer returns");
    assert_published(27, "pending restore publishes exact baseline");
    RESTART_REJECT(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:30:104:1\",\"callback\":\"1:32:104:4\",\"volume\":0}");
    RESTART_REQUEST(&fresh, "\"airplay_volume\",\"args\":{\"session\":\"1:33:105:1\",\"callback\":\"1:33:105:2\",\"volume\":50}");
    RESTART_REQUEST(&fresh, "\"airplay_end\",\"args\":{\"session\":\"1:33:105:1\"}");
    unlink(LE_AIRPLAY_ACTIVE_PATH);
    /* Even a matching stat identity of a directory is not a live marker. */
    require_condition(mkdir(LE_AIRPLAY_ACTIVE_PATH, 0700) == 0,
                      "nonregular marker fixture");
    {
        struct stat directory;
        require_condition(stat(LE_AIRPLAY_ACTIVE_PATH, &directory) == 0,
                          "nonregular marker identity");
        snprintf(request, sizeof(request),
                 "{\"v\":1,\"id\":1,\"cmd\":\"airplay_volume\",\"args\":{\"session\":\"%llu:%llu:%lld:%ld\",\"callback\":\"1:30:200:1\",\"volume\":0}}",
                 (unsigned long long)directory.st_dev, (unsigned long long)directory.st_ino,
                 (long long)directory.st_ctim.tv_sec, directory.st_ctim.tv_nsec);
        memset(&fresh, 0, sizeof(fresh)); fixture_restart_codec(&fresh);
        fresh.volume = fresh.requested_volume = 27;
        mock_audiod_ipc(&fresh, request, response, sizeof(response));
        require_condition(strstr(response, "\"ok\":false") && fresh.volume == 27,
                          "directory cannot authorize callback");
    }
    require_condition(rmdir(LE_AIRPLAY_ACTIVE_PATH) == 0, "remove nonregular marker");
    /* Corrupt state must never become a guessed baseline or arbitrary write. */
    file = fopen(LE_AIRPLAY_RESTORE_PATH, "w");
    require_condition(file != NULL, "bad snapshot fixture");
    fputs("1 999:999:999:999 999:999:999:999 200 0\n", file);
    require_condition(fclose(file) == 0, "bad snapshot written");
    memset(&restarted, 0, sizeof(restarted)); fixture_restart_codec(&restarted);
    restarted.volume = restarted.requested_volume = 42;
    airplay_restore_load(&restarted);
    require_condition(!restarted.airplay_session[0] && restarted.volume == 42,
                      "malformed snapshot cannot change mixer");
    unlink(LE_AIRPLAY_ACTIVE_PATH); unlink(LE_AIRPLAY_RESTORE_PATH);
    rmdir(dir);
    unsetenv("LE_AUDIO_VOLUME");
#undef RESTART_REQUEST
}

static void test_pending_restore_beats_stale_config(void)
{
    struct audio_hw audio;
    memset(&audio, 0, sizeof(audio)); fixture_codec(&audio);
    audio.have_card_info = 1;
    audio.volume = 42;
    unlink(LE_MASTER_VOLUME_PATH);
    require_condition(setenv("LE_AUDIO_VOLUME", "50", 1) == 0, "pending stale config");
    require_condition(airplay_ended_save("1:40:200:1", 27, 1) == 0,
                      "pending snapshot fixture");
    apply_persisted_levels(&audio);
    require_condition(audio.volume == 50 && access(LE_MASTER_VOLUME_PATH, F_OK) != 0,
                      "stale env selected but not published before pending snapshot");
    audio.volume_publish_pending = 1;
    airplay_restore_load(&audio);
    require_condition(!audio.airplay_restore_pending && audio.volume == 27,
                      "pending restoration outranks absent runtime and stale env");
    assert_published(27, "pending restoration publishes baseline first");
    unsetenv("LE_AUDIO_VOLUME");
    unlink(LE_AIRPLAY_RESTORE_PATH);
}

static int read_small(const char *path, char *text, size_t size)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;
    if (fd < 0) return -1;
    n = read(fd, text, size - 1);
    close(fd);
    if (n < 0) return -1;
    text[n] = '\0';
    return (int)n;
}

/* Separate reply volume (#409): persisted owner level drives reply.volume. */
static void test_reply_volume(void)
{
    struct audio_hw audio;
    struct stat st;
    char response[1024], text[16];
    int level = -1;

    unlink(LE_REPLY_VOLUME_PATH); unlink(LE_REPLY_VOLUME_RUNTIME_PATH);
    require_condition(reply_volume_load(&level) < 0, "missing choice means replies follow the master");
    require_condition(reply_volume_publish(0, 0) == 0 && access(LE_REPLY_VOLUME_RUNTIME_PATH, F_OK) != 0,
                      "following publishes no reply.volume");
    memset(&audio, 0, sizeof(audio)); audio.volume = 40; audio.notification_volume = 40;
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"reply_volume\":40,\"reply_volume_custom\":false") != NULL,
                      "status reports the master as the reply level while following");

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_reply_volume\",\"args\":{\"volume\":72}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.reply_volume_custom == 1 &&
                      audio.reply_volume == 72, "reply level set");
    require_condition(read_small(LE_REPLY_VOLUME_RUNTIME_PATH, text, sizeof(text)) == 3 && !strcmp(text, "72\n"),
                      "reply.volume published for the engine");
    require_condition(stat(LE_REPLY_VOLUME_PATH, &st) == 0 && (st.st_mode & 0777) == 0600, "reply level persisted 0600");
    require_condition(reply_volume_load(&level) == 0 && level == 72, "persisted level survives a restart");
    require_condition(audio.volume == 40, "the master volume is untouched");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"reply_volume\":72,\"reply_volume_custom\":true") != NULL &&
                      strstr(response, "\"notification_volume\":72") != NULL && strstr(response, "\"volume\":40") != NULL,
                      "status reports the separate level");

    /* A reboot clears /run; the poll re-publishes, and fixes stale content. */
    unlink(LE_REPLY_VOLUME_RUNTIME_PATH);
    audio.last_reply_check_ms = 0;
    reply_volume_reconcile(&audio, 1000);
    require_condition(read_small(LE_REPLY_VOLUME_RUNTIME_PATH, text, sizeof(text)) == 3 && !strcmp(text, "72\n"),
                      "missing reply.volume re-published");
    { int fd = open(LE_REPLY_VOLUME_RUNTIME_PATH, O_WRONLY | O_TRUNC); require_condition(fd >= 0 && write(fd, "9\n", 2) == 2, "stale write"); close(fd); }
    reply_volume_reconcile(&audio, 1000 + VOLUME_GUARD_POLL_MS);
    require_condition(read_small(LE_REPLY_VOLUME_RUNTIME_PATH, text, sizeof(text)) == 3 && !strcmp(text, "72\n"),
                      "stale reply.volume corrected");

    {
        static const char *const bad[] = {
            "{\"v\":1,\"id\":1,\"cmd\":\"set_reply_volume\",\"args\":{\"volume\":101}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_reply_volume\",\"args\":{\"volume\":-1}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_reply_volume\",\"args\":{}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_reply_volume\",\"args\":{\"custom\":true}}"
        };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            mock_audiod_ipc(&audio, bad[k], response, sizeof(response));
            require_condition(strstr(response, "\"ok\":false") != NULL && audio.reply_volume == 72 &&
                              audio.reply_volume_custom == 1, "invalid reply level rejected without change");
        }
    }

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_reply_volume\",\"args\":{\"custom\":false}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.reply_volume_custom == 0,
                      "replies return to the master");
    require_condition(access(LE_REPLY_VOLUME_RUNTIME_PATH, F_OK) != 0 && access(LE_REPLY_VOLUME_PATH, F_OK) != 0,
                      "following removes reply.volume and the persisted choice");
    { int fd = open(LE_REPLY_VOLUME_RUNTIME_PATH, O_WRONLY | O_CREAT, 0640); require_condition(fd >= 0 && write(fd, "50\n", 3) == 3, "stray write"); close(fd); }
    reply_volume_reconcile(&audio, 1000 + 2 * VOLUME_GUARD_POLL_MS);
    require_condition(access(LE_REPLY_VOLUME_RUNTIME_PATH, F_OK) != 0, "a stray reply.volume is removed while following");

    /* Persisted content is validated strictly at startup. */
    {
        static const char *const bad[] = { "abc\n", "101\n", "-1\n", "7x\n", "\n", " 5\n" };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            int fd = open(LE_REPLY_VOLUME_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            require_condition(fd >= 0 && write(fd, bad[k], strlen(bad[k])) == (ssize_t)strlen(bad[k]), "bad write");
            close(fd);
            require_condition(reply_volume_load(&level) < 0, "malformed persisted reply level means follow");
        }
    }
    unlink(LE_REPLY_VOLUME_PATH); unlink(LE_REPLY_VOLUME_RUNTIME_PATH);
}

/* Residual media duck level: persisted owner percent drives duck.volume. */
static void test_duck_percent(void)
{
    struct audio_hw audio;
    struct stat st;
    char response[1024], text[16];
    int level = -1;

    unlink(LE_DUCK_PERCENT_PATH); unlink(LE_DUCK_PERCENT_RUNTIME_PATH);
    require_condition(duck_percent_load(&level) < 0, "missing choice means the engine default");
    require_condition(duck_percent_publish(0, 0) == 0 && access(LE_DUCK_PERCENT_RUNTIME_PATH, F_OK) != 0,
                      "default publishes no duck.volume");
    memset(&audio, 0, sizeof(audio)); audio.volume = 40; audio.notification_volume = 40;
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"duck_percent\":25,\"duck_percent_custom\":false") != NULL,
                      "status reports the engine default while following");

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_duck_percent\",\"args\":{\"percent\":7}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.duck_percent_custom == 1 &&
                      audio.duck_percent == 7, "duck percent set");
    require_condition(read_small(LE_DUCK_PERCENT_RUNTIME_PATH, text, sizeof(text)) == 2 && !strcmp(text, "7\n"),
                      "duck.volume published for the engine");
    require_condition(stat(LE_DUCK_PERCENT_PATH, &st) == 0 && (st.st_mode & 0777) == 0600,
                      "duck percent persisted 0600");
    require_condition(duck_percent_load(&level) == 0 && level == 7,
                      "persisted duck percent survives a restart");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"duck_percent\":7,\"duck_percent_custom\":true") != NULL,
                      "status reports the owner duck level");

    /* A cleared /run or a stray edit is corrected at the poll cadence. */
    unlink(LE_DUCK_PERCENT_RUNTIME_PATH);
    audio.last_duck_check_ms = 0;
    duck_percent_reconcile(&audio, 1000);
    require_condition(read_small(LE_DUCK_PERCENT_RUNTIME_PATH, text, sizeof(text)) == 2 && !strcmp(text, "7\n"),
                      "missing duck.volume re-published");
    { int fd = open(LE_DUCK_PERCENT_RUNTIME_PATH, O_WRONLY | O_TRUNC); require_condition(fd >= 0 && write(fd, "9\n", 2) == 2, "stale write"); close(fd); }
    duck_percent_reconcile(&audio, 1000 + VOLUME_GUARD_POLL_MS);
    require_condition(read_small(LE_DUCK_PERCENT_RUNTIME_PATH, text, sizeof(text)) == 2 && !strcmp(text, "7\n"),
                      "stale duck.volume corrected");

    {
        static const char *const bad[] = {
            "{\"v\":1,\"id\":1,\"cmd\":\"set_duck_percent\",\"args\":{\"percent\":101}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_duck_percent\",\"args\":{\"percent\":-1}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_duck_percent\",\"args\":{}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_duck_percent\",\"args\":{\"custom\":true}}"
        };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            mock_audiod_ipc(&audio, bad[k], response, sizeof(response));
            require_condition(strstr(response, "\"ok\":false") != NULL && audio.duck_percent == 7 &&
                              audio.duck_percent_custom == 1, "invalid duck level rejected without change");
        }
    }

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_duck_percent\",\"args\":{\"custom\":false}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.duck_percent_custom == 0,
                      "duck returns to the engine default");
    require_condition(access(LE_DUCK_PERCENT_RUNTIME_PATH, F_OK) != 0 && access(LE_DUCK_PERCENT_PATH, F_OK) != 0,
                      "default removes duck.volume and the persisted choice");
    { int fd = open(LE_DUCK_PERCENT_RUNTIME_PATH, O_WRONLY | O_CREAT, 0640); require_condition(fd >= 0 && write(fd, "50\n", 3) == 3, "stray write"); close(fd); }
    duck_percent_reconcile(&audio, 1000 + 2 * VOLUME_GUARD_POLL_MS);
    require_condition(access(LE_DUCK_PERCENT_RUNTIME_PATH, F_OK) != 0, "a stray duck.volume is removed while following");
    unlink(LE_DUCK_PERCENT_PATH); unlink(LE_DUCK_PERCENT_RUNTIME_PATH);
}


/* Exact file content, or a failure naming what differed. */
static void require_file(const char *path, const char *expected, int mode, const char *message)
{
    char text[512];
    struct stat st;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    ssize_t n;
    require_condition(fd >= 0, message);
    n = read(fd, text, sizeof(text) - 1);
    close(fd);
    require_condition(n >= 0, message);
    text[n] = '\0';
    if (strcmp(text, expected)) {
        fprintf(stderr, "%s: got [%s] expected [%s]\n", path, text, expected);
        require_condition(0, message);
    }
    require_condition(stat(path, &st) == 0 && (int)(st.st_mode & 0777) == mode, message);
}

/* No temp file is left beside an atomically written file. */
static void require_no_temp(const char *dir, const char *prefix, const char *message)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t len = strlen(prefix);
    require_condition(d != NULL, message);
    while ((e = readdir(d)) != NULL)
        require_condition(!(strncmp(e->d_name, prefix, len) == 0 && strstr(e->d_name, ".tmp.")), message);
    closedir(d);
}

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require_condition(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text), "fixture write");
    close(fd);
}

/* Four-band owner equaliser and speaker boost: persisted by audiod and
 * published as tone.conf / boost.conf only while not flat / 0 dB. */
static void test_owner_eq(void)
{
    struct audio_hw audio;
    char response[2048], preset[LE_EQ_PRESET_MAX];
    int halves[LE_EQ_BANDS];
    static const char vocal_conf[] =
        "schema=2\nbass_db=-2.00\nlow_mid_db=1.00\nhigh_mid_db=4.00\ntreble_db=1.00\n";

    unlink(LE_TONE_PATH); unlink(LE_BOOST_PATH);
    unlink(LE_TONE_RUNTIME_PATH); unlink(LE_BOOST_RUNTIME_PATH);
    owner_tone_load(halves, preset);
    require_condition(le_eq_is_flat(halves) && !strcmp(preset, "flat"), "missing tone means flat");
    require_condition(owner_boost_load() == 0, "missing boost means 0 dB");
    require_condition(owner_tone_publish(halves) == 0 && access(LE_TONE_RUNTIME_PATH, F_OK) != 0,
                      "flat publishes no tone.conf");
    require_condition(owner_boost_publish(0) == 0 && access(LE_BOOST_RUNTIME_PATH, F_OK) != 0,
                      "0 dB publishes no boost.conf");

    memset(&audio, 0, sizeof(audio)); audio.volume = 40;
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"eq\":{\"preset\":\"flat\",\"bass\":0,\"low_mid\":0,\"high_mid\":0,\"treble\":0},\"boost_db\":0") != NULL,
                      "status reports flat and no boost");

    /* A preset: exact runtime text (schema 2, two decimals), 0640, persisted 0600, atomic. */
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":-2,\"low_mid\":1,\"high_mid\":4,\"treble\":1,\"preset\":\"vocal\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL, "set_tone vocal");
    require_file(LE_TONE_RUNTIME_PATH, vocal_conf, 0640, "tone.conf published for the engine");
    require_file(LE_TONE_PATH, "preset=vocal\nschema=2\nbass_db=-2.00\nlow_mid_db=1.00\nhigh_mid_db=4.00\ntreble_db=1.00\n",
                 0600, "tone persisted 0600 with the preset");
    require_no_temp(LE_MASTER_VOLUME_DIR, "tone.conf", "no temp file left beside tone.conf");
    require_no_temp("/tmp", "libreecho-audiod-review-tone", "no temp file left beside the persisted tone");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"eq\":{\"preset\":\"vocal\",\"bass\":-2,\"low_mid\":1,\"high_mid\":4,\"treble\":1}") != NULL,
                      "status reports the preset and bands");
    require_condition(audio.volume == 40, "the master volume is untouched");

    /* Half steps and a preset name that no longer matches its values. */
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":-0.5,\"low_mid\":6,\"high_mid\":-6.0,\"treble\":5.5,\"preset\":\"vocal\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && !strcmp(audio.eq_preset, "custom"),
                      "mismatched preset name becomes custom");
    require_file(LE_TONE_RUNTIME_PATH, "schema=2\nbass_db=-0.50\nlow_mid_db=6.00\nhigh_mid_db=-6.00\ntreble_db=5.50\n",
                 0640, "half steps and range ends published exactly");
    /* Restored at the next start. */
    owner_tone_load(halves, preset);
    require_condition(halves[0] == -1 && halves[1] == 12 && halves[2] == -12 && halves[3] == 11 &&
                      !strcmp(preset, "custom"), "persisted tone survives a restart");

    /* Invalid requests change nothing, in memory or on disk. */
    {
        static const char *const bad[] = {
            "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":6.5,\"low_mid\":0,\"high_mid\":0,\"treble\":0}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":1.25,\"low_mid\":0,\"high_mid\":0,\"treble\":0}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":1,\"low_mid\":0,\"high_mid\":0}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":\"1\",\"low_mid\":0,\"high_mid\":0,\"treble\":0}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":1e0,\"low_mid\":0,\"high_mid\":0,\"treble\":0}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":1,\"low_mid\":0,\"high_mid\":0,\"treble\":0,\"preset\":\"rock\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":4}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":3.5}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":-3}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{}}"
        };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            mock_audiod_ipc(&audio, bad[k], response, sizeof(response));
            require_condition(strstr(response, "\"ok\":false") != NULL && audio.eq_halves[0] == -1 &&
                              audio.eq_halves[3] == 11 && !strcmp(audio.eq_preset, "custom") && audio.boost_db == 0,
                              "invalid tone/boost rejected without change");
            require_file(LE_TONE_RUNTIME_PATH, "schema=2\nbass_db=-0.50\nlow_mid_db=6.00\nhigh_mid_db=-6.00\ntreble_db=5.50\n",
                         0640, "rejected request leaves tone.conf");
            require_condition(access(LE_BOOST_RUNTIME_PATH, F_OK) != 0 && access(LE_BOOST_PATH, F_OK) != 0,
                              "rejected request leaves no boost");
        }
    }

    /* /run cleared, or a stray edit: the poll re-publishes the exact text. */
    unlink(LE_TONE_RUNTIME_PATH);
    audio.last_owner_eq_check_ms = 0;
    owner_eq_reconcile(&audio, 1000);
    require_file(LE_TONE_RUNTIME_PATH, "schema=2\nbass_db=-0.50\nlow_mid_db=6.00\nhigh_mid_db=-6.00\ntreble_db=5.50\n",
                 0640, "missing tone.conf re-published");
    write_file(LE_TONE_RUNTIME_PATH, "schema=1\nbass_db=0\ntreble_db=0\n");
    owner_eq_reconcile(&audio, 1000 + VOLUME_GUARD_POLL_MS);
    require_file(LE_TONE_RUNTIME_PATH, "schema=2\nbass_db=-0.50\nlow_mid_db=6.00\nhigh_mid_db=-6.00\ntreble_db=5.50\n",
                 0640, "stale tone.conf corrected");

    /* Boost: published, persisted, back to 0 removes both. */
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":3}}", response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.boost_db == 3, "boost 3 dB set");
    require_file(LE_BOOST_RUNTIME_PATH, "schema=1\nboost_db=3\n", 0640, "boost.conf published");
    require_file(LE_BOOST_PATH, "3\n", 0600, "boost persisted 0600");
    require_no_temp(LE_MASTER_VOLUME_DIR, "boost.conf", "no temp file left beside boost.conf");
    require_condition(owner_boost_load() == 3, "persisted boost survives a restart");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"boost_db\":3,") != NULL, "status reports the boost");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":6}}", response, sizeof(response));
    require_file(LE_BOOST_RUNTIME_PATH, "schema=1\nboost_db=6\n", 0640, "boost 6 dB published");
    unlink(LE_BOOST_RUNTIME_PATH);
    owner_eq_reconcile(&audio, 1000 + 2 * VOLUME_GUARD_POLL_MS);
    require_file(LE_BOOST_RUNTIME_PATH, "schema=1\nboost_db=6\n", 0640, "missing boost.conf re-published");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":0}}", response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.boost_db == 0, "boost off");
    require_condition(access(LE_BOOST_RUNTIME_PATH, F_OK) != 0 && access(LE_BOOST_PATH, F_OK) != 0,
                      "0 dB removes boost.conf and the persisted choice");
    write_file(LE_BOOST_RUNTIME_PATH, "schema=1\nboost_db=6\n");
    owner_eq_reconcile(&audio, 1000 + 3 * VOLUME_GUARD_POLL_MS);
    require_condition(access(LE_BOOST_RUNTIME_PATH, F_OK) != 0, "a stray boost.conf is removed at 0 dB");

    /* Start: the persisted choice is published before anything else. */
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":-2,\"low_mid\":1,\"high_mid\":4,\"treble\":1,\"preset\":\"vocal\"}}",
                    response, sizeof(response));
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_boost\",\"args\":{\"boost_db\":3}}", response, sizeof(response));
    unlink(LE_TONE_RUNTIME_PATH); unlink(LE_BOOST_RUNTIME_PATH);
    audio_init(&audio, 97);
    require_condition(!strcmp(audio.eq_preset, "vocal") && audio.eq_halves[2] == 8 && audio.boost_db == 3,
                      "start restores the persisted equaliser and boost");
    require_file(LE_TONE_RUNTIME_PATH, vocal_conf, 0640, "start publishes tone.conf");
    require_file(LE_BOOST_RUNTIME_PATH, "schema=1\nboost_db=3\n", 0640, "start publishes boost.conf");
    audio_destroy(&audio);

    /* Flat removes tone.conf and the persisted choice. */
    memset(&audio, 0, sizeof(audio));
    owner_tone_load(audio.eq_halves, audio.eq_preset);
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_tone\",\"args\":{\"bass\":0,\"low_mid\":0,\"high_mid\":0,\"treble\":0,\"preset\":\"custom\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && !strcmp(audio.eq_preset, "flat"), "all zero is flat");
    require_condition(access(LE_TONE_RUNTIME_PATH, F_OK) != 0 && access(LE_TONE_PATH, F_OK) != 0,
                      "flat removes tone.conf and the persisted choice");
    write_file(LE_TONE_RUNTIME_PATH, vocal_conf);
    owner_eq_reconcile(&audio, 1000 + 4 * VOLUME_GUARD_POLL_MS);
    require_condition(access(LE_TONE_RUNTIME_PATH, F_OK) != 0, "a stray tone.conf is removed while flat");

    /* Persisted content is validated strictly: anything off means flat / 0 dB. */
    {
        static const char *const bad_tone[] = {
            "schema=2\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",            /* no preset */
            "preset=custom\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",       /* no schema */
            "preset=custom\nschema=1\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",
            "preset=rock\nschema=2\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",
            "preset=custom\nschema=2\nbass_db=7.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",
            "preset=custom\nschema=2\nbass_db=1.25\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",
            "preset=custom\nschema=2\nbass_db=\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",
            "preset=custom\nschema=2\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\n",
            "preset=custom\nschema=2\nbass_db=1.00\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\n",
            "preset=custom\nschema=2\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00\nextra=1\n",
            "preset=custom\nschema=2\nbass_db=1.00\nlow_mid_db=0.00\nhigh_mid_db=0.00\ntreble_db=0.00",
            ""
        };
        static const char *const bad_boost[] = { "4\n", "3.0\n", "33\n", " 3\n", "\n", "3\n\n" };
        size_t k;
        for (k = 0; k < sizeof(bad_tone) / sizeof(bad_tone[0]); ++k) {
            write_file(LE_TONE_PATH, bad_tone[k]);
            owner_tone_load(halves, preset);
            require_condition(le_eq_is_flat(halves) && !strcmp(preset, "flat"), "malformed persisted tone means flat");
        }
        for (k = 0; k < sizeof(bad_boost) / sizeof(bad_boost[0]); ++k) {
            write_file(LE_BOOST_PATH, bad_boost[k]);
            require_condition(owner_boost_load() == 0, "malformed persisted boost means 0 dB");
        }
        write_file(LE_TONE_PATH, "treble_db=1\nschema=2\nhigh_mid_db=-1.5\npreset=warm\nlow_mid_db=0\nbass_db=2.50\n");
        owner_tone_load(halves, preset);
        require_condition(halves[0] == 5 && halves[1] == 0 && halves[2] == -3 && halves[3] == 2 &&
                          !strcmp(preset, "custom"), "any key order; preset canonicalised");
    }
    unlink(LE_TONE_PATH); unlink(LE_BOOST_PATH);
    unlink(LE_TONE_RUNTIME_PATH); unlink(LE_BOOST_RUNTIME_PATH);
}

/* Room equaliser: persisted by audiod, published as room.conf only while
 * enabled with filters, re-published by the poll, strict on every input. */
static void test_room_eq(void)
{
    struct audio_hw audio;
    struct le_room_eq room;
    char response[2048];
    static const char conf[] = "schema=1\nfilters=2\npeq1=63.0,4.50,-6.5\npeq2=118.5,2.00,-3.0\n";

    unlink(LE_ROOM_PATH); unlink(LE_ROOM_RUNTIME_PATH);
    room_load(&room);
    require_condition(!room.enabled && !room.count, "missing room file means none");
    memset(&audio, 0, sizeof(audio)); audio.volume = 40;
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"room_eq_enabled\":false,\"room_eq\":\"\",\"room_sweep_playing\":false}") != NULL,
                      "status reports no room equaliser");

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.0,4.50,-6.5;118.5,2.00,-3.0\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.room.enabled && audio.room.count == 2,
                      "set_room_eq accepted");
    require_file(LE_ROOM_RUNTIME_PATH, conf, 0640, "room.conf published for the engine");
    require_file(LE_ROOM_PATH, "enabled=1\nfilters=63.0,4.50,-6.5;118.5,2.00,-3.0\n", 0600, "room equaliser persisted 0600");
    require_no_temp(LE_MASTER_VOLUME_DIR, "room.conf", "no temp file left beside room.conf");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"room_eq_enabled\":true,\"room_eq\":\"63.0,4.50,-6.5;118.5,2.00,-3.0\"") != NULL,
                      "status reports the filters");
    room_load(&room);
    require_condition(room.enabled && room.count == 2 && room.f[1].fc_tenths == 1185 &&
                      room.f[0].q_hundredths == 450 && room.f[1].gain_tenths == -30, "persisted room survives a restart");

    {
        static const char *const bad[] = {
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"filters\":\"63.0,4.50,-6.5\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"10.0,4.50,-6.5\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.0,4.50,-16.0\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.0,4.50,6.1\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.0,17.00,-6.5\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.05,4.50,-6.5\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.0,4.50,-6.5;\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"63.0,4.50\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"a,4.50,-6.5\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":true,\"filters\":\"40,1,-1;41,1,-1;42,1,-1;43,1,-1;44,1,-1;45,1,-1;46,1,-1;47,1,-1;48,1,-1\"}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"room_sweep\",\"args\":{\"repeats\":0}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"room_sweep\",\"args\":{\"repeats\":17}}"
        };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); ++k) {
            mock_audiod_ipc(&audio, bad[k], response, sizeof(response));
            require_condition(strstr(response, "\"ok\":false") != NULL && audio.room.count == 2 && audio.room.enabled,
                              "invalid room request rejected without change");
            require_file(LE_ROOM_RUNTIME_PATH, conf, 0640, "rejected request leaves room.conf");
        }
    }

    /* /run cleared or edited: the poll re-publishes the exact text. */
    unlink(LE_ROOM_RUNTIME_PATH);
    audio.last_owner_eq_check_ms = 0;
    owner_eq_reconcile(&audio, 1000);
    require_file(LE_ROOM_RUNTIME_PATH, conf, 0640, "missing room.conf re-published");

    /* Off keeps the filters but removes room.conf. */
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":false,\"filters\":\"63.0,4.50,-6.5;118.5,2.00,-3.0\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && !audio.room.enabled && audio.room.count == 2, "room off");
    require_condition(access(LE_ROOM_RUNTIME_PATH, F_OK) != 0, "off removes room.conf");
    require_file(LE_ROOM_PATH, "enabled=0\nfilters=63.0,4.50,-6.5;118.5,2.00,-3.0\n", 0600, "off keeps the measured filters");
    write_file(LE_ROOM_RUNTIME_PATH, conf);
    owner_eq_reconcile(&audio, 1000 + VOLUME_GUARD_POLL_MS);
    require_condition(access(LE_ROOM_RUNTIME_PATH, F_OK) != 0, "a stray room.conf is removed while off");

    /* Start publishes the persisted choice. */
    write_file(LE_ROOM_PATH, "filters=50.0,6.00,-9.0\nenabled=1\n");
    audio_init(&audio, 97);
    require_condition(audio.room.enabled && audio.room.count == 1, "start restores the persisted room equaliser");
    require_file(LE_ROOM_RUNTIME_PATH, "schema=1\nfilters=1\npeq1=50.0,6.00,-9.0\n", 0640, "start publishes room.conf");
    audio_destroy(&audio);

    {
        static const char *const bad_file[] = {
            "enabled=1\n", "filters=50.0,6.00,-9.0\n", "enabled=2\nfilters=50.0,6.00,-9.0\n",
            "enabled=1\nfilters=50.0,6.00,-9.0\nextra=1\n", "enabled=1\nfilters=50.0,6.00,-9.0",
            "enabled=1\nenabled=1\nfilters=\n", "enabled=1\nfilters=5.0,6.00,-9.0\n", ""
        };
        size_t k;
        for (k = 0; k < sizeof(bad_file) / sizeof(bad_file[0]); ++k) {
            write_file(LE_ROOM_PATH, bad_file[k]);
            room_load(&room);
            require_condition(!room.enabled && !room.count, "malformed persisted room means none");
        }
    }

    /* Off with no filters removes the persisted file. */
    memset(&audio, 0, sizeof(audio));
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_room_eq\",\"args\":{\"enabled\":false,\"filters\":\"\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && access(LE_ROOM_PATH, F_OK) != 0 &&
                      access(LE_ROOM_RUNTIME_PATH, F_OK) != 0, "cleared room removes both files");

    /* The sweep: deterministic, faded at both ends, at the published level. */
    {
        double peak = 0.0, first = room_sweep_sample(0), limit = pow(10.0, LE_ROOM_SWEEP_LEVEL_DBFS / 20.0) * 32767.0;
        size_t i, n = (size_t)LE_PCM_RATE * LE_ROOM_SWEEP_MS / 1000U;
        for (i = 0; i < n; ++i) {
            double v = fabs(room_sweep_sample(i));
            if (v > peak) peak = v;
        }
        require_condition(fabs(first) < 1.0 && fabs(room_sweep_sample(n - 1)) < 50.0, "sweep fades in and out");
        require_condition(peak <= limit + 0.5 && peak > limit * 0.99, "sweep peaks at the published level");
    }

    /* Identifying chord: combs never collide, the request is validated, and
     * the written chord holds exactly this slot's tones under the level. */
    {
        int slots, slot, k, j, t;
        for (slots = 1; slots <= LE_ROOM_IDENT_SLOTS_MAX; ++slots) {
            int hz[LE_ROOM_IDENT_SLOTS_MAX * LE_ROOM_IDENT_TONES], n = 0;
            for (slot = 0; slot < slots; ++slot)
                for (k = 0; k < LE_ROOM_IDENT_TONES; ++k)
                    hz[n++] = le_room_ident_hz(slot, slots, k);
            for (j = 0; j < n; ++j)
                for (t = j + 1; t < n; ++t)
                    require_condition(abs(hz[j] - hz[t]) >= 40, "identifying tones are at least 40 Hz apart");
            require_condition(hz[0] == LE_ROOM_IDENT_LOW_HZ && le_room_ident_hz(slots - 1, slots, LE_ROOM_IDENT_TONES - 1) <
                              LE_ROOM_IDENT_LOW_HZ + LE_ROOM_IDENT_SPAN_HZ, "identifying tones span the published band");
        }
        {
            static const int want[2][8] = { { 1250, 1625, 2000, 2375, 2750, 3125, 3500, 3875 },
                                            { 1214, 1589, 1964, 2339, 2714, 3089, 3464, 3839 } };
            for (k = 0; k < LE_ROOM_IDENT_TONES; ++k)
                require_condition(le_room_ident_hz(2, 3, k) == want[0][k] && le_room_ident_hz(4, 7, k) == want[1][k],
                                  "identifying tones match web/js/room-eq-dsp.js");
        }
        require_condition(!le_room_ident_valid(0, 0) && !le_room_ident_valid(2, 2) && !le_room_ident_valid(-1, 3) &&
                          !le_room_ident_valid(0, 9) && le_room_ident_valid(7, 8), "ident slot validation");
    }
    {
        static const char *const bad_ident[] = {
            "{\"v\":1,\"id\":1,\"cmd\":\"room_ident\",\"args\":{\"slot\":2,\"slots\":2}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"room_ident\",\"args\":{\"slot\":0,\"slots\":9}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"room_ident\",\"args\":{\"slot\":-1,\"slots\":2}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"room_ident\",\"args\":{\"slots\":2}}",
            "{\"v\":1,\"id\":1,\"cmd\":\"room_ident\",\"args\":{}}"
        };
        size_t k;
        memset(&audio, 0, sizeof(audio));
        for (k = 0; k < sizeof(bad_ident) / sizeof(bad_ident[0]); ++k) {
            mock_audiod_ipc(&audio, bad_ident[k], response, sizeof(response));
            require_condition(strstr(response, "slot must be 0 to slots-1") != NULL && audio.sweep_pid == 0,
                              "invalid ident request rejected");
        }
        mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"room_ident\",\"args\":{\"slot\":1,\"slots\":3}}",
                        response, sizeof(response));
        require_condition(strstr(response, "audio output unavailable") != NULL, "ident without output fails cleanly");
    }
    {
        char path[] = "/tmp/le-room-ident-XXXXXX";
        int fd = mkstemp(path), k, other;
        const size_t frames = (size_t)LE_PCM_RATE * LE_ROOM_IDENT_MS / 1000U;
        int16_t *pcm = calloc(frames * 2, sizeof(int16_t));
        double limit = pow(10.0, LE_ROOM_IDENT_LEVEL_DBFS / 20.0) * 32767.0, peak = 0.0;
        size_t i;

        require_condition(fd >= 0 && pcm != NULL, "ident scratch file");
        require_condition(write_room_ident_fd(fd, 1, 3) == 0, "ident chord written");
        require_condition(lseek(fd, 0, SEEK_SET) == 0 &&
                          read(fd, pcm, frames * 4) == (ssize_t)(frames * 4), "ident chord is LE_ROOM_IDENT_MS long");
        for (i = 0; i < frames; ++i) {
            double v = fabs((double)pcm[i * 2]);
            require_condition(pcm[i * 2] == pcm[i * 2 + 1], "ident chord is the same on both channels");
            if (v > peak) peak = v;
        }
        require_condition(peak <= limit + 1.0 && abs(pcm[0]) <= 1, "ident chord stays under its level and fades in");
        /* Goertzel at each comb's tones: slot 1's are strong, slots 0 and 2 silent. */
        for (other = 0; other < 3; ++other) {
            for (k = 0; k < LE_ROOM_IDENT_TONES; ++k) {
                double w = 2.0 * 3.14159265358979323846 * le_room_ident_hz(other, 3, k) / LE_PCM_RATE;
                double s0 = 0.0, s1 = 0.0, s2, mag;
                for (i = 0; i < frames; ++i) {
                    s2 = s1; s1 = s0;
                    s0 = pcm[i * 2] + 2.0 * cos(w) * s1 - s2;
                }
                mag = sqrt(s0 * s0 + s1 * s1 - 2.0 * cos(w) * s0 * s1) / ((double)frames / 2.0);
                if (other == 1)
                    require_condition(mag > limit / LE_ROOM_IDENT_TONES * 0.8, "slot tone present");
                else
                    require_condition(mag < limit / LE_ROOM_IDENT_TONES * 0.01, "other slots' tones absent");
            }
        }
        free(pcm); close(fd); unlink(path);
    }

    /* The engine holds the bus for about 1.4 s while it wakes the output, and
     * the sweep's silent lead alone fills the pipe: the writers must wait that
     * out and deliver every frame, and a stop must end them promptly. */
    {
        const size_t want = (size_t)LE_PCM_RATE * (LE_ROOM_SWEEP_LEAD_MS + LE_ROOM_SWEEP_MS + LE_ROOM_SWEEP_GAP_MS) / 1000U * 4U;
        int pipes[2], status = 0, which;
        pid_t reader;

        for (which = 0; which < 2; ++which) {
            size_t expect = which ? (size_t)LE_PCM_RATE * LE_ROOM_IDENT_MS / 1000U * 4U : want;
            require_condition(pipe(pipes) == 0, "room signal pipe");
            reader = fork();
            require_condition(reader >= 0, "room signal reader");
            if (reader == 0) {
                unsigned char sink[8192];
                size_t got = 0;
                ssize_t n;
                struct timespec wake = { 1, 600000000L };

                close(pipes[1]);
                nanosleep(&wake, NULL);
                while ((n = read(pipes[0], sink, sizeof(sink))) > 0)
                    got += (size_t)n;
                _exit(got == expect ? 0 : 1);
            }
            close(pipes[0]);
            require_condition(fcntl(pipes[1], F_SETFL, O_NONBLOCK) == 0, "room signal pipe non-blocking");
            g_sample_stop = 0;
            require_condition((which ? write_room_ident_fd(pipes[1], 0, 1) : write_room_sweep_fd(pipes[1], 1)) == 0,
                              "room signal survives a 1.6 s bus wake");
            close(pipes[1]);
            require_condition(waitpid(reader, &status, 0) == reader && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                              "every frame of the room signal reached the bus");
        }

        /* Stopped while the bus is full: returns at once, nothing more written. */
        require_condition(pipe(pipes) == 0 && fcntl(pipes[1], F_SETFL, O_NONBLOCK) == 0, "stop pipe");
        g_sample_stop = 1;
        require_condition(write_room_sweep_fd(pipes[1], 10) == 0, "a stopped sweep ends without error");
        g_sample_stop = 0;
        close(pipes[0]); close(pipes[1]);

        /* A bus nobody drains fails after the stall budget instead of hanging. */
        require_condition(pipe(pipes) == 0 && fcntl(pipes[1], F_SETFL, O_NONBLOCK) == 0, "stall pipe");
        require_condition(write_room_ident_fd(pipes[1], 0, 1) < 0 && errno == ETIMEDOUT, "an undrained bus times out");
        close(pipes[0]); close(pipes[1]);
    }
    unlink(LE_ROOM_PATH); unlink(LE_ROOM_RUNTIME_PATH);
}

/* Music volume leveling: persisted owner choice drives the engine's RAM flag. */
static void test_volume_leveling(void)
{
    struct audio_hw audio;
    struct stat st;
    char response[1024], text[8];
    int fd;
    ssize_t n;

    unlink(LE_VOLUME_LEVELING_PATH); unlink(LE_AVL_DISABLED_PATH);
    require_condition(volume_leveling_load() == 0, "missing choice means leveling off (experimental opt-in)");
    require_condition(volume_leveling_apply(volume_leveling_load()) == 0 &&
                      access(LE_AVL_DISABLED_PATH, F_OK) == 0, "startup without a choice turns the engine leveler off");
    unlink(LE_AVL_DISABLED_PATH);
    memset(&audio, 0, sizeof(audio)); audio.volume_leveling = 1;
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"volume_leveling\":true") != NULL, "status reports leveling on");

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_volume_leveling\",\"args\":{\"enabled\":false}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.volume_leveling == 0, "leveling switched off");
    require_condition(access(LE_AVL_DISABLED_PATH, F_OK) == 0, "off creates the engine flag");
    require_condition(stat(LE_VOLUME_LEVELING_PATH, &st) == 0 && (st.st_mode & 0777) == 0600, "choice persisted 0600");
    fd = open(LE_VOLUME_LEVELING_PATH, O_RDONLY); n = read(fd, text, sizeof(text) - 1); close(fd);
    require_condition(n == 4 && !memcmp(text, "off\n", 4), "choice persisted as off");
    require_condition(volume_leveling_load() == 0, "persisted off survives a restart");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"status\"}", response, sizeof(response));
    require_condition(strstr(response, "\"volume_leveling\":false") != NULL, "status reports leveling off");

    unlink(LE_AVL_DISABLED_PATH);  /* a reboot clears /run */
    require_condition(volume_leveling_apply(volume_leveling_load()) == 0 &&
                      access(LE_AVL_DISABLED_PATH, F_OK) == 0, "startup re-applies a persisted off");

    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_volume_leveling\",\"args\":{\"enabled\":true}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":true") != NULL && audio.volume_leveling == 1 &&
                      access(LE_AVL_DISABLED_PATH, F_OK) != 0 && volume_leveling_load() == 1, "leveling switched back on");
    mock_audiod_ipc(&audio, "{\"v\":1,\"id\":1,\"cmd\":\"set_volume_leveling\",\"args\":{\"enabled\":\"no\"}}",
                    response, sizeof(response));
    require_condition(strstr(response, "\"ok\":false") != NULL && audio.volume_leveling == 1, "non-boolean is rejected");
    unlink(LE_VOLUME_LEVELING_PATH); unlink(LE_AVL_DISABLED_PATH);

    /* Boot race: the runtime directory does not exist yet. */
    rmdir(LE_AVL_DISABLED_DIR);
    require_condition(volume_leveling_apply(0) == 0 && access(LE_AVL_DISABLED_PATH, F_OK) == 0,
                      "off creates the missing runtime directory and the flag");
    /* Self-healing: a flag lost while off is re-created; a stray flag while on is removed. */
    memset(&audio, 0, sizeof(audio)); audio.volume_leveling = 0;
    unlink(LE_AVL_DISABLED_PATH); rmdir(LE_AVL_DISABLED_DIR);
    volume_leveling_reconcile(&audio, 1000);
    require_condition(access(LE_AVL_DISABLED_PATH, F_OK) == 0, "reconcile restores a lost off flag");
    unlink(LE_AVL_DISABLED_PATH);
    volume_leveling_reconcile(&audio, 1100);
    require_condition(access(LE_AVL_DISABLED_PATH, F_OK) != 0, "reconcile is rate-limited to the poll cadence");
    volume_leveling_reconcile(&audio, 1300);
    require_condition(access(LE_AVL_DISABLED_PATH, F_OK) == 0, "reconcile repairs at the next tick");
    audio.volume_leveling = 1;
    volume_leveling_reconcile(&audio, 1600);
    require_condition(access(LE_AVL_DISABLED_PATH, F_OK) != 0, "reconcile removes a stray flag while on");
    unlink(LE_AVL_DISABLED_PATH); rmdir(LE_AVL_DISABLED_DIR);
}

int main(void)
{
    struct audio_hw audio;
    int fd;
    int i;
    pid_t pid;
    FILE *sample;

    (void)unlink(LE_AIRPLAY_ACTIVE_PATH);
    (void)unlink(LE_SOUND_DIR "/preview.raw");
    (void)rmdir(LE_SOUND_DIR "/directory.raw");
    (void)rmdir(LE_SOUND_DIR);
    (void)mkdir(LE_SOUND_DIR, 0700);
    sample = fopen(LE_SOUND_DIR "/preview.raw", "wb");
    require_condition(sample != NULL, "could not create sample fixture");
    require_condition(fputc(0, sample) != EOF,
                      "could not write sample fixture");
    require_condition(fputc(0, sample) != EOF,
                      "could not complete sample fixture");
    require_condition(fclose(sample) == 0, "could not close sample fixture");
    fd = sample_open_fd("preview");
    require_condition(fd >= 0, "readable sample was not opened before playback");
    close(fd);
    sample = fopen(LE_SOUND_DIR "/empty.raw", "wb");
    require_condition(sample != NULL, "could not create empty sample fixture");
    require_condition(fclose(sample) == 0, "could not close empty sample fixture");
    require_condition(sample_open_fd("empty") < 0,
                      "empty sample was accepted before playback");
    sample = fopen(LE_SOUND_DIR "/odd.raw", "wb");
    require_condition(sample != NULL, "could not create odd sample fixture");
    require_condition(fputc(0, sample) != EOF,
                      "could not write odd sample fixture");
    require_condition(fclose(sample) == 0, "could not close odd sample fixture");
    require_condition(sample_open_fd("odd") < 0,
                      "odd-byte sample was accepted before playback");
    (void)unlink(LE_SOUND_DIR "/empty.raw");
    (void)unlink(LE_SOUND_DIR "/odd.raw");
    require_condition(sample_open_fd("missing") < 0,
                      "missing sample was accepted before playback");
    require_condition(mkdir(LE_SOUND_DIR "/directory.raw", 0700) == 0,
                      "could not create directory sample fixture");
    require_condition(sample_open_fd("directory") < 0,
                      "directory sample was accepted before playback");
    (void)unlink(LE_SOUND_DIR "/preview.raw");
    (void)rmdir(LE_SOUND_DIR "/directory.raw");
    (void)rmdir(LE_SOUND_DIR);

    (void)unlink(LE_AIRPLAY_ACTIVE_PATH);
    require_condition(!airplay_media_active(),
                      "inactive AirPlay marker reported as active");
    fd = open(LE_AIRPLAY_ACTIVE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require_condition(fd >= 0, "could not create AirPlay marker fixture");
    close(fd);
    require_condition(airplay_media_active(),
                      "regular AirPlay marker was not detected");
    require_condition(unlink(LE_AIRPLAY_ACTIVE_PATH) == 0,
                      "could not remove AirPlay marker fixture");

    memset(&audio, 0, sizeof(audio));
    pid = fork();
    require_condition(pid >= 0, "fork for reaper fixture failed");
    if (pid == 0)
        _exit(0);
    audio.sample_pid = pid;
    for (i = 0; i < 100 && audio.sample_pid != 0; i++) {
        reap_children(&audio);
        usleep(1000);
    }
    require_condition(audio.sample_pid == 0,
                      "generic reaper left tracked sample PID set");

    test_physical_reference_range();
    test_startup_runtime_and_reference();
    test_startup_retry_cadence();
    test_restart_precedence();
    test_volume_survives_reboot();
    test_logical_restart_input();
    test_logical_master_status();
    test_volume_leveling();
    test_reply_volume();
    test_duck_percent();
    test_owner_eq();
    test_room_eq();
    test_airplay_restore();
    test_airplay_restart_recovery();
    test_pending_restore_beats_stale_config();
    require_condition(unlink(LE_MASTER_VOLUME_PATH) == 0, "remove published fixture");
    require_condition(rmdir(LE_MASTER_VOLUME_DIR) == 0, "remove runtime fixture");
    puts("audiod AirPlay ownership and child lifecycle: ok");
    return 0;
}
