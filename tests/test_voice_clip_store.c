#define _POSIX_C_SOURCE 200809L
#include "adapter/voice_clip_store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition, message)                                      \
    do {                                                               \
        if (!(condition)) {                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            ++failures;                                                \
        }                                                              \
    } while (0)

static char root[256];

static void make_root(void)
{
    const char *base = getenv("TMPDIR");

    snprintf(root, sizeof(root), "%s/voice-clips-%ld",
             base && base[0] ? base : "/tmp", (long)getpid());
    (void)mkdir(root, 0700);
}

static void remove_tree(const char *directory)
{
    DIR *dir = opendir(directory);
    struct dirent *item;

    if (!dir)
        return;
    while ((item = readdir(dir)) != NULL) {
        char path[512];

        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, ".."))
            continue;
        snprintf(path, sizeof(path), "%s/%s", directory, item->d_name);
        (void)unlink(path);
    }
    closedir(dir);
    (void)rmdir(directory);
}

static int file_mode(const char *path, mode_t *mode)
{
    struct stat info;

    if (stat(path, &info) != 0)
        return -1;
    *mode = info.st_mode & 07777;
    return 0;
}

static void test_id_validation(void)
{
    CHECK(le_voice_clip_id_valid("near-1700000000-0001"), "canonical id accepted");
    CHECK(le_voice_clip_id_valid("turn-1700000000-9999"), "turn kind accepted");
    CHECK(!le_voice_clip_id_valid(NULL), "NULL id rejected");
    CHECK(!le_voice_clip_id_valid(""), "empty id rejected");
    CHECK(!le_voice_clip_id_valid("../near-1700000000-0001"), "traversal rejected");
    CHECK(!le_voice_clip_id_valid("near-1700000000-0001/x"), "slash rejected");
    CHECK(!le_voice_clip_id_valid("Near-1700000000-0001"), "uppercase kind rejected");
    CHECK(!le_voice_clip_id_valid("near-170000000-0001"), "short seconds rejected");
    CHECK(!le_voice_clip_id_valid("near-1700000000-001"), "short sequence rejected");
    CHECK(!le_voice_clip_id_valid("near-1700000000-0001.wav"), "extension rejected");
    CHECK(!le_voice_clip_id_valid("near1700000000-0001"), "missing dash rejected");
}

static void test_settings_default_off(const char *directory)
{
    struct le_voice_clip_settings settings;

    CHECK(le_voice_clip_settings_load(directory, &settings) == 0, "missing settings loads");
    CHECK(settings.near_miss_enabled == 0, "capture is off by default");

    settings.near_miss_enabled = 1;
    CHECK(le_voice_clip_settings_save(directory, &settings) == 0, "settings save");
    CHECK(le_voice_clip_settings_load(directory, &settings) == 0, "settings reload");
    CHECK(settings.near_miss_enabled == 1, "enabled setting round-trips");

    settings.near_miss_enabled = 0;
    CHECK(le_voice_clip_settings_save(directory, &settings) == 0, "settings disable");
    CHECK(le_voice_clip_settings_load(directory, &settings) == 0, "settings reload off");
    CHECK(settings.near_miss_enabled == 0, "disable round-trips");
}

