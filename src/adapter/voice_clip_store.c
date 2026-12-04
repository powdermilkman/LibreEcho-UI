#define _POSIX_C_SOURCE 200809L
#include "voice_clip_store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CLIP_EXTENSION ".wav"
#define CLIP_EXTENSION_BYTES 4U
#define SETTINGS_NAME "settings"
#define SETTINGS_TEMP ".settings.tmp"
#define CLIP_WAV_HEADER_BYTES 44U
#define CLIP_DIRECTORY_MAX 224U

static unsigned int clip_sequence;

const char *le_voice_clip_directory(void)
{
    const char *value = getenv(LE_VOICE_CLIP_ENV);

    return value && value[0] ? value : LE_VOICE_CLIP_DEFAULT_DIR;
}

static int directory_valid(const char *directory)
{
    return directory && directory[0] &&
           strlen(directory) < CLIP_DIRECTORY_MAX;
}

static int path_join(char *out, size_t size, const char *directory,
                     const char *name)
{
    int written;

    if (!directory_valid(directory) || !name)
        return -1;
    written = snprintf(out, size, "%s/%s", directory, name);
    return written < 0 || (size_t)written >= size ? -1 : 0;
}

static int ensure_directory(const char *directory)
{
    struct stat info;

    if (stat(directory, &info) == 0)
        return S_ISDIR(info.st_mode) ? 0 : -1;
    if (errno != ENOENT)
        return -1;
    /* Only the final component is created; the parent must already exist,
     * so a mistyped override cannot silently build a tree elsewhere. */
    if (mkdir(directory, 0700) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int write_all(int fd, const void *data, size_t length)
{
    const unsigned char *cursor = data;

    while (length > 0) {
        ssize_t written = write(fd, cursor, length);

        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return -1;
        cursor += (size_t)written;
        length -= (size_t)written;
    }
    return 0;
}

/* Strict canonical shape: "<kind>-<10 digits>-<4 digits>", kind [a-z]{1,8}.
 * Anything else, including separators or dots, is rejected before any path is
 * built from it. */
static int parse_id(const char *id, char *kind, long long *created,
                    unsigned long *sequence)
{
    size_t length, kind_length, i;
    const char *dash;
    unsigned long long seconds = 0, number = 0;

    if (!id)
        return 0;
    length = strlen(id);
    if (length == 0 || length >= LE_VOICE_CLIP_ID_MAX)
        return 0;
    dash = strchr(id, '-');
    if (!dash)
        return 0;
    kind_length = (size_t)(dash - id);
    if (kind_length == 0 || kind_length >= LE_VOICE_CLIP_KIND_MAX)
        return 0;
    for (i = 0; i < kind_length; ++i) {
        if (id[i] < 'a' || id[i] > 'z')
            return 0;
    }
    if (length != kind_length + 1U + 10U + 1U + 4U)
        return 0;
    if (dash[1 + 10] != '-')
        return 0;
    for (i = 0; i < 10; ++i) {
        char digit = dash[1 + i];

        if (digit < '0' || digit > '9')
            return 0;
        seconds = seconds * 10U + (unsigned)(digit - '0');
    }
    for (i = 0; i < 4; ++i) {
        char digit = dash[1 + 10 + 1 + i];

        if (digit < '0' || digit > '9')
            return 0;
        number = number * 10U + (unsigned)(digit - '0');
    }
    if (kind) {
        memcpy(kind, id, kind_length);
        kind[kind_length] = '\0';
    }
    if (created)
        *created = (long long)seconds;
    if (sequence)
        *sequence = (unsigned long)number;
    return 1;
}

int le_voice_clip_id_valid(const char *id)
{
    return parse_id(id, NULL, NULL, NULL);
}

static int clip_name_from(const char *id, char *name, size_t size)
{
    int written = snprintf(name, size, "%s%s", id, CLIP_EXTENSION);

    return written < 0 || (size_t)written >= size ? -1 : 0;
}

static int compare_entries(const void *left, const void *right)
{
    const struct le_voice_clip_entry *a = left;
    const struct le_voice_clip_entry *b = right;

    if (a->created != b->created)
        return a->created < b->created ? -1 : 1;
    if (a->sequence != b->sequence)
        return a->sequence < b->sequence ? -1 : 1;
    return 0;
}

int le_voice_clip_settings_load(const char *directory,
                                struct le_voice_clip_settings *settings)
{
    char path[CLIP_DIRECTORY_MAX + 16];
    char text[48];
    FILE *file;
    size_t length;

    if (!settings)
        return -1;
    settings->near_miss_enabled = 0;
    settings->wake_enabled = 0;
    if (path_join(path, sizeof(path), directory, SETTINGS_NAME) != 0)
        return 0;
    file = fopen(path, "r");
    if (!file)
        return 0;
    length = fread(text, 1, sizeof(text) - 1U, file);
    fclose(file);
    text[length] = '\0';
    /* One "key=0|1" line per setting; an older file holds only near_miss. */
    settings->near_miss_enabled = strncmp(text, "near_miss=1\n", 12) == 0;
    settings->wake_enabled = strstr(text, "\nwake=1\n") != NULL;
    return 0;
}

int le_voice_clip_settings_save(const char *directory,
                                const struct le_voice_clip_settings *settings)
{
    char path[CLIP_DIRECTORY_MAX + 16], temporary[CLIP_DIRECTORY_MAX + 24];
    int fd;

    if (!settings || ensure_directory(directory) != 0)
        return -1;
    if (path_join(path, sizeof(path), directory, SETTINGS_NAME) != 0 ||
        path_join(temporary, sizeof(temporary), directory, SETTINGS_TEMP) != 0)
        return -1;
    char text[32];

    snprintf(text, sizeof(text), "near_miss=%d\nwake=%d\n",
             settings->near_miss_enabled ? 1 : 0, settings->wake_enabled ? 1 : 0);
    (void)unlink(temporary);
    fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
              0600);
    if (fd < 0)
        return -1;
    if (write_all(fd, text, strlen(text)) != 0 || fsync(fd) != 0) {
        close(fd);
        (void)unlink(temporary);
        return -1;
    }
    if (close(fd) != 0 || rename(temporary, path) != 0) {
        (void)unlink(temporary);
        return -1;
    }
    return 0;
}

int le_voice_clip_list(const char *directory, struct le_voice_clip_entry *entries,
                       unsigned capacity, unsigned *total_bytes)
{
    DIR *dir;
    struct dirent *item;
    unsigned count = 0;
    unsigned long bytes = 0;

    if (!entries || !total_bytes || !directory_valid(directory))
        return -1;
    *total_bytes = 0;
    dir = opendir(directory);
    if (!dir)
        return errno == ENOENT ? 0 : -1;
    while ((item = readdir(dir)) != NULL && count < capacity) {
        struct le_voice_clip_entry *entry = &entries[count];
        char name[LE_VOICE_CLIP_ID_MAX + CLIP_EXTENSION_BYTES + 1U];
        char path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
        char stem[LE_VOICE_CLIP_ID_MAX];
        size_t length = strlen(item->d_name);
        struct stat info;

        if (length <= CLIP_EXTENSION_BYTES || length >= sizeof(stem) + CLIP_EXTENSION_BYTES)
            continue;
        if (strcmp(item->d_name + length - CLIP_EXTENSION_BYTES, CLIP_EXTENSION) != 0)
            continue;
        memcpy(stem, item->d_name, length - CLIP_EXTENSION_BYTES);
        stem[length - CLIP_EXTENSION_BYTES] = '\0';
        if (!parse_id(stem, entry->kind, &entry->created, &entry->sequence))
            continue;
        if (snprintf(name, sizeof(name), "%s", item->d_name) < 0 ||
            path_join(path, sizeof(path), directory, name) != 0)
            continue;
        if (lstat(path, &info) != 0 || !S_ISREG(info.st_mode))
            continue;
        memcpy(entry->id, stem, sizeof(entry->id));
        entry->bytes = (unsigned long)info.st_size;
        bytes += entry->bytes;
        ++count;
    }
    closedir(dir);
    qsort(entries, count, sizeof(entries[0]), compare_entries);
    *total_bytes = (unsigned)(bytes > 0xffffffffUL ? 0xffffffffUL : bytes);
    return (int)count;
}

int le_voice_clip_path(const char *directory, const char *id,
                       char *path, size_t size)
{
    char name[LE_VOICE_CLIP_ID_MAX + CLIP_EXTENSION_BYTES + 1U];
    struct stat info;

    if (!le_voice_clip_id_valid(id) || clip_name_from(id, name, sizeof(name)) != 0 ||
        path_join(path, size, directory, name) != 0)
        return -1;
    if (lstat(path, &info) != 0 || !S_ISREG(info.st_mode))
        return -1;
    return 0;
}

int le_voice_clip_delete(const char *directory, const char *id)
{
    char name[LE_VOICE_CLIP_ID_MAX + CLIP_EXTENSION_BYTES + 1U];
    char path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
    struct stat info;

    if (!le_voice_clip_id_valid(id) || clip_name_from(id, name, sizeof(name)) != 0 ||
        path_join(path, sizeof(path), directory, name) != 0)
        return -1;
    if (lstat(path, &info) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(info.st_mode))
        return -1;
    return unlink(path) == 0 ? 1 : -1;
}

int le_voice_clip_kind_labelled(const char *kind)
{
    return kind && (!strcmp(kind, LE_VOICE_CLIP_KIND_POSITIVE) ||
                    !strcmp(kind, LE_VOICE_CLIP_KIND_NEGATIVE));
}

int le_voice_clip_label(const char *directory, const char *id,
                        const char *label, char *new_id, size_t new_id_size)
{
    char kind[LE_VOICE_CLIP_KIND_MAX];
    char target[LE_VOICE_CLIP_ID_MAX];
    char from_name[LE_VOICE_CLIP_ID_MAX + CLIP_EXTENSION_BYTES + 1U];
    char to_name[LE_VOICE_CLIP_ID_MAX + CLIP_EXTENSION_BYTES + 1U];
    char from[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
    char to[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
    long long created;
    unsigned long sequence;
    struct stat info;
    int written;

    if (!new_id || new_id_size == 0 || !le_voice_clip_kind_labelled(label) ||
        !parse_id(id, kind, &created, &sequence))
        return -1;
    written = snprintf(target, sizeof(target), "%s-%010lld-%04lu", label,
                       created, sequence);
    if (written < 0 || (size_t)written >= sizeof(target) ||
        (size_t)written >= new_id_size)
        return -1;
    if (clip_name_from(id, from_name, sizeof(from_name)) != 0 ||
        clip_name_from(target, to_name, sizeof(to_name)) != 0 ||
        path_join(from, sizeof(from), directory, from_name) != 0 ||
        path_join(to, sizeof(to), directory, to_name) != 0)
        return -1;
    if (lstat(from, &info) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISREG(info.st_mode))
        return -1;
    if (strcmp(kind, label) != 0) {
        /* Never replace a different clip that already holds the name. */
        if (lstat(to, &info) == 0 || errno != ENOENT)
            return -1;
        if (rename(from, to) != 0)
            return -1;
    }
    memcpy(new_id, target, (size_t)written + 1U);
    return 1;
}

/* List, clear and write share a scratch array and are therefore not
 * reentrant. Each caller is one thread: the web API and the wake worker. */
int le_voice_clip_clear(const char *directory)
{
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    unsigned total = 0;
    int listed, i, removed = 0;

    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    if (listed < 0)
        return -1;
    for (i = 0; i < listed; ++i) {
        if (le_voice_clip_delete(directory, entries[i].id) == 1)
            ++removed;
    }
    return removed;
}

int le_voice_clip_write(const char *directory, const char *kind,
                        const int16_t *samples, size_t count, long long now)
{
    return le_voice_clip_write_id(directory, kind, samples, count, now, NULL, 0);
}

int le_voice_clip_write_id(const char *directory, const char *kind,
                           const int16_t *samples, size_t count, long long now,
                           char *stored_id, size_t stored_id_size)
{
    static struct le_voice_clip_entry entries[LE_VOICE_CLIP_LIST_MAX];
    unsigned long long new_bytes;
    unsigned total = 0, remaining;
    unsigned attempt;
    int listed, i, pass, fd = -1;
    char id[LE_VOICE_CLIP_ID_MAX], final_name[LE_VOICE_CLIP_ID_MAX + CLIP_EXTENSION_BYTES + 1U];
    char final_path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
    char temp_path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 16U];
    unsigned char header[CLIP_WAV_HEADER_BYTES];
    size_t kind_length;

    if (!kind || !samples || count == 0 || count > LE_VOICE_CLIP_MAX_SAMPLES)
        return -1;
    kind_length = strlen(kind);
    if (kind_length == 0 || kind_length >= LE_VOICE_CLIP_KIND_MAX)
        return -1;
    for (i = 0; i < (int)kind_length; ++i) {
        if (kind[i] < 'a' || kind[i] > 'z')
            return -1;
    }
    if (now < 0 || now > 9999999999LL || ensure_directory(directory) != 0)
        return -1;

    new_bytes = CLIP_WAV_HEADER_BYTES + (unsigned long long)count * 2ULL;
    if (new_bytes > LE_VOICE_CLIP_MAX_BYTES)
        return -1;

    /* Retention first: until the new clip fits both bounds, evict the oldest
     * unlabelled clip, then, only when none is left, the oldest labelled one. */
    listed = le_voice_clip_list(directory, entries, LE_VOICE_CLIP_LIST_MAX, &total);
    if (listed < 0)
        return -1;
    remaining = (unsigned)listed;
    for (pass = 0; pass < 2; ++pass) {
        for (i = 0; i < listed &&
                    (remaining >= LE_VOICE_CLIP_MAX_COUNT ||
                     (unsigned long long)total + new_bytes > LE_VOICE_CLIP_MAX_BYTES);
             ++i) {
            if (!entries[i].id[0] ||
                (pass == 0 && le_voice_clip_kind_labelled(entries[i].kind)))
                continue;
            if (le_voice_clip_delete(directory, entries[i].id) == 1) {
                total -= (unsigned)entries[i].bytes;
                --remaining;
            }
            entries[i].id[0] = '\0';
        }
    }

    for (attempt = 0; attempt < 10000U && fd < 0; ++attempt) {
        struct stat info;

        clip_sequence = (clip_sequence + 1U) % 10000U;
        if (snprintf(id, sizeof(id), "%s-%010lld-%04u", kind, now,
                     clip_sequence) < 0)
            return -1;
        if (clip_name_from(id, final_name, sizeof(final_name)) != 0 ||
            path_join(final_path, sizeof(final_path), directory, final_name) != 0 ||
            snprintf(temp_path, sizeof(temp_path), "%s/.%s.tmp", directory, id) >=
                (int)sizeof(temp_path))
            return -1;
        if (lstat(final_path, &info) == 0)
            continue;
        fd = open(temp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0 && errno != EEXIST)
            return -1;
    }
    if (fd < 0)
        return -1;

    le_voice_clip_wav_header(header, count);
    if (write_all(fd, header, sizeof(header)) != 0 ||
        write_all(fd, samples, count * sizeof(samples[0])) != 0 ||
        fsync(fd) != 0) {
        close(fd);
        (void)unlink(temp_path);
        return -1;
    }
    if (close(fd) != 0 || rename(temp_path, final_path) != 0) {
        (void)unlink(temp_path);
        return -1;
    }
    if (stored_id && stored_id_size > strlen(id))
        memcpy(stored_id, id, strlen(id) + 1U);
    return 1;
}

void le_voice_clip_wav_header(unsigned char header[44], size_t count)
{
    unsigned long data_bytes = (unsigned long)(count * 2U);
    unsigned long riff_bytes = 36UL + data_bytes;
    unsigned long rate = LE_VOICE_CLIP_SAMPLE_RATE;
    unsigned long byte_rate = rate * 2UL;

    memcpy(header, "RIFF", 4);
    header[4] = (unsigned char)(riff_bytes & 0xffU);
    header[5] = (unsigned char)((riff_bytes >> 8) & 0xffU);
    header[6] = (unsigned char)((riff_bytes >> 16) & 0xffU);
    header[7] = (unsigned char)((riff_bytes >> 24) & 0xffU);
    memcpy(header + 8, "WAVEfmt ", 8);
    header[16] = 16; header[17] = 0; header[18] = 0; header[19] = 0;
    header[20] = 1; header[21] = 0;           /* PCM */
    header[22] = 1; header[23] = 0;           /* mono */
    header[24] = (unsigned char)(rate & 0xffU);
    header[25] = (unsigned char)((rate >> 8) & 0xffU);
    header[26] = 0; header[27] = 0;
    header[28] = (unsigned char)(byte_rate & 0xffU);
    header[29] = (unsigned char)((byte_rate >> 8) & 0xffU);
    header[30] = (unsigned char)((byte_rate >> 16) & 0xffU);
    header[31] = (unsigned char)((byte_rate >> 24) & 0xffU);
    header[32] = 2; header[33] = 0;           /* block align */
    header[34] = 16; header[35] = 0;          /* bits per sample */
    memcpy(header + 36, "data", 4);
    header[40] = (unsigned char)(data_bytes & 0xffU);
    header[41] = (unsigned char)((data_bytes >> 8) & 0xffU);
    header[42] = (unsigned char)((data_bytes >> 16) & 0xffU);
    header[43] = (unsigned char)((data_bytes >> 24) & 0xffU);
}

/* ---- upload to an owner-chosen server ---- */

#define UPLOAD_NAME "upload"
#define UPLOAD_TOKEN_NAME "upload-token"
#define UPLOAD_STATUS_NAME "upload-status"
#define UPLOAD_PENDING_NAME "upload-pending"
#define UPLOAD_LOCK_NAME "upload-lock"
#define UPLOAD_PENDING_BYTES (LE_VOICE_CLIP_LIST_MAX * LE_VOICE_CLIP_ID_MAX)
#define UPLOAD_CURL_DEFAULT "/usr/bin/curl"
#define UPLOAD_CA_TRUST "/data/libreecho/config/trust-bundle.pem"
#define UPLOAD_CA_SYSTEM "/etc/ssl/certs/ca-certificates.crt"

/* Atomic mode-0600 replace of directory/name with text. */
static int write_small_file(const char *directory, const char *name,
                            const char *text, size_t length)
{
    char path[CLIP_DIRECTORY_MAX + 24], temporary[CLIP_DIRECTORY_MAX + 32];
    char temp_name[24];
    int fd;

    if (snprintf(temp_name, sizeof(temp_name), ".%s.tmp", name) >= (int)sizeof(temp_name) ||
        path_join(path, sizeof(path), directory, name) != 0 ||
        path_join(temporary, sizeof(temporary), directory, temp_name) != 0)
        return -1;
    (void)unlink(temporary);
    fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    if (write_all(fd, text, length) != 0 || fsync(fd) != 0) {
        close(fd);
        (void)unlink(temporary);
        return -1;
    }
    if (close(fd) != 0 || rename(temporary, path) != 0) {
        (void)unlink(temporary);
        return -1;
    }
    return 0;
}

static int read_small_file(const char *directory, const char *name, char *text,
                           size_t size)
{
    char path[CLIP_DIRECTORY_MAX + 24];
    FILE *file;
    size_t length;

    text[0] = '\0';
    if (path_join(path, sizeof(path), directory, name) != 0)
        return -1;
    file = fopen(path, "r");
    if (!file)
        return -1;
    length = fread(text, 1, size - 1U, file);
    fclose(file);
    text[length] = '\0';
    return 0;
}

/* The value after "key=" on its own line, copied up to the newline. */
static int line_value(const char *text, const char *key, char *out, size_t size)
{
    size_t key_length = strlen(key);
    const char *line = text;

    while (line && *line) {
        if (!strncmp(line, key, key_length) && line[key_length] == '=') {
            const char *value = line + key_length + 1;
            size_t length = strcspn(value, "\n");

            if (length >= size)
                return -1;
            memcpy(out, value, length);
            out[length] = '\0';
            return 0;
        }
        line = strchr(line, '\n');
        if (line)
            ++line;
    }
    return -1;
}

static int all_chars_in(const char *text, size_t min, size_t max, const char *extra)
{
    size_t length = text ? strlen(text) : 0, i;

    if (length < min || length > max)
        return 0;
    for (i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];

        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || strchr(extra, c)))
            return 0;
    }
    return 1;
}

