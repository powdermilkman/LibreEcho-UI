/*
 * Voice-pipeline restart under a conflicting caller environment.
 *
 * The Web backend is a process carrying its own generic
 * ARGS/DAEMON/PIDFILE/LOGFILE. Changing the voice pipeline from the Web UI
 * makes it stop and start the other services through their init scripts, and
 * those scripts resolve their settings with `VAR=${VAR:-default}`. Before the
 * environment boundary existed the inherited values won: libreecho-ttsd was
 * launched with the Web daemon's argv (usage on stderr, exit), and
 * libreecho-esphomed failed the same way in Home Assistant mode (issue #249).
 *
 * This runs the real api.c transition for both modes against fixture init
 * scripts with the Web daemon's environment set, and asserts every service
 * resolves its own identity and argv. The fixtures mirror the shipped
 * scripts' resolution rule; test_service_env_isolation_contract.sh pins the
 * defaults used here to the shipped scripts so the fixture cannot drift into
 * a test of itself.
 */
#define _POSIX_C_SOURCE 200809L
#define LE_INIT_TTSD     "build/libreecho-249-ttsd.init"
#define LE_INIT_MDNSD "build/test-control-no-mdns.init"
#define LE_INIT_ESPHOMED "build/libreecho-249-esphomed.init"
#include "../src/api.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RECORD "build/libreecho-249-pipeline.txt"
#define WEB_ARGS "--backend linux --config /data/libreecho/config/web-config.json --web-root /usr/local/share/libreecho/web --listen 0.0.0.0:8080 --allow-insecure-lan"

/* The shipped defaults each fixture resolves, fully expanded. */
#define TTSD_DAEMON "/run/libreecho/features/tts/root/usr/local/sbin/libreecho-ttsd"
#define TTSD_ARGS "--foreground --socket /run/libreecho/tts.sock --model-dir /run/libreecho/features/tts/root/usr/local/share/libreecho/tts/models --voice northern-male"
#define ESPHOMED_DAEMON "/usr/local/sbin/libreecho-esphomed"
#define ESPHOMED_ARGS "--config /etc/libreecho/web-config.json --status-file /run/libreecho/esphome-status.json --port 6053 --bind 0.0.0.0 --wake-socket /run/libreecho/wakeword.sock --audio-socket /run/libreecho/audio.sock --audio-bus /run/libreecho-audio/system.pcm --mdns-socket /run/libreecho/mdns.sock --tls-ca /etc/ssl/certs/ca-certificates.crt --radio-socket /run/libreecho/radio.sock --timer-socket /run/libreecho/timer.sock --led-socket /run/libreecho/led.sock --privacy-state /sys/devices/platform/amz_privacy/privacy_state --idme-root /sys/firmware/devicetree/base/idme"

static const char *const fixture_paths[] = {
    LE_INIT_TTSD, LE_INIT_ESPHOMED
};
static char record[8192];
static int failures;

static void check(int ok, const char *what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        ++failures;
}

/*
 * The fixture resolves exactly what the shipped init script resolves: its own
 * defaults, with an inherited override winning -- which is the rule that made
 * a caller's argv reach another service.
 */
static void write_fixture(const char *path, const char *service,
                          const char *daemon, const char *pidfile,
                          const char *logfile, const char *args)
{
    FILE *file = fopen(path, "w");
    int written;

    if (!file) {
        printf("  FAIL  fixture %s could not be written\n", path);
        exit(1);
    }
    written = fprintf(file,
        "#!/bin/sh\n"
        "DAEMON=${DAEMON:-%s}\n"
        "PIDFILE=${PIDFILE:-%s}\n"
        "LOGFILE=${LOGFILE:-%s}\n"
        "ARGS=${ARGS:-%s}\n"
        "printf '%s daemon=%%s pidfile=%%s logfile=%%s args=%%s\\n'"
        " \"$DAEMON\" \"$PIDFILE\" \"$LOGFILE\" \"$ARGS\""
        " >> \"${LIBREECHO_249_RECORD:-/dev/null}\"\n"
        "exit 0\n", daemon, pidfile, logfile, args, service);
    if (written < 0 || fclose(file) != 0 || chmod(path, 0700) != 0) {
        printf("  FAIL  fixture %s could not be written\n", path);
        exit(1);
    }
}

