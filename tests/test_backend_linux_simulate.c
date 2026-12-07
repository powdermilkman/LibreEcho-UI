/*
 * POST /api/v1/audio/simulate on the Linux backend (LibreEcho#411, UI#514).
 *
 * Images that do not ship libreecho-capture-mux run micd on the plain codec
 * capture, so nothing ever plays a queued phrase: the backend must say the
 * feature is unavailable instead of queueing it. A phrase the mux never picked
 * up must not block every later attempt until reboot.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#define LE_BACKEND_LINUX_TESTING
#define LE_MIC_INJECT_DIR "/tmp/le-simulate-test-inject"
#define LE_CAPTURE_MUX_PATH "/tmp/le-simulate-test-mux"
#define main backend_linux_test_main
#include "../src/backend_linux.c"
#undef main

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <utime.h>

static int render_calls;

int le_backend_linux_test_adapter_command(const char *socket_path,
                                          const char *command,
                                          const char *args,
                                          char *response,
                                          size_t response_size)
{
    (void)socket_path;
    (void)command;
    (void)args;
    if (response && response_size)
        snprintf(response, response_size, "%s", "{}");
    return LE_OK;
}

int le_backend_linux_test_adapter_json_command(const char *socket_path,
                                               const char *command,
                                               const char *args)
{
    (void)socket_path;
    (void)args;
    if (!strcmp(command, "render"))
        render_calls++;
    return LE_OK;
}

int le_backend_linux_test_adapter_json_command_timeout(
    const char *socket_path, const char *command, const char *args,
    int timeout_ms)
{
    (void)timeout_ms;
    return le_backend_linux_test_adapter_json_command(socket_path, command, args);
}

static void touch(const char *path, time_t age_s)
{
    FILE *f = fopen(path, "w");
    struct utimbuf t;
    assert(f);
    fclose(f);
    t.actime = t.modtime = time(NULL) - age_s;
    assert(utime(path, &t) == 0);
}

static void clean(void)
{
    unlink(LE_MIC_INJECT_DIR "/pending.raw");
    unlink(LE_MIC_INJECT_DIR "/active.raw");
    rmdir(LE_MIC_INJECT_DIR);
    unlink(LE_CAPTURE_MUX_PATH);
}

int main(void)
{
    clean();

    /* No mux on the image: unavailable, nothing rendered. */
    assert(simulate_audio(NULL, "Alexa, what time is it") == LE_NOT_SUPPORTED);
    assert(render_calls == 0);

    touch(LE_CAPTURE_MUX_PATH, 0);
    assert(chmod(LE_CAPTURE_MUX_PATH, 0755) == 0);

    /* With the mux, a phrase is queued. */
    assert(simulate_audio(NULL, "Alexa, what time is it") == LE_OK);
    assert(render_calls == 1);

    /* A fresh pending or active phrase still holds the single slot. */
    touch(LE_MIC_INJECT_DIR "/pending.raw", 1);
    assert(simulate_audio(NULL, "again") == LE_BUSY);
    unlink(LE_MIC_INJECT_DIR "/pending.raw");
    touch(LE_MIC_INJECT_DIR "/active.raw", 5);
    assert(simulate_audio(NULL, "again") == LE_BUSY);
    assert(render_calls == 1);

    /* A pending phrase the mux never took, or an active one it abandoned,
       is cleared instead of blocking until reboot. */
    unlink(LE_MIC_INJECT_DIR "/active.raw");
    touch(LE_MIC_INJECT_DIR "/pending.raw", LE_MIC_INJECT_PENDING_STALE_S + 5);
    assert(simulate_audio(NULL, "again") == LE_OK);
    assert(render_calls == 2);
    touch(LE_MIC_INJECT_DIR "/active.raw", LE_MIC_INJECT_ACTIVE_STALE_S + 5);
    unlink(LE_MIC_INJECT_DIR "/pending.raw");
    assert(simulate_audio(NULL, "again") == LE_OK);
    assert(render_calls == 3);

    assert(simulate_audio(NULL, "") == LE_INVALID);
    clean();
    puts("backend simulate: unavailable without the capture mux, stale phrases expire: ok");
    return 0;
}