int le_voice_clip_upload_url_valid(const char *url)
{
    const char *host;
    size_t length, i;

    if (!url)
        return 0;
    length = strlen(url);
    if (length >= LE_VOICE_CLIP_UPLOAD_URL_MAX)
        return 0;
    if (!strncmp(url, "http://", 7))
        host = url + 7;
    else if (!strncmp(url, "https://", 8))
        host = url + 8;
    else
        return 0;
    if (!*host || *host == '/' || *host == ':' || *host == '@')
        return 0;
    for (i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)url[i];

        if (c <= ' ' || c >= 0x7f || c == '"' || c == '\'' || c == '\\' || c == '`')
            return 0;
    }
    return 1;
}

int le_voice_clip_upload_token_valid(const char *token)
{
    return all_chars_in(token, 1, LE_VOICE_CLIP_UPLOAD_TOKEN_MAX - 1U, "._~+/=-");
}

int le_voice_clip_upload_device_valid(const char *device)
{
    return all_chars_in(device, 1, LE_VOICE_CLIP_DEVICE_MAX - 1U, "._-");
}

int le_voice_clip_upload_load(const char *directory, struct le_voice_clip_upload *upload)
{
    char text[LE_VOICE_CLIP_UPLOAD_URL_MAX + LE_VOICE_CLIP_DEVICE_MAX + 64];
    char path[CLIP_DIRECTORY_MAX + 24], flag[4];

    if (!upload)
        return -1;
    memset(upload, 0, sizeof(*upload));
    if (read_small_file(directory, UPLOAD_NAME, text, sizeof(text)) == 0) {
        if (line_value(text, "url", upload->url, sizeof(upload->url)) != 0 ||
            !le_voice_clip_upload_url_valid(upload->url))
            upload->url[0] = '\0';
        if (line_value(text, "device", upload->device, sizeof(upload->device)) != 0 ||
            !le_voice_clip_upload_device_valid(upload->device))
            upload->device[0] = '\0';
        upload->delete_after = line_value(text, "delete_after", flag, sizeof(flag)) == 0 &&
                               !strcmp(flag, "1");
    }
    upload->token_set = path_join(path, sizeof(path), directory, UPLOAD_TOKEN_NAME) == 0 &&
                        access(path, F_OK) == 0;
    return 0;
}

