/* Behavioral regression for the Home Assistant discovery lifecycle.
 *
 * Two review findings shaped this test:
 *   1. the AirPlay controller restart sat inside the `||` pipeline chain, so
 *      an install without the optional AirPlay squashfs payload left
 *      the voice daemons stopped; and
 *   2. discovery is owned by the shared libreecho-mdnsd supervisor, so the
 *      refresh must call its init/status path instead of restarting AirPlay.
 *
 * This runs the real voice_pipeline_restart() with argument-stubbed init
 * scripts and asserts that the requested pipeline state is restored even when
 * the discovery refresh fails, that the refresh never restarts the AirPlay
 * controller, and that a failed refresh never fails the transition.
 */
#define _POSIX_C_SOURCE 200809L
#define LE_INIT_TTSD      "build/libreecho-ha-ttsd.init"
#define LE_INIT_ESPHOMED  "build/libreecho-ha-esphomed.init"
#define LE_INIT_AIRPLAYD  "build/libreecho-ha-airplayd.init"
#define LE_INIT_MDNSD     "build/libreecho-ha-mdnsd.init"
#include "../src/api.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_PATH "build/libreecho-ha-lifecycle.log"

static const char *const all_paths[] = {
    LE_INIT_TTSD, LE_INIT_ESPHOMED,
    LE_INIT_AIRPLAYD, LE_INIT_MDNSD
};

static const char *basename_of(const char *path)
{
    const char *slash = strrchr(path, '/');

    return slash ? slash + 1 : path;
}

/* Each stub records "<script> <action>" and exits with the given status. The
 * discovery probe distinguishes `status` from the operations that follow it,
 * so a degraded supervisor can be modelled without failing anything else. */
static void write_script(const char *path, int status, int other)
{
    FILE *file = fopen(path, "w");

    if (!file) {
        fprintf(stderr, "cannot create %s\n", path);
        exit(1);
    }
    fprintf(file, "#!/bin/sh\n");
    fprintf(file, "printf '%%s %%s\\n' '%s' \"$1\" >>\"$LE_HA_LOG\"\n",
            basename_of(path));
    fprintf(file, "case \"$1\" in\nstatus) exit %d ;;\n*) exit %d ;;\nesac\n",
            status, other);
    fclose(file);
    if (chmod(path, 0700) != 0) {
        fprintf(stderr, "cannot chmod %s\n", path);
        exit(1);
    }
}

/* status_rc / other_rc apply to the mDNS init script only. */
static void rewrite_all(int airplay_rc, int mdns_status_rc, int mdns_other_rc)
{
    size_t i;

    for (i = 0; i < sizeof(all_paths) / sizeof(all_paths[0]); ++i) {
        if (!strcmp(all_paths[i], LE_INIT_AIRPLAYD))
            write_script(all_paths[i], airplay_rc, airplay_rc);
        else if (!strcmp(all_paths[i], LE_INIT_MDNSD))
            write_script(all_paths[i], mdns_status_rc, mdns_other_rc);
        else
            write_script(all_paths[i], 0, 0);
    }
}

static void reset_log(void)
{
    if (unlink(LOG_PATH) == 0)
        return;
    /* A missing log is the expected first-run state. */
}

static int log_count(void)
{
    FILE *file = fopen(LOG_PATH, "r");
    char line[256];
    int count = 0;

    if (!file)
        return 0;
    while (fgets(line, sizeof(line), file))
        ++count;
    fclose(file);
    return count;
}

static int log_position(const char *entry)
{
    FILE *file = fopen(LOG_PATH, "r");
    char line[256];
    int index = 0;

    if (!file)
        return -1;
    while (fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\n")] = '\0';
        if (!strcmp(line, entry)) {
            fclose(file);
            return index;
        }
        ++index;
    }
    fclose(file);
    return -1;
}

static void expect_invoked(const char *script, const char *action)
{
    char entry[128];

    snprintf(entry, sizeof(entry), "%s %s", script, action);
    if (log_position(entry) < 0) {
        fprintf(stderr, "expected invocation missing: %s\n", entry);
        exit(1);
    }
}

static void expect_not_invoked(const char *script)
{
    FILE *file = fopen(LOG_PATH, "r");
    char line[256];
    size_t length = strlen(script);

    if (!file)
        return;
    while (fgets(line, sizeof(line), file)) {
        if (!strncmp(line, script, length)) {
            fprintf(stderr, "the AirPlay controller must not drive discovery: %s",
                    line);
            fclose(file);
            exit(1);
        }
    }
    fclose(file);
}

