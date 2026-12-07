#include "wake_model_fetch.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "le_sha256.h"
#include "wake_model.h"

#define FETCH_MAX_SECONDS "120"

static int fail(char *reason, size_t size, int rc, const char *text)
{
    if (reason && size)
        snprintf(reason, size, "%s", text);
    return rc;
}

int le_wake_model_fetch_url_valid(const char *url)
{
    size_t length, i;

    if (!url)
        return 0;
    length = strlen(url);
    if (length >= LE_WAKE_MODEL_FETCH_URL_MAX)
        return 0;
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))
        return 0;
    if (length <= (url[4] == 's' ? 8U : 7U))
        return 0;
    for (i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)url[i];

        if (c <= 0x20 || c >= 0x7f)
            return 0;
    }
    return 1;
}

int le_wake_model_fetch_sha256_valid(const char *hex)
{
    size_t i;

    if (!hex || strlen(hex) != 64)
        return 0;
    for (i = 0; i < 64; ++i)
        if (!isxdigit((unsigned char)hex[i]))
            return 0;
    return 1;
}

/* curl writes the model to path; no shell, the URL is one argument after --. */
static int download(const char *curl, const char *url, const char *path)
{
    char limit[32];
    pid_t child;
    int status;

    snprintf(limit, sizeof(limit), "%lu", LE_WAKE_MODEL_MAX_BYTES);
    child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);

        if (null >= 0) {
            dup2(null, STDIN_FILENO);
            dup2(null, STDOUT_FILENO);
        }
        execl(curl, curl, "--fail", "--silent", "--show-error", "--location",
              "--proto", "=http,https", "--proto-redir", "=http,https",
              "--max-redirs", "3", "--max-filesize", limit,
              "--connect-timeout", "10", "--max-time", FETCH_MAX_SECONDS,
              "--output", path, "--", url, (char *)NULL);
        _exit(127);
    }
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    if (!WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

static unsigned char *read_all(const char *path, size_t *length)
{
    struct stat st;
    unsigned char *data;
    size_t used = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
        (unsigned long)st.st_size < LE_WAKE_MODEL_MIN_BYTES ||
        (unsigned long)st.st_size > LE_WAKE_MODEL_MAX_BYTES) {
        close(fd);
        return NULL;
    }
    data = malloc((size_t)st.st_size);
    if (!data) {
        close(fd);
        return NULL;
    }
    while (used < (size_t)st.st_size) {
        ssize_t n = read(fd, data + used, (size_t)st.st_size - used);

        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(data);
            close(fd);
            return NULL;
        }
        used += (size_t)n;
    }
    close(fd);
    *length = used;
    return data;
}

static int stage_all(const struct le_wake_model_paths *paths, const char *name,
                     const char *file, const unsigned char *data, size_t length)
{
    size_t offset = 0;
    unsigned long staged;

    while (offset < length) {
        size_t chunk = length - offset;
        int rc;

        if (chunk > LE_WAKE_MODEL_STAGE_CHUNK_MAX)
            chunk = LE_WAKE_MODEL_STAGE_CHUNK_MAX;
        rc = le_wake_model_stage_chunk(paths, name, file, (unsigned long)offset,
                                       data + offset, chunk, &staged);
        if (rc != LE_WAKE_MODEL_STORE_OK)
            return rc;
        offset += chunk;
    }
    return LE_WAKE_MODEL_STORE_OK;
}

static int hex_equal(const char *a, const char *b)
{
    size_t i;

    for (i = 0; i < 64; ++i)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return 0;
    return 1;
}

int le_wake_model_fetch_install(const struct le_wake_model_paths *paths, const char *name,
                                const char *manifest, const char *model_url,
                                const char *sha256_hex, const char *curl,
                                char *reason, size_t reason_size)
{
    char committed[400], download_path[400], file[LE_WAKE_MODEL_NAME_MAX + 16];
    char digest[65];
    unsigned char *model;
    size_t manifest_length, model_length = 0;
    le_sha256 sha;
    struct stat st;
    int rc;

    if (reason && reason_size)
        reason[0] = '\0';
    if (!paths || !name || !le_wake_model_name_valid(name) ||
        !strcmp(name, LE_WAKE_MODEL_STOCK_NAME))
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "invalid model name");
    if (!manifest)
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "no manifest");
    manifest_length = strlen(manifest);
    if (manifest_length < LE_WAKE_MODEL_MANIFEST_MIN_BYTES ||
        manifest_length > LE_WAKE_MODEL_MANIFEST_MAX_BYTES)
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "manifest size out of range");
    if (!le_wake_model_fetch_url_valid(model_url))
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "model URL must be http(s)");
    if (!le_wake_model_fetch_sha256_valid(sha256_hex))
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "model SHA-256 must be 64 hex digits");
    if (snprintf(committed, sizeof(committed), "%s/%s", paths->models, name) >= (int)sizeof(committed) ||
        snprintf(download_path, sizeof(download_path), "%s.download", paths->staging) >=
            (int)sizeof(download_path))
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "path too long");
    if (lstat(committed, &st) == 0)
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_CONFLICT, "already installed");
    if (mkdir(paths->models, 0700) < 0 && errno != EEXIST)
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_IO, "models folder unavailable");

    unlink(download_path);
    rc = download(curl && curl[0] ? curl : LE_WAKE_MODEL_FETCH_CURL_DEFAULT, model_url, download_path);
    if (rc != 0) {
        unlink(download_path);
        if (reason && reason_size)
            snprintf(reason, reason_size, "download failed (curl exit %d)", rc);
        return LE_WAKE_MODEL_STORE_IO;
    }
    model = read_all(download_path, &model_length);
    unlink(download_path);
    if (!model)
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "downloaded model size out of range");
    sha256_init(&sha);
    sha256_update(&sha, model, model_length);
    sha256_final(&sha, digest, sizeof(digest));
    if (!hex_equal(digest, sha256_hex)) {
        free(model);
        return fail(reason, reason_size, LE_WAKE_MODEL_STORE_INVALID, "model SHA-256 does not match");
    }

    snprintf(file, sizeof(file), "%s.json", name);
    rc = stage_all(paths, name, file, (const unsigned char *)manifest, manifest_length);
    if (rc == LE_WAKE_MODEL_STORE_OK) {
        snprintf(file, sizeof(file), "%s.tflite", name);
        rc = stage_all(paths, name, file, model, model_length);
    }
    free(model);
    if (rc != LE_WAKE_MODEL_STORE_OK)
        return fail(reason, reason_size, rc, rc == LE_WAKE_MODEL_STORE_CONFLICT ? "already installed"
                                                                            : "could not stage the model");
    return le_wake_model_commit(paths, name, reason, reason_size);
}