int le_voice_clip_upload_save(const char *directory, const struct le_voice_clip_upload *upload)
{
    char text[LE_VOICE_CLIP_UPLOAD_URL_MAX + LE_VOICE_CLIP_DEVICE_MAX + 64];
    int length;

    if (!upload || ensure_directory(directory) != 0 ||
        (upload->url[0] && !le_voice_clip_upload_url_valid(upload->url)) ||
        (upload->device[0] && !le_voice_clip_upload_device_valid(upload->device)))
        return -1;
    length = snprintf(text, sizeof(text), "url=%s\ndevice=%s\ndelete_after=%d\n",
                      upload->url, upload->device, upload->delete_after ? 1 : 0);
    if (length < 0 || (size_t)length >= sizeof(text))
        return -1;
    if (!upload->url[0]) {
        char path[CLIP_DIRECTORY_MAX + 24];

        /* Uploads off: forget the queue too, so nothing is sent later. */
        if (path_join(path, sizeof(path), directory, UPLOAD_PENDING_NAME) == 0)
            (void)unlink(path);
    }
    return write_small_file(directory, UPLOAD_NAME, text, (size_t)length);
}

int le_voice_clip_upload_token_save(const char *directory, const char *token)
{
    char text[LE_VOICE_CLIP_UPLOAD_TOKEN_MAX + 48], path[CLIP_DIRECTORY_MAX + 24];
    int length;

    if (!token || ensure_directory(directory) != 0)
        return -1;
    if (!token[0]) {
        if (path_join(path, sizeof(path), directory, UPLOAD_TOKEN_NAME) != 0)
            return -1;
        return unlink(path) == 0 || errno == ENOENT ? 0 : -1;
    }
    if (!le_voice_clip_upload_token_valid(token))
        return -1;
    /* curl --config syntax; the token's character set needs no escaping. */
    length = snprintf(text, sizeof(text), "header = \"Authorization: Bearer %s\"\n", token);
    if (length < 0 || (size_t)length >= sizeof(text))
        return -1;
    return write_small_file(directory, UPLOAD_TOKEN_NAME, text, (size_t)length);
}