static void test_write_read_delete(const char *directory)
{
    int16_t samples[1280];
    struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    unsigned total = 0;
    char path[512];
    unsigned char header[44];
    FILE *file;
    mode_t mode = 0;
    size_t i;
    int listed;

    for (i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i)
        samples[i] = (int16_t)(i * 3);

    CHECK(le_voice_clip_write(directory, "near", samples, 1280, 1700000000LL) == 1,
          "write clip");
    CHECK(le_voice_clip_write(directory, "near", samples, 0, 1700000000LL) == -1,
          "empty clip rejected");
    CHECK(le_voice_clip_write(directory, "Near", samples, 1280, 1700000000LL) == -1,
          "uppercase kind rejected");
    CHECK(le_voice_clip_write(directory, "near", samples, 1280, -1LL) == -1,
          "negative time rejected");
    CHECK(le_voice_clip_write(directory, "near", samples,
                              LE_VOICE_CLIP_MAX_SAMPLES + 1U, 1700000000LL) == -1,
          "oversize clip rejected, not truncated");

    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    CHECK(listed == 1, "one clip listed");
    CHECK(listed == 1 && strcmp(entries[0].id, "near-1700000000-0001") == 0,
          "listed id has canonical sequence");
    CHECK(listed == 1 && entries[0].bytes == 44U + 1280U * 2U, "listed size is exact");
    CHECK(total == 44U + 1280U * 2U, "total bytes match");

    snprintf(path, sizeof(path), "%s/near-1700000000-0001.wav", directory);
    CHECK(file_mode(path, &mode) == 0 && mode == 0600, "clip is mode 0600");
    file = fopen(path, "rb");
    CHECK(file != NULL, "clip file opens");
    if (file) {
        CHECK(fread(header, 1, sizeof(header), file) == sizeof(header), "header reads");
        fclose(file);
        CHECK(memcmp(header, "RIFF", 4) == 0 && memcmp(header + 8, "WAVEfmt ", 8) == 0,
              "RIFF/WAVE header present");
        CHECK(header[24] == 0x80 && header[25] == 0x3e && header[22] == 1,
              "16 kHz mono header");
        CHECK(header[34] == 16 && memcmp(header + 36, "data", 4) == 0,
              "16-bit data chunk");
    }

    CHECK(le_voice_clip_path(directory, "near-1700000000-0001", path, sizeof(path)) == 0,
          "path resolves for a stored id");
    CHECK(le_voice_clip_path(directory, "../etc", path, sizeof(path)) == -1,
          "path rejects traversal");
    CHECK(le_voice_clip_path(directory, "near-1700000000-0002", path, sizeof(path)) == -1,
          "path rejects missing id");

    CHECK(le_voice_clip_delete(directory, "near-1700000000-0001") == 1, "delete stored clip");
    CHECK(le_voice_clip_delete(directory, "near-1700000000-0001") == 0,
          "deleting an absent clip is a no-op");
    CHECK(le_voice_clip_delete(directory, "../x") == -1, "delete rejects traversal");
}

static void test_retention_bounds(const char *directory)
{
    static int16_t big[LE_VOICE_CLIP_MAX_SAMPLES];
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    unsigned total = 0;
    int listed, written, i;

    memset(big, 0, sizeof(big));
    for (i = 0; i < (int)LE_VOICE_CLIP_MAX_COUNT + 5; ++i) {
        written = le_voice_clip_write(directory, "near", big, 1280, 1700000100LL + i);
        CHECK(written == 1, "bounded write succeeds");
    }
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    CHECK(listed == (int)LE_VOICE_CLIP_MAX_COUNT, "count bound holds");
    /* MAX_COUNT + 5 writes evict the first five, so the oldest survivor is
     * the sixth write, five seconds after the first. */
    CHECK(listed > 0 && entries[0].created == 1700000105LL,
          "oldest clips were evicted first");
    CHECK(total <= LE_VOICE_CLIP_MAX_BYTES, "byte bound holds");

    /* Larger clips push the byte bound: each is about 64 KiB, so the byte
     * ceiling is reached well before the count ceiling. */
    for (i = 0; i < 300; ++i) {
        written = le_voice_clip_write(directory, "turn", big,
                                      LE_VOICE_CLIP_MAX_SAMPLES, 1700001000LL + i);
        CHECK(written == 1, "large write succeeds after eviction");
    }
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    CHECK(total <= LE_VOICE_CLIP_MAX_BYTES, "byte bound holds for large clips");
    CHECK(listed > 0 && listed <= (int)LE_VOICE_CLIP_MAX_COUNT, "list is bounded");

    CHECK(le_voice_clip_clear(directory) > 0, "clear removes clips");
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    CHECK(listed == 0 && total == 0, "store is empty after clear");
}

static void test_wake_setting(const char *directory)
{
    struct le_voice_clip_settings settings;
    char path[512];
    FILE *file;

    settings.near_miss_enabled = 0;
    settings.wake_enabled = 1;
    CHECK(le_voice_clip_settings_save(directory, &settings) == 0, "wake setting saves");
    CHECK(le_voice_clip_settings_load(directory, &settings) == 0, "wake setting loads");
    CHECK(settings.wake_enabled == 1 && settings.near_miss_enabled == 0,
          "wake capture round-trips on its own");
    settings.near_miss_enabled = 1;
    settings.wake_enabled = 0;
    CHECK(le_voice_clip_settings_save(directory, &settings) == 0, "near-only saves");
    CHECK(le_voice_clip_settings_load(directory, &settings) == 0, "near-only loads");
    CHECK(settings.near_miss_enabled == 1 && settings.wake_enabled == 0,
          "near-miss capture round-trips on its own");
    /* A settings file from before wake capture holds only the near_miss line. */
    snprintf(path, sizeof(path), "%s/settings", directory);
    file = fopen(path, "w");
    CHECK(file != NULL, "legacy settings written");
    if (file) {
        fputs("near_miss=1\n", file);
        fclose(file);
    }
    CHECK(le_voice_clip_settings_load(directory, &settings) == 0, "legacy settings load");
    CHECK(settings.near_miss_enabled == 1 && settings.wake_enabled == 0,
          "legacy settings keep near misses and leave wake capture off");
    settings.near_miss_enabled = 0;
    settings.wake_enabled = 0;
    CHECK(le_voice_clip_settings_save(directory, &settings) == 0, "settings reset");
}