static void write_fixtures(void)
{
    size_t i;

    for (i = 0; i < sizeof(fixture_paths) / sizeof(fixture_paths[0]); ++i)
        unlink(fixture_paths[i]);
    write_fixture(LE_INIT_TTSD, "ttsd", TTSD_DAEMON,
                  "/var/run/libreecho-ttsd.pid", "/var/log/libreecho-ttsd.log",
                  TTSD_ARGS);
    write_fixture(LE_INIT_ESPHOMED, "esphomed", ESPHOMED_DAEMON,
                  "/var/run/libreecho-esphomed.pid", "/var/log/libreecho-esphomed.log",
                  ESPHOMED_ARGS);
}

static void load_record(void)
{
    FILE *file = fopen(RECORD, "r");
    size_t count;

    record[0] = 0;
    if (!file)
        return;
    count = fread(record, 1, sizeof(record) - 1, file);
    record[count] = 0;
    fclose(file);
}

static void expect_line(const char *line)
{
    char needle[1024];
    int found;

    snprintf(needle, sizeof(needle), "%s\n", line);
    found = strstr(record, needle) != NULL;
    if (!found)
        printf("        missing: %s\n        record:\n%s", line, record);
    check(found, line);
}

static void expect_service(const char *service, const char *daemon,
                           const char *pidfile, const char *logfile,
                           const char *args)
{
    char line[1024];

    snprintf(line, sizeof(line), "%s daemon=%s pidfile=%s logfile=%s args=%s",
             service, daemon, pidfile, logfile, args);
    expect_line(line);
}

/* No service may be handed any part of the Web daemon's identity. */
static void expect_no_caller_leak(void)
{
    check(strstr(record, "libreecho-web") == NULL,
          "no service resolved a libreecho-web path");
    check(strstr(record, "--backend linux") == NULL,
          "no service resolved the Web daemon argv");
}

static void wait_for_restart(void)
{
    struct timespec delay = {0, 50000000L};
    unsigned int attempts;

    for (attempts = 0; attempts < 240; ++attempts) {
        if (!voice_pipeline_restart_pending())
            return;
        nanosleep(&delay, NULL);
    }
    check(0, "voice pipeline restart finished");
}

#include "esphome_process_fixture.h"
int main(void)
{
    fixture_esphomed_start();
    write_fixtures();
    unlink(RECORD);
    setenv("LIBREECHO_249_RECORD", RECORD, 1);
    /* Exactly what the Web daemon carries while it controls other services. */
    setenv("ARGS", WEB_ARGS, 1);
    setenv("DAEMON", "/usr/local/sbin/libreecho-web", 1);
    setenv("PIDFILE", "/var/run/libreecho-web.pid", 1);
    setenv("LOGFILE", "/var/log/libreecho-web.log", 1);

    printf("off mode: ttsd keeps its own argv\n");
    check(apply_voice_pipeline_mode("off") == LE_BUSY, "off restart accepted");
    wait_for_restart();
    check(!strcmp(voice_pipeline_restart_state(), "ready"), "off restart completed");
    load_record();
    expect_service("ttsd", TTSD_DAEMON, "/var/run/libreecho-ttsd.pid",
                   "/var/log/libreecho-ttsd.log", TTSD_ARGS);
    expect_no_caller_leak();

    printf("home-assistant mode: esphomed keeps its own argv\n");
    unlink(RECORD);
    check(apply_voice_pipeline_mode("home-assistant") == LE_BUSY,
          "home-assistant restart accepted");
    wait_for_restart();
    check(!strcmp(voice_pipeline_restart_state(), "ready"),
          "home-assistant restart completed");
    load_record();
    expect_service("esphomed", ESPHOMED_DAEMON, "/var/run/libreecho-esphomed.pid",
                   "/var/log/libreecho-esphomed.log", ESPHOMED_ARGS);
    expect_no_caller_leak();

    fixture_esphomed_stop();
    {size_t i;for(i=0;i<sizeof(fixture_paths)/sizeof(fixture_paths[0]);i++)unlink(fixture_paths[i]);}
    unlink(RECORD);
    if (failures) {
        printf("voice pipeline environment isolation: %d failure(s)\n", failures);
        return 1;
    }
    printf("voice pipeline environment isolation: ok\n");
    return 0;
}