/*
 * The queue: ids of clips the server has not taken yet, one per line, so a
 * trainer that is away (a laptop taken to work) gets them when it is back.
 */
typedef char upload_id[LE_VOICE_CLIP_ID_MAX];

static int pending_has(upload_id *ids, unsigned count, const char *id)
{
    unsigned i;

    for (i = 0; i < count; ++i)
        if (!strcmp(ids[i], id))
            return 1;
    return 0;
}

/* Adds id unless it is already there or the list is full. */
static void pending_add(upload_id *ids, unsigned *count, const char *id)
{
    if (*count < LE_VOICE_CLIP_LIST_MAX && le_voice_clip_id_valid(id) && !pending_has(ids, *count, id))
        snprintf(ids[(*count)++], LE_VOICE_CLIP_ID_MAX, "%s", id);
}

/* Appends the saved queue to ids. */
static void pending_load(const char *directory, upload_id *ids, unsigned *count)
{
    char *text = malloc(UPLOAD_PENDING_BYTES + 1U), *line, *save = NULL;

    if (!text)
        return;
    if (read_small_file(directory, UPLOAD_PENDING_NAME, text, UPLOAD_PENDING_BYTES + 1U) == 0)
        for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
            pending_add(ids, count, line);
    free(text);
}

static void pending_save(const char *directory, upload_id *ids, unsigned count)
{
    char *text, path[CLIP_DIRECTORY_MAX + 24];
    size_t used = 0;
    unsigned i;

    if (!count) {
        if (path_join(path, sizeof(path), directory, UPLOAD_PENDING_NAME) == 0)
            (void)unlink(path);
        return;
    }
    text = malloc(UPLOAD_PENDING_BYTES + 1U);
    if (!text)
        return;
    for (i = 0; i < count; ++i) {
        size_t length = strlen(ids[i]);

        memcpy(text + used, ids[i], length);
        used += length;
        text[used++] = '\n';
    }
    (void)write_small_file(directory, UPLOAD_PENDING_NAME, text, used);
    free(text);
}