static void test_labels(const char *directory)
{
    static int16_t samples[1280];
    struct le_voice_clip_entry entries[8];
    char id[LE_VOICE_CLIP_ID_MAX];
    unsigned total = 0;
    int listed;

    memset(samples, 0, sizeof(samples));
    CHECK(le_voice_clip_clear(directory) >= 0, "store cleared for labels");
    CHECK(le_voice_clip_write(directory, "wake", samples, 1280, 1700002000LL) == 1,
          "wake clip written");
    listed = le_voice_clip_list(directory, entries, 8, &total);
    CHECK(listed == 1 && !strcmp(entries[0].kind, "wake"), "wake clip listed");
    if (listed != 1)
        return;
    CHECK(le_voice_clip_label(directory, entries[0].id, "pos", id, sizeof(id)) == 1,
          "label as the wake word");
    CHECK(!strncmp(id, "pos-1700002000-", 15), "positive id keeps time and sequence");
    CHECK(le_voice_clip_path(directory, entries[0].id, NULL, 0) == -1 &&
          le_voice_clip_delete(directory, entries[0].id) == 0,
          "the unlabelled name is gone");
    CHECK(le_voice_clip_label(directory, id, "pos", id, sizeof(id)) == 1,
          "relabelling with the same kind is a no-op");
    CHECK(le_voice_clip_label(directory, id, "neg", id, sizeof(id)) == 1 &&
          !strncmp(id, "neg-1700002000-", 15), "relabel as not the wake word");
    CHECK(le_voice_clip_label(directory, id, "wake", id, sizeof(id)) == -1,
          "only pos and neg are labels");
    CHECK(le_voice_clip_label(directory, "near-1700000000-0001", "pos", id, sizeof(id)) == 0,
          "labelling an absent clip reports absent");
    CHECK(le_voice_clip_label(directory, "../x", "pos", id, sizeof(id)) == -1,
          "label rejects traversal");
    CHECK(le_voice_clip_clear(directory) == 1, "labelled clips clear too");
}

static void test_labelled_kept_longest(const char *directory)
{
    static int16_t samples[1280];
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    char id[LE_VOICE_CLIP_ID_MAX];
    unsigned total = 0;
    int listed, i, labelled = 0;

    memset(samples, 0, sizeof(samples));
    CHECK(le_voice_clip_clear(directory) >= 0, "store cleared for retention");
    /* The two oldest clips are labelled, then the store is overfilled. */
    CHECK(le_voice_clip_write(directory, "wake", samples, 1280, 1700003000LL) == 1 &&
          le_voice_clip_write(directory, "near", samples, 1280, 1700003001LL) == 1,
          "oldest clips written");
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    CHECK(listed == 2, "two clips listed");
    if (listed != 2)
        return;
    CHECK(le_voice_clip_label(directory, entries[0].id, "pos", id, sizeof(id)) == 1 &&
          le_voice_clip_label(directory, entries[1].id, "neg", id, sizeof(id)) == 1,
          "oldest clips labelled");
    for (i = 0; i < (int)LE_VOICE_CLIP_MAX_COUNT + 10; ++i)
        CHECK(le_voice_clip_write(directory, "wake", samples, 1280, 1700004000LL + i) == 1,
              "overfill write succeeds");
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    CHECK(listed == (int)LE_VOICE_CLIP_MAX_COUNT, "count bound holds with labels");
    for (i = 0; i < listed; ++i)
        labelled += le_voice_clip_kind_labelled(entries[i].kind);
    CHECK(labelled == 2, "labelled clips survive while unlabelled ones are evicted");
    CHECK(le_voice_clip_clear(directory) > 0, "store cleared after retention");
}