#include "esphome_process_fixture.h"
static void cleanup_fixture(void)
{
    size_t i;
    fixture_esphomed_stop();
    for (i = 0; i < sizeof(all_paths) / sizeof(all_paths[0]); ++i)
        unlink(all_paths[i]);
    unlink(LOG_PATH);
    unlink("build/libreecho-ha-esphomed.pid");
    unlink("build/libreecho-ha-esphome-status.json");
}

int main(void)
{
    int rc;
    /* Readiness uses a genuine private daemon and its owned listener, never
     * this fixture process's PID or a forged status file. */
    fixture_esphomed_start();
    if (atexit(cleanup_fixture) != 0)
        return 1;

    reset_log();
    if (setenv("LE_HA_LOG", LOG_PATH, 1) != 0)
        return 1;

    /* Disable while the shared supervisor is unavailable: the refresh fails,
     * but ttsd must still be restored and AirPlay untouched. */
    rewrite_all(1, 1, 1);
    reset_log();
    rc = voice_pipeline_restart("off");
    if (rc != LE_OK) {
        fprintf(stderr, "disable returned %d, expected LE_OK\n", rc);
        return 1;
    }
    expect_invoked("libreecho-ha-esphomed.init", "stop");
    expect_invoked("libreecho-ha-ttsd.init", "start");
    expect_invoked("libreecho-ha-mdnsd.init", "status");
    expect_invoked("libreecho-ha-mdnsd.init", "start");
    expect_not_invoked("libreecho-ha-airplayd.init");
    if (log_position("libreecho-ha-ttsd.init start") >
        log_position("libreecho-ha-mdnsd.init status")) {
        fprintf(stderr, "pipeline restore must not wait on the discovery refresh\n");
        return 1;
    }
    if (log_count() != 5) {
        fprintf(stderr, "disable ran %d commands, expected 5\n", log_count());
        return 1;
    }

    /* Enable while the discovery refresh fails: ttsd is restarted,
     * ESPHome is started, and the transition still succeeds. The failed
     * discovery refresh remains best-effort. */
    reset_log();
    rc = voice_pipeline_restart("home-assistant");
    if (rc != LE_OK) {
        fprintf(stderr, "enable returned %d, expected LE_OK\n", rc);
        return 1;
    }
    expect_invoked("libreecho-ha-ttsd.init", "stop");
    expect_invoked("libreecho-ha-esphomed.init", "start");
    /* ttsd stays up in HA mode: reminders and the announce action speak
     * through it. It is restarted after the satellite so its engine follows
     * the saved mode. */
    expect_invoked("libreecho-ha-ttsd.init", "start");
    if (log_position("libreecho-ha-ttsd.init start") <=
        log_position("libreecho-ha-esphomed.init start")) {
        fprintf(stderr, "ttsd start must follow the HA satellite start\n");
        return 1;
    }
    if (log_position("libreecho-ha-ttsd.init stop") >=
            log_position("libreecho-ha-esphomed.init start") ||
        log_position("libreecho-ha-esphomed.init start") >=
            log_position("libreecho-ha-mdnsd.init status")) {
        fprintf(stderr, "the ttsd stop must precede HA start, then discovery\n");
        return 1;
    }

    expect_invoked("libreecho-ha-mdnsd.init", "status");
    expect_invoked("libreecho-ha-mdnsd.init", "start");
    expect_not_invoked("libreecho-ha-airplayd.init");
    if (log_count() != 6) {
        fprintf(stderr, "enable ran %d commands, expected 6\n", log_count());
        return 1;
    }

    /* Enable with a healthy supervisor: the probe succeeds and no restart is
     * needed. */
    rewrite_all(0, 0, 0);
    reset_log();
    rc = voice_pipeline_restart("home-assistant");
    if (rc != LE_OK) {
        fprintf(stderr, "enable with a healthy supervisor must report discovery available\n");
        return 1;
    }
    expect_invoked("libreecho-ha-mdnsd.init", "status");
    expect_not_invoked("libreecho-ha-airplayd.init");
    if (log_count() != 5) {
        fprintf(stderr, "healthy probe ran %d commands, expected 5\n", log_count());
        return 1;
    }

    /* When the supervisor is not installed the refresh is skipped entirely and
     * the pipeline transition is still success. Disabling needs no
     * advertisement; enabling cannot advertise. */
    unlink(LE_INIT_MDNSD);
    reset_log();
    rc = voice_pipeline_restart("off");
    if (rc != LE_OK) {
        fprintf(stderr, "disable without supervisor returned %d, expected LE_OK\n", rc);
        return 1;
    }
    expect_invoked("libreecho-ha-ttsd.init", "start");
    if (log_count() != 3) {
        fprintf(stderr, "skipped refresh ran %d commands, expected 3\n", log_count());
        return 1;
    }
    if (voice_pipeline_restart("home-assistant") != LE_OK) {
        fprintf(stderr, "enabling without a supervisor must still succeed\n");
        return 1;
    }

    /* A satellite that will not stop is reported, never hidden. */
    rewrite_all(1, 1, 1);
    write_script(LE_INIT_ESPHOMED, 0, 1);
    reset_log();
    if (voice_pipeline_restart("off") != LE_IO ||
        log_position("libreecho-ha-esphomed.init start") >= 0) {
        fprintf(stderr, "a failed HA stop must be reported and never restart the satellite\n");
        return 1;
    }

    /* ttsd that will not stop or start never blocks the satellite. */
    rewrite_all(1, 0, 0);
    write_script(LE_INIT_TTSD, 1, 1);
    reset_log();
    if (voice_pipeline_restart("home-assistant") != LE_OK ||
        log_position("libreecho-ha-ttsd.init start") < 0) {
        fprintf(stderr, "a failing ttsd must not fail HA enable\n");
        return 1;
    }
    /* No tts feature payload (no ttsd init): HA enable succeeds and starts
     * nothing for it. */
    rewrite_all(1, 0, 0);
    unlink(LE_INIT_TTSD);
    reset_log();
    if (voice_pipeline_restart("home-assistant") != LE_OK ||
        log_position("libreecho-ha-esphomed.init start") < 0) {
        fprintf(stderr, "HA enable must succeed without a ttsd init\n");
        return 1;
    }
    {
        FILE *log = fopen(LOG_PATH, "r");
        char line[256];
        while (log && fgets(line, sizeof(line), log))
            if (strstr(line, "ttsd")) {
                fprintf(stderr, "absent ttsd must not be invoked: %s", line);
                return 1;
            }
        if (log)
            fclose(log);
    }

    /* The documented voice-pipeline route must synchronize discovery through
     * the shared supervisor, not through the AirPlay controller. */
    rewrite_all(1, 0, 0);
    reset_log();
    if (voice_pipeline_restart("home-assistant") != LE_OK) {
        fprintf(stderr, "home-assistant voice pipeline restart must succeed\n");
        return 1;
    }
    expect_invoked("libreecho-ha-esphomed.init", "start");
    expect_invoked("libreecho-ha-mdnsd.init", "status");
    expect_not_invoked("libreecho-ha-airplayd.init");

    rewrite_all(1, 0, 0);
    reset_log();
    if (voice_pipeline_restart("off") != LE_OK) {
        fprintf(stderr, "off voice pipeline restart must succeed\n");
        return 1;
    }
    expect_invoked("libreecho-ha-mdnsd.init", "status");
    expect_not_invoked("libreecho-ha-airplayd.init");

    /* The pipeline mode and the Home Assistant integration bit are two signals
     * for the same ESPHome daemon: this route starts or stops it, and the mDNS
     * supervisor advertises the mDNS service from the bit. Keep them
     * synchronized, or a switch that stops the daemon would leave a stale
     * ESPHome advertisement pointing at a closed port. */
    {
        struct api_context context;

        memset(&context, 0, sizeof(context));
        if (voice_pipeline_update(&context, "{\"mode\":\"home-assistant\"}") != LE_OK ||
            (context.integrations & 1u) == 0) {
            fprintf(stderr, "home-assistant mode must set the HA integration bit\n");
            return 1;
        }
        if (voice_pipeline_update(&context, "{\"mode\":\"off\"}") != LE_OK ||
            (context.integrations & 1u) != 0) {
            fprintf(stderr, "turning voice off must clear the HA integration bit\n");
            return 1;
        }
        /* The modes of builds that carried an on-device assistant are gone. */
        if (voice_pipeline_update(&context, "{\"mode\":\"local\"}") != LE_INVALID ||
            voice_pipeline_update(&context, "{\"mode\":\"custom\"}") != LE_INVALID ||
            strcmp(context.voice_pipeline_mode, "off")) {
            fprintf(stderr, "the removed local and custom modes must be rejected\n");
            return 1;
        }
    }

    reset_log();
    for (size_t i = 0; i < sizeof(all_paths) / sizeof(all_paths[0]); ++i)
        unlink(all_paths[i]);
    unlink(LOG_PATH);
    puts("home assistant discovery lifecycle: independent and recoverable PASS");
    return 0;
}