unsigned le_voice_clip_upload_pending(const char *directory)
{
    upload_id *ids = calloc(LE_VOICE_CLIP_LIST_MAX, sizeof(*ids));
    unsigned count = 0, i, present = 0;
    char path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];

    if (!ids)
        return 0;
    pending_load(directory, ids, &count);
    for (i = 0; i < count; ++i)
        present += le_voice_clip_path(directory, ids[i], path, sizeof(path)) == 0;
    free(ids);
    return present;
}

int le_voice_clip_upload_status_load(const char *directory,
                                     struct le_voice_clip_upload_status *status)
{
    char text[256], value[24];

    if (!status)
        return -1;
    memset(status, 0, sizeof(*status));
    if (read_small_file(directory, UPLOAD_STATUS_NAME, text, sizeof(text)) != 0)
        return 0;
    if (line_value(text, "last_success", value, sizeof(value)) == 0)
        status->last_success = atoll(value);
    if (line_value(text, "last_attempt", value, sizeof(value)) == 0)
        status->last_attempt = atoll(value);
    if (line_value(text, "last_error", value, sizeof(value)) == 0)
        status->last_error = atoi(value);
    if (line_value(text, "sent", value, sizeof(value)) == 0)
        status->sent = (unsigned)strtoul(value, NULL, 10);
    if (line_value(text, "failed", value, sizeof(value)) == 0)
        status->failed = (unsigned)strtoul(value, NULL, 10);
    status->pending = le_voice_clip_upload_pending(directory);
    return 0;
}