static void test_directory_override(void)
{
    setenv(LE_VOICE_CLIP_ENV, "/tmp/override-check", 1);
    CHECK(strcmp(le_voice_clip_directory(), "/tmp/override-check") == 0,
          "environment override honoured");
    unsetenv(LE_VOICE_CLIP_ENV);
    CHECK(strcmp(le_voice_clip_directory(), LE_VOICE_CLIP_DEFAULT_DIR) == 0,
          "device default used without override");
}

static void test_missing_directory_lists_empty(void)
{
    struct le_voice_clip_entry entries[4];
    unsigned total = 99;

    CHECK(le_voice_clip_list("/nonexistent-voice-clip-dir", entries, 4, &total) == 0,
          "missing directory lists as empty");
    CHECK(total == 0, "missing directory reports zero bytes");
}

static int read_text(const char *path, char *text, size_t size)
{
    FILE *file = fopen(path, "r");
    size_t length;

    text[0] = '\0';
    if (!file)
        return -1;
    length = fread(text, 1, size - 1U, file);
    fclose(file);
    text[length] = '\0';
    return 0;
}

/* Wait for the detached uploader to finish a batch with `want` attempts. */
static int wait_status(const char *directory, struct le_voice_clip_upload_status *status,
                       unsigned want)
{
    int i;

    for (i = 0; i < 100; ++i) {
        struct timespec pause = {0, 50000000L};

        (void)le_voice_clip_upload_status_load(directory, status);
        if (status->last_attempt && status->sent + status->failed >= want)
            return 0;
        nanosleep(&pause, NULL);
    }
    return -1;
}

static void fake_curl(const char *script, const char *log, int code)
{
    FILE *file = fopen(script, "w");

    if (!file)
        return;
    fprintf(file, "#!/bin/sh\nprintf '%%s\\n' \"$@\" >>'%s'\nexit %d\n", log, code);
    fclose(file);
    (void)chmod(script, 0700);
}