/* One prepared curl run; every string is built before the fork. */
struct upload_job {
    char id[LE_VOICE_CLIP_ID_MAX];
    int result; /* 0 not tried, 1 sent, 2 failed, 3 gone */
    char path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
    char body[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 16U];
    char name[LE_VOICE_CLIP_ID_MAX + 40U];
    char clip[LE_VOICE_CLIP_ID_MAX + 24U];
    char kind[LE_VOICE_CLIP_KIND_MAX + 24U];
    char event[48];
};

/*
 * The event a trainer files the clip under (Tater's X-Event-Type): a near miss
 * is a close miss, a "not the wake word" label a false trigger, and an
 * accepted or confirmed wake a wake.
 */
static const char *upload_event(const char *kind)
{
    if (!strcmp(kind, LE_VOICE_CLIP_KIND_NEAR))
        return "close_miss";
    if (!strcmp(kind, LE_VOICE_CLIP_KIND_NEGATIVE))
        return "false_trigger";
    return "wake";
}

/*
 * A bare server address (no path, or "/") is a microWakeWord trainer such as
 * Tater's, which takes device clips at /api/upload_captured_audio_raw.
 */
#define UPLOAD_TRAINER_PATH "/api/upload_captured_audio_raw"
static int upload_target(const char *url, char *out, size_t size)
{
    const char *host = strstr(url, "://");
    const char *path = host ? strchr(host + 3, '/') : NULL;
    int length;

    if (!host)
        return -1;
    if (!path)
        length = snprintf(out, size, "%s%s", url, UPLOAD_TRAINER_PATH);
    else if (!strcmp(path, "/"))
        length = snprintf(out, size, "%.*s%s", (int)(path - url), url, UPLOAD_TRAINER_PATH);
    else
        length = snprintf(out, size, "%s", url);
    return length < 0 || (size_t)length >= size ? -1 : 0;
}

static const char *upload_ca(void)
{
    const char *env = getenv("LIBREECHO_VOICE_CLIP_CA");

    if (env && env[0])
        return env;
    return access(UPLOAD_CA_TRUST, R_OK) == 0 ? UPLOAD_CA_TRUST : UPLOAD_CA_SYSTEM;
}

static void upload_device_name(const struct le_voice_clip_upload *upload, char *out, size_t size)
{
    char host[64];
    size_t i, used = 0;

    if (upload->device[0]) {
        snprintf(out, size, "%s", upload->device);
        return;
    }
    if (gethostname(host, sizeof(host)) != 0)
        host[0] = '\0';
    host[sizeof(host) - 1] = '\0';
    for (i = 0; host[i] && used + 1 < size && used < LE_VOICE_CLIP_DEVICE_MAX - 1U; ++i) {
        char c = host[i];

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-')
            out[used++] = c;
    }
    out[used] = '\0';
    if (!used)
        snprintf(out, size, "echo");
}

/* curl exit codes that mean the server is not there at all. */
static int upload_unreachable(int code)
{
    return code == 6 || code == 7 || code == 28;
}

/*
 * Runs in the detached grandchild, one batch at a time: one curl per clip,
 * then the queue and the status file. Once the server is unreachable the rest
 * of the batch waits in the queue instead of each timing out.
 */
static void upload_run(const char *directory, struct upload_job *jobs, unsigned count,
                       char *const *base_argv, const int *slots, int delete_after,
                       long long previous_success)
{
    char *argv[48];
    char text[160], lock_path[CLIP_DIRECTORY_MAX + 24];
    unsigned i, sent = 0, failed = 0, queued = 0;
    int last_error = 0, length, lock_fd = -1, away = 0;
    long long last_success = previous_success;
    upload_id *queue;

    if (path_join(lock_path, sizeof(lock_path), directory, UPLOAD_LOCK_NAME) == 0)
        lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd >= 0) {
        struct flock lock;

        memset(&lock, 0, sizeof(lock));
        lock.l_type = F_WRLCK;
        lock.l_whence = SEEK_SET;
        while (fcntl(lock_fd, F_SETLKW, &lock) != 0 && errno == EINTR)
            ;
    }
    for (i = 0; base_argv[i]; ++i)
        argv[i] = base_argv[i];
    argv[i] = NULL;
    for (i = 0; i < count; ++i) {
        pid_t pid;
        int status = 0;

        if (access(jobs[i].path, R_OK) != 0) {
            jobs[i].result = 3; /* evicted, deleted or relabelled since it was queued */
            continue;
        }
        if (away) {
            jobs[i].result = 2;
            ++failed;
            continue;
        }
        argv[slots[0]] = (char *)jobs[i].body;
        argv[slots[1]] = (char *)jobs[i].name;
        argv[slots[2]] = (char *)jobs[i].clip;
        argv[slots[3]] = (char *)jobs[i].kind;
        argv[slots[4]] = (char *)jobs[i].event;
        pid = fork();
        if (pid == 0) {
            int null_fd = open("/dev/null", O_RDWR);

            if (null_fd >= 0) {
                (void)dup2(null_fd, STDIN_FILENO);
                (void)dup2(null_fd, STDOUT_FILENO);
            }
            execv(argv[0], argv);
            _exit(127);
        }
        if (pid < 0 || waitpid(pid, &status, 0) < 0) {
            jobs[i].result = 2;
            ++failed;
            last_error = 127;
            continue;
        }
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            jobs[i].result = 1;
            ++sent;
            last_success = (long long)time(NULL);
            if (delete_after)
                (void)unlink(jobs[i].path);
        } else {
            jobs[i].result = 2;
            ++failed;
            last_error = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
            away = upload_unreachable(last_error);
        }
    }
    /* The queue may have grown since this batch was built: merge into it. */
    queue = calloc(LE_VOICE_CLIP_LIST_MAX, sizeof(*queue));
    if (queue) {
        upload_id *kept = calloc(LE_VOICE_CLIP_LIST_MAX, sizeof(*kept));
        unsigned loaded = 0;

        pending_load(directory, queue, &loaded);
        if (kept) {
            for (i = 0; i < count; ++i)
                if (jobs[i].result == 2)
                    pending_add(kept, &queued, jobs[i].id);
            for (i = 0; i < loaded; ++i) {
                char path[CLIP_DIRECTORY_MAX + LE_VOICE_CLIP_ID_MAX + 8U];
                unsigned j;
                int done = 0;

                for (j = 0; j < count; ++j)
                    if (!strcmp(jobs[j].id, queue[i]) && jobs[j].result != 0)
                        done = 1;
                if (!done && le_voice_clip_path(directory, queue[i], path, sizeof(path)) == 0)
                    pending_add(kept, &queued, queue[i]);
            }
            pending_save(directory, kept, queued);
            free(kept);
        }
        free(queue);
    }
    length = snprintf(text, sizeof(text),
                      "last_success=%lld\nlast_attempt=%lld\nlast_error=%d\nsent=%u\nfailed=%u\n",
                      last_success, (long long)time(NULL), failed ? last_error : 0, sent, failed);
    if (length > 0 && (size_t)length < sizeof(text))
        (void)write_small_file(directory, UPLOAD_STATUS_NAME, text, (size_t)length);
    if (lock_fd >= 0)
        close(lock_fd);
}