static void test_upload(const char *directory)
{
    struct le_voice_clip_upload upload;
    struct le_voice_clip_upload_status status;
    char script[320], log[320], path[320], text[2048], id[LE_VOICE_CLIP_ID_MAX];
    const char *ids[1];
    int16_t samples[160];
    struct stat info;

    memset(samples, 0, sizeof(samples));
    CHECK(le_voice_clip_upload_url_valid("http://192.168.1.20:8765/clips"), "LAN http url");
    CHECK(le_voice_clip_upload_url_valid("https://nas.example/clips"), "https url");
    CHECK(!le_voice_clip_upload_url_valid("ftp://nas/clips"), "other scheme");
    CHECK(!le_voice_clip_upload_url_valid("http://"), "no host");
    CHECK(!le_voice_clip_upload_url_valid("http://nas/a b"), "space");
    CHECK(!le_voice_clip_upload_url_valid("http://nas/\"x"), "quote");
    CHECK(le_voice_clip_upload_token_valid("abc-DEF_123.~+/="), "token charset");
    CHECK(!le_voice_clip_upload_token_valid("has space"), "token space");
    CHECK(!le_voice_clip_upload_token_valid("quote\""), "token quote");
    CHECK(!le_voice_clip_upload_token_valid(""), "empty token");
    CHECK(le_voice_clip_upload_device_valid("kitchen-echo.2"), "device name");
    CHECK(!le_voice_clip_upload_device_valid("kitchen/echo"), "device slash");

    CHECK(le_voice_clip_upload_load(directory, &upload) == 0 && !upload.url[0] &&
          !upload.token_set && !upload.delete_after, "uploads default off");
    CHECK(le_voice_clip_write_id(directory, LE_VOICE_CLIP_KIND_WAKE, samples, 160, 1700001000LL,
                                 id, sizeof(id)) == 1 && !strncmp(id, "wake-1700001000-", 16),
          "write reports the stored id");
    ids[0] = id;
    CHECK(le_voice_clip_upload_send(directory, ids, 1) == 0, "nothing is sent while off");

    snprintf(upload.url, sizeof(upload.url), "http://127.0.0.1:9/clips");
    snprintf(upload.device, sizeof(upload.device), "kitchen");
    upload.delete_after = 0;
    CHECK(le_voice_clip_upload_save(directory, &upload) == 0, "save upload settings");
    CHECK(le_voice_clip_upload_token_save(directory, "s3cret-token") == 0, "save token");
    snprintf(path, sizeof(path), "%s/upload-token", directory);
    CHECK(stat(path, &info) == 0 && (info.st_mode & 0777) == 0600, "token file is 0600");
    CHECK(read_text(path, text, sizeof(text)) == 0 &&
          strstr(text, "Authorization: Bearer s3cret-token"), "token kept as a curl header");
    memset(&upload, 0, sizeof(upload));
    CHECK(le_voice_clip_upload_load(directory, &upload) == 0 &&
          !strcmp(upload.url, "http://127.0.0.1:9/clips") && !strcmp(upload.device, "kitchen") &&
          upload.token_set, "upload settings round trip");

    snprintf(script, sizeof(script), "%s-curl", directory);
    snprintf(log, sizeof(log), "%s-curl.log", directory);
    (void)unlink(log);
    fake_curl(script, log, 0);
    setenv("LIBREECHO_VOICE_CLIP_CURL", script, 1);
    CHECK(le_voice_clip_upload_send(directory, ids, 1) == 1, "send starts");
    CHECK(wait_status(directory, &status, 1) == 0 && status.sent == 1 && status.failed == 0 &&
          status.last_error == 0 && status.last_success > 0, "upload status records success");
    CHECK(read_text(log, text, sizeof(text)) == 0, "curl ran");
    {
        char want_id[64], want_file[96];

        snprintf(want_id, sizeof(want_id), "id=%s\n", id);
        snprintf(want_file, sizeof(want_file), ";type=audio/wav;filename=%s.wav", id);
    CHECK(strstr(text, want_id) && strstr(text, "kind=wake\n") &&
          strstr(text, "device=kitchen\n") && strstr(text, "X-LibreEcho-Device: kitchen\n") &&
          strstr(text, "--config\n") && strstr(text, "http://127.0.0.1:9/clips\n") &&
          strstr(text, want_file),
          "curl gets the clip, its id, kind and device");
    }
    CHECK(!strstr(text, "s3cret-token"), "the token never appears in argv");
    CHECK(le_voice_clip_path(directory, id, path, sizeof(path)) == 0, "clip kept without delete_after");

    (void)unlink(log);
    fake_curl(script, log, 22);
    CHECK(le_voice_clip_upload_send(directory, ids, 1) == 1, "send starts again");
    {
        int i;

        for (i = 0; i < 100; ++i) {
            struct timespec pause = {0, 50000000L};

            (void)le_voice_clip_upload_status_load(directory, &status);
            if (status.failed == 1)
                break;
            nanosleep(&pause, NULL);
        }
    }
    CHECK(status.failed == 1 && status.sent == 0 && status.last_error == 22 &&
          status.last_success > 0, "a refusal is recorded and keeps the last success");

    (void)unlink(log);
    fake_curl(script, log, 0);
    upload.delete_after = 1;
    CHECK(le_voice_clip_upload_save(directory, &upload) == 0, "turn on delete_after");
    CHECK(le_voice_clip_upload_send(directory, ids, 1) == 1, "send with delete_after");
    {
        int i;

        for (i = 0; i < 100 && le_voice_clip_path(directory, id, path, sizeof(path)) == 0; ++i) {
            struct timespec pause = {0, 50000000L};

            nanosleep(&pause, NULL);
        }
    }
    CHECK(le_voice_clip_path(directory, id, path, sizeof(path)) != 0, "sent clip deleted");

    CHECK(le_voice_clip_upload_token_save(directory, "") == 0, "forget token");
    CHECK(le_voice_clip_upload_load(directory, &upload) == 0 && !upload.token_set, "token gone");
    upload.url[0] = '\0';
    CHECK(le_voice_clip_upload_save(directory, &upload) == 0 &&
          le_voice_clip_upload_send(directory, ids, 1) == 0, "empty url turns uploads off");
    unsetenv("LIBREECHO_VOICE_CLIP_CURL");
    (void)unlink(script);
    (void)unlink(log);
}

int main(void)
{
    make_root();
    test_id_validation();
    test_directory_override();
    test_missing_directory_lists_empty();
    test_settings_default_off(root);
    test_write_read_delete(root);
    test_retention_bounds(root);
    test_wake_setting(root);
    test_labels(root);
    test_labelled_kept_longest(root);
    test_upload(root);
    remove_tree(root);
    if (failures) {
        fprintf(stderr, "voice clip store: %d failure(s)\n", failures);
        return 1;
    }
    printf("voice clip store: ok\n");
    return 0;
}