int le_voice_clip_upload_send(const char *directory, const char *const *ids, unsigned count)
{
    struct le_voice_clip_upload upload;
    struct le_voice_clip_upload_status previous;
    struct upload_job *jobs;
    char curl[256], device[LE_VOICE_CLIP_DEVICE_MAX], device_header[LE_VOICE_CLIP_DEVICE_MAX + 24];
    char source_header[LE_VOICE_CLIP_DEVICE_MAX + 24], token_path[CLIP_DIRECTORY_MAX + 24];
    char ca[256], target[LE_VOICE_CLIP_UPLOAD_URL_MAX + sizeof(UPLOAD_TRAINER_PATH)];
    char *argv[48];
    const char *env;
    unsigned i, queued = 0, wanted = 0;
    int n = 0, slots[5];
    upload_id *all;
    pid_t child;

    if ((!ids && count) || le_voice_clip_upload_load(directory, &upload) != 0)
        return -1;
    if (!upload.url[0])
        return 0;
    if (upload_target(upload.url, target, sizeof(target)) != 0)
        return -1;
    /* These clips first, then whatever is still queued from before. */
    all = calloc(LE_VOICE_CLIP_LIST_MAX, sizeof(*all));
    if (!all)
        return -1;
    for (i = 0; i < count; ++i)
        if (ids[i])
            pending_add(all, &wanted, ids[i]);
    pending_load(directory, all, &wanted);
    if (!wanted) {
        free(all);
        return 0;
    }
    count = wanted;
    env = getenv("LIBREECHO_VOICE_CLIP_CURL");
    snprintf(curl, sizeof(curl), "%s", env && env[0] ? env : UPLOAD_CURL_DEFAULT);
    snprintf(ca, sizeof(ca), "%s", upload_ca());
    if (access(curl, X_OK) != 0 || !(jobs = calloc(count, sizeof(*jobs)))) {
        free(all);
        return -1;
    }
    for (i = 0; i < count; ++i) {
        char kind[LE_VOICE_CLIP_KIND_MAX];
        long long created;
        unsigned long sequence;
        struct upload_job *job = &jobs[queued];

        const char *id = all[i];

        if (!parse_id(id, kind, &created, &sequence) ||
            le_voice_clip_path(directory, id, job->path, sizeof(job->path)) != 0)
            continue;
        snprintf(job->id, sizeof(job->id), "%s", id);
        if (snprintf(job->body, sizeof(job->body), "@%s", job->path) >= (int)sizeof(job->body) ||
            snprintf(job->name, sizeof(job->name), "X-Original-Name: %s.wav", id) >= (int)sizeof(job->name) ||
            snprintf(job->clip, sizeof(job->clip), "X-LibreEcho-Clip: %s", id) >= (int)sizeof(job->clip) ||
            snprintf(job->kind, sizeof(job->kind), "X-LibreEcho-Kind: %s", kind) >= (int)sizeof(job->kind) ||
            snprintf(job->event, sizeof(job->event), "X-Event-Type: %s", upload_event(kind)) >= (int)sizeof(job->event))
            continue;
        ++queued;
    }
    free(all);
    if (!queued) {
        /* Everything queued is gone (deleted, relabelled, evicted). */
        pending_save(directory, NULL, 0);
        free(jobs);
        return 0;
    }
    upload_device_name(&upload, device, sizeof(device));
    snprintf(device_header, sizeof(device_header), "X-LibreEcho-Device: %s", device);
    snprintf(source_header, sizeof(source_header), "X-Source-Device: %s", device);
    (void)le_voice_clip_upload_status_load(directory, &previous);

    /* A raw WAV body with the clip's details in headers: the device's curl is
     * built without MIME support, so -F (multipart) fails with exit 27. The
     * header names match Tater's trainer (/api/upload_captured_audio_raw). */
    argv[n++] = curl;
    argv[n++] = "--silent";
    argv[n++] = "--show-error";
    argv[n++] = "--fail";
    argv[n++] = "--connect-timeout";
    argv[n++] = "10";
    argv[n++] = "--max-time";
    argv[n++] = "30";
    argv[n++] = "--proto";
    argv[n++] = "=http,https";
    argv[n++] = "--cacert";
    argv[n++] = ca;
    if (upload.token_set && path_join(token_path, sizeof(token_path), directory, UPLOAD_TOKEN_NAME) == 0) {
        argv[n++] = "--config";
        argv[n++] = token_path;
    }
    argv[n++] = "-H";
    argv[n++] = "Content-Type: audio/wav";
    argv[n++] = "-H";
    argv[n++] = "X-Audio-Format: wav";
    argv[n++] = "-H";
    argv[n++] = device_header;
    argv[n++] = "-H";
    argv[n++] = source_header;
    argv[n++] = "-H";
    slots[1] = n;
    argv[n++] = jobs[0].name;
    argv[n++] = "-H";
    slots[2] = n;
    argv[n++] = jobs[0].clip;
    argv[n++] = "-H";
    slots[3] = n;
    argv[n++] = jobs[0].kind;
    argv[n++] = "-H";
    slots[4] = n;
    argv[n++] = jobs[0].event;
    argv[n++] = "--data-binary";
    slots[0] = n;
    argv[n++] = jobs[0].body;
    argv[n++] = target;
    argv[n] = NULL;

    /* Double fork: the uploader is reparented to init, so neither waked nor
     * the web daemon has a child to reap or a network wait to sit through. */
    child = fork();
    if (child < 0) {
        free(jobs);
        return -1;
    }
    if (child == 0) {
        pid_t grandchild;

        (void)signal(SIGCHLD, SIG_DFL);
        grandchild = fork();
        if (grandchild == 0) {
            int fd;

            /* Drop inherited sockets and pipes: a slow upload must never keep
             * the daemon's listening socket or adapter links alive. */
            for (fd = 3; fd < 1024; ++fd)
                (void)close(fd);
            (void)setsid();
            upload_run(directory, jobs, queued, argv, slots, upload.delete_after,
                       previous.last_success);
            _exit(0);
        }
        _exit(grandchild < 0 ? 1 : 0);
    }
    free(jobs);
    {
        int status = 0;

        pid_t waited;

        while ((waited = waitpid(child, &status, 0)) < 0 && errno == EINTR)
            ;
        if (waited < 0)
            return errno == ECHILD ? 1 : -1; /* SIGCHLD ignored: auto-reaped */
        return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 1 : -1;
    }
}
