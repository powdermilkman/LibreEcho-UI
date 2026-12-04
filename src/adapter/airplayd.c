/* LibreEcho AirPlay 2 integration controller.
 *
 * The controller is started with the other local daemons, but AirPlay itself
 * is deliberately stopped until the user enables the integration.  NQPTP is
 * started before Shairport Sync because AirPlay 2 uses it for PTP timing.
 *
 * Discovery is NOT owned here. The shared libreecho-mdnsd supervisor starts
 * D-Bus and Avahi once for the whole image; this controller only reads its
 * readiness and stages its own service definitions where that supervisor
 * reads them. Starting a second responder here is what made a hostname
 * refresh or a discovery update take AirPlay audio down with it.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "adapter.h"
#include "log.h"
#include "mdns_client.h"

#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define INPUT_MAX LE_ADAPTER_MSG_MAX
#define AIRPLAY_METADATA_FIFO "/run/libreecho-audio/airplay.metadata"
#define LE_MDNS_BUS_SOCKET "/usr/local/lib/libreecho-mdns/root/run/dbus/system_bus_socket"
#ifndef LE_MDNS_AVAHI_PIDFILE
#define LE_MDNS_AVAHI_PIDFILE "/usr/local/lib/libreecho-mdns/root/run/avahi-daemon/pid"
#endif
#define AIRPLAY_SANDBOX_BUS_SOCKET "/run/dbus/system_bus_socket"
/* A replaced responder must stay up this long before Shairport Sync is
 * started against it: Avahi has a pid before it owns its bus name, and a
 * Shairport Sync that starts in that gap exits at once. */
#define AIRPLAY_MDNS_SETTLE_MS 4000u
#define SHAIRPORT_BACKOFF_MIN_MS 2000u
#define SHAIRPORT_BACKOFF_MAX_MS 30000u
#define SHAIRPORT_HEALTHY_RUN_MS 60000u
#define AIRPLAY_METADATA_ITEM_MAX 8192
#define AIRPLAY_METADATA_FIELD_MAX 192
#define AIRPLAY_METADATA_AP2_PLIST_MAX 16384
#define AIRPLAY_METADATA_READ_MAX 16
#define AIRPLAY_ACCEPT_BATCH_MAX 16
#define AIRPLAY_LISTEN_BACKLOG 16

struct airplay_metadata_parser {
    char item[AIRPLAY_METADATA_ITEM_MAX + 1];
    size_t used;
};

/* Which shared D-Bus/Avahi instance is live: the bus socket inode and the
 * Avahi daemon's pid. libreecho-mdnsd respawns either one when it dies, and a
 * watchdog restart replaces both. */
struct airplay_mdns_generation {
    dev_t bus_dev;
    ino_t bus_ino;
    long avahi_pid;
};

struct airplay_ctx {
    int listener;
    int metadata_fd;
    char socket_path[128];
    char metadata_path[128];
    char runtime_root[128];
    char nqptp_path[128];
    char shairport_path[128];
    char audio_path[128];
    char engine_path[128];
    char sendspin_path[128];
    char sendspin_state[128];
    char config_path[128];
    char nqptp_udp_table[128];
    char mdns_socket[128];
    char volume_root[128];
    char master_socket[128];
    char master_session[96];
    dev_t applied_marker_dev, applied_volume_dev;
    ino_t applied_marker_ino, applied_volume_ino;
    struct timespec applied_marker_time, applied_volume_time;
    int applied;
    int write_confirmed;
    pid_t nqptp_pid;
    pid_t audio_pid;
    pid_t engine_pid;
    pid_t shairport_pid;
    /* Sendspin player companion: optional in the payload, independent of the
     * AirPlay receiver toggle, and always stopped before the engine. */
    pid_t sendspin_pid;
    int sendspin_wanted;
    uint64_t sendspin_started_ms;
    uint64_t sendspin_next_start_ms;
    uint64_t sendspin_backoff_ms;
    int enabled;
    int playing;
    char title[AIRPLAY_METADATA_FIELD_MAX + 1];
    char artist[AIRPLAY_METADATA_FIELD_MAX + 1];
    char album[AIRPLAY_METADATA_FIELD_MAX + 1];
    struct airplay_metadata_parser metadata_parser;
    /* The shared responder Shairport Sync registered with (see
     * airplay_mdns_poll). */
    struct airplay_mdns_generation shairport_mdns;
    int shairport_mdns_deferred;
    /* The responder instance last seen, and since when it has not changed. */
    struct airplay_mdns_generation mdns_seen;
    uint64_t mdns_seen_since_ms;
    /* Shairport Sync is restarted alone after it exits (it cannot run without
     * Avahi); 0 when it is running or AirPlay is off. */
    uint64_t shairport_retry_ms;
    uint64_t shairport_backoff_ms;
    uint64_t shairport_started_ms;
};

static volatile sig_atomic_t running = 1;

#ifndef AIRPLAY_CHROOT
#define AIRPLAY_CHROOT "/bin/busybox"
#endif
#define AIRPLAY_LED_BRIDGE_CHECK_MS 2000
/* sendspind restarts after a crash with exponential backoff; a run this long
 * counts as healthy and resets it. */
#define SENDSPIN_BACKOFF_MIN_MS 1000u
#define SENDSPIN_BACKOFF_MAX_MS 60000u
#define SENDSPIN_HEALTHY_RUN_MS 30000u
/* The engine's Sendspin sink, inside the runtime's shared audio directory. */
#define SENDSPIN_SINK_RELATIVE "/run/libreecho-audio/sendspin.sock"
/* The player's identity and pairings. One plain file: the boot-time data
 * contract of older images rejects unknown directories under config/. */
#ifndef SENDSPIN_STATE_FILE
#define SENDSPIN_STATE_FILE "/data/libreecho/config/sendspin-state"
#endif

/* The AirPlay sandbox reaches ledd, and the shared D-Bus, through a bind
 * mount of the single socket file (see libreecho-airplayd.init). A bind mount pins the inode, so when
 * ledd restarts and creates a new socket the sandbox keeps the deleted one
 * and visualiser frames are silently dropped. Re-point the bind whenever the
 * bridged inode is no longer the live socket.
 *
 * Returns 1 when the bind was (re)created, 0 when nothing needed doing
 * (current, ledd not up, or sandbox /run not prepared yet), -1 on failure. */
static int airplay_socket_bridge_refresh(const char *source, const char *target)
{
    struct stat live, bridged, parent;
    char directory[256];
    char *slash;
    int fd;

    if (stat(source, &live) != 0 || !S_ISSOCK(live.st_mode))
        return 0;
    if (strlen(target) >= sizeof(directory))
        return -1;
    memcpy(directory, target, strlen(target) + 1);
    slash = strrchr(directory, '/');
    if (!slash || slash == directory)
        return -1;
    *slash = '\0';
    if (stat(directory, &parent) != 0 || !S_ISDIR(parent.st_mode))
        return 0;
    if (stat(target, &bridged) == 0 && bridged.st_dev == live.st_dev &&
        bridged.st_ino == live.st_ino)
        return 0;
    (void)umount2(target, MNT_DETACH);
    fd = open(target, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    close(fd);
    if (mount(source, target, NULL, MS_BIND, NULL) != 0)
        return -1;
    return 1;
}

static uint64_t airplay_monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

static void airplay_led_bridge_poll(const struct airplay_ctx *ctx)
{
    static uint64_t last_check_ms;
    static int last_failed;
    char target[256];
    uint64_t now = airplay_monotonic_ms();
    int result;

    if (last_check_ms && now - last_check_ms < AIRPLAY_LED_BRIDGE_CHECK_MS)
        return;
    last_check_ms = now;
    if (snprintf(target, sizeof(target), "%s%s", ctx->runtime_root,
                 LE_ADAPTER_LED_SOCK) >= (int)sizeof(target))
        return;
    result = airplay_socket_bridge_refresh(LE_ADAPTER_LED_SOCK, target);
    if (result > 0) {
        le_log_info("airplayd: LED socket bridge re-attached to the live ledd socket");
        last_failed = 0;
    } else if (result < 0 && !last_failed) {
        le_log_warn("airplayd: LED socket bridge re-attach failed: %s", strerror(errno));
        last_failed = 1;
    } else if (result == 0) {
        last_failed = 0;
    }
}

static void airplay_mdns_generation_read(const char *bus_socket,
                                         const char *avahi_pidfile,
                                         struct airplay_mdns_generation *out)
{
    struct stat bus;
    FILE *pidfile;
    long pid = 0;

    memset(out, 0, sizeof(*out));
    if (stat(bus_socket, &bus) == 0 && S_ISSOCK(bus.st_mode)) {
        out->bus_dev = bus.st_dev;
        out->bus_ino = bus.st_ino;
    }
    pidfile = fopen(avahi_pidfile, "r");
    if (pidfile) {
        if (fscanf(pidfile, "%ld", &pid) == 1 && pid > 0)
            out->avahi_pid = pid;
        fclose(pidfile);
    }
}

/* Shairport Sync holds one Avahi client on the bus it started with. When
 * libreecho-mdnsd replaces the bus or Avahi it tries once to make a new
 * client, usually before the new daemon is up, and then never advertises
 * again: AirPlay plays for a connected sender but no picker lists the
 * speaker. Restart only Shairport Sync, once the new responder has settled
 * and no stream is playing. Returns 1 when a restart is due now. */
static int airplay_mdns_restart_due(const struct airplay_mdns_generation *registered,
                                    const struct airplay_mdns_generation *live,
                                    int settled, int playing)
{
    if (!settled || !live->bus_ino || !live->avahi_pid)
        return 0;
    if (registered->bus_dev == live->bus_dev &&
        registered->bus_ino == live->bus_ino &&
        registered->avahi_pid == live->avahi_pid)
        return 0;
    return !playing;
}

/* Records the live responder instance and reports whether it is running and
 * has stayed the same for AIRPLAY_MDNS_SETTLE_MS. */
static int airplay_mdns_settled(struct airplay_ctx *ctx,
                                const struct airplay_mdns_generation *live,
                                int responder_running, uint64_t now)
{
    if (memcmp(&ctx->mdns_seen, live, sizeof(*live)) != 0 ||
        !ctx->mdns_seen_since_ms) {
        ctx->mdns_seen = *live;
        ctx->mdns_seen_since_ms = now ? now : 1;
    }
    return responder_running && live->bus_ino && live->avahi_pid &&
           now - ctx->mdns_seen_since_ms >= AIRPLAY_MDNS_SETTLE_MS;
}

/* Called when Shairport Sync has exited: schedule its restart. */
static void airplay_shairport_exited(struct airplay_ctx *ctx, uint64_t now)
{
    if (!ctx->shairport_backoff_ms ||
        now - ctx->shairport_started_ms >= SHAIRPORT_HEALTHY_RUN_MS)
        ctx->shairport_backoff_ms = SHAIRPORT_BACKOFF_MIN_MS;
    else if (ctx->shairport_backoff_ms < SHAIRPORT_BACKOFF_MAX_MS)
        ctx->shairport_backoff_ms *= 2;
    if (ctx->shairport_backoff_ms > SHAIRPORT_BACKOFF_MAX_MS)
        ctx->shairport_backoff_ms = SHAIRPORT_BACKOFF_MAX_MS;
    ctx->shairport_retry_ms = now + ctx->shairport_backoff_ms;
}

static void on_signal(int signo)
{
    if (signo == SIGTERM || signo == SIGINT)
        running = 0;
}

static int airplay_master_end(struct airplay_ctx *ctx)
{
    struct le_adapter *adapter;
    char args[144], response[256];
    int n;
    if (!ctx->master_session[0]) return 0;
    adapter = le_adapter_connect(ctx->master_socket, 100);
    if (!adapter) return -1;
    le_adapter_set_io_timeout(adapter, 100);
    snprintf(args, sizeof(args), "{\"session\":\"%s\"}", ctx->master_session);
    n = le_adapter_call(adapter, "airplay_end", args, response, sizeof(response));
    le_adapter_close(adapter);
    if (n != LE_ADAPTER_OK) return -1;
    ctx->master_session[0] = '\0';
    ctx->applied = ctx->write_confirmed = 0;
    return 0;
}

/* Shairport's standard profile sends -30..0 dB for the slider and -144
 * for mute. Reject corrupt callbacks rather than changing the shared master. */
static int airplay_db_to_percent(const char *text, int *percent)
{
    char *end;
    double db;
    errno = 0;
    db = strtod(text, &end);
    if (end == text || errno == ERANGE || !isfinite(db) ||
        (db != -144.0 && (db < -30.0 || db > 0.0)))
        return -1;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') ++end;
    if (*end) return -1;
    if (db == -144.0) *percent = 0;
    else {
        *percent = (int)(((db + 30.0) * 99.0 / 30.0) + 1.5);
        if (*percent > 100) *percent = 100;
    }
    return 0;
}

/* A cached write cannot survive revocation of its on-disk admission token.
 * Compare the whole token, not just its path, before skipping a retry. */
static int airplay_ack_matches(const char *path, const struct stat *m, const struct stat *v)
{
    char expected[160], observed[160];
    struct stat st;
    int fd, length;
    ssize_t size;
    length = snprintf(expected, sizeof(expected), "%llu %llu %lld %ld %llu %llu %lld %ld\n",
                      (unsigned long long)m->st_dev, (unsigned long long)m->st_ino,
                      (long long)m->st_ctim.tv_sec, m->st_ctim.tv_nsec,
                      (unsigned long long)v->st_dev, (unsigned long long)v->st_ino,
                      (long long)v->st_ctim.tv_sec, v->st_ctim.tv_nsec);
    if (length <= 0 || length >= (int)sizeof(expected)) return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return 0;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size != length) {
        close(fd); return 0;
    }
    size = read(fd, observed, sizeof(observed));
    close(fd);
    return size == length && !memcmp(observed, expected, (size_t)length);
}

/* Acknowledgment names both immutable inodes. A new callback or session
 * cannot inherit an old acknowledgment; media remains gated on IPC failure. */
static void airplay_master_poll(struct airplay_ctx *ctx)
{
    char marker[256], volume[256], ack[256], temp[272], text[160], args[256];
    char response[LE_ADAPTER_MSG_MAX];
    char session[96], callback[96];
    struct stat m, v, current;
    struct le_adapter *adapter;
    int fd, n, percent, length, same_callback;
    long readback;
    char *end, *field;
    ssize_t size;
    if (!ctx->enabled) { (void)airplay_master_end(ctx); return; }
    if (snprintf(marker, sizeof(marker), "%s/airplay.active", ctx->volume_root) >= (int)sizeof(marker) ||
        snprintf(volume, sizeof(volume), "%s/airplay.volume", ctx->volume_root) >= (int)sizeof(volume) ||
        snprintf(ack, sizeof(ack), "%s/airplay.master", ctx->volume_root) >= (int)sizeof(ack) ||
        snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", ack) >= (int)sizeof(temp)) return;
    if (stat(marker, &m) < 0 || !S_ISREG(m.st_mode)) {
        (void)airplay_master_end(ctx);
        return;
    }
    snprintf(session, sizeof(session), "%llu:%llu:%lld:%ld",
             (unsigned long long)m.st_dev, (unsigned long long)m.st_ino,
             (long long)m.st_ctim.tv_sec, m.st_ctim.tv_nsec);
    if (ctx->master_session[0] && strcmp(ctx->master_session, session) &&
        airplay_master_end(ctx) < 0) return;
    fd = open(volume, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return;
    if (fstat(fd, &v) < 0 || !S_ISREG(v.st_mode) ||
        v.st_size <= 0 || v.st_size >= (off_t)sizeof(text)) { close(fd); return; }
    size = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (size != v.st_size || stat(volume, &current) < 0 ||
        current.st_dev != v.st_dev || current.st_ino != v.st_ino) return;
    text[size] = '\0';
    if (airplay_db_to_percent(text, &percent) < 0) return;
    n = snprintf(callback, sizeof(callback), "%llu:%llu:%lld:%ld",
                 (unsigned long long)v.st_dev, (unsigned long long)v.st_ino,
                 (long long)v.st_ctim.tv_sec, v.st_ctim.tv_nsec);
    if (n <= 0 || n >= (int)sizeof(callback)) return;
    same_callback = ctx->write_confirmed && ctx->applied_marker_dev == m.st_dev &&
        ctx->applied_marker_ino == m.st_ino &&
        ctx->applied_marker_time.tv_sec == m.st_ctim.tv_sec &&
        ctx->applied_marker_time.tv_nsec == m.st_ctim.tv_nsec &&
        ctx->applied_volume_dev == v.st_dev && ctx->applied_volume_ino == v.st_ino &&
        ctx->applied_volume_time.tv_sec == v.st_ctim.tv_sec &&
        ctx->applied_volume_time.tv_nsec == v.st_ctim.tv_nsec;
    if (same_callback && ctx->applied) {
        if (airplay_ack_matches(ack, &m, &v)) return;
        /* audiod revoked the token after a transient controller probe.
         * Reconfirm with audiod before restoring media admission; an ended
         * session must reject the retry instead of inheriting this cache. */
        ctx->applied = ctx->write_confirmed = same_callback = 0;
    }
    adapter = le_adapter_connect(ctx->master_socket, 100);
    if (!adapter) return;
    le_adapter_set_io_timeout(adapter, 100);
    if (!same_callback) {
        snprintf(args, sizeof(args), "{\"session\":\"%s\",\"callback\":\"%s\",\"volume\":%d}", session, callback, percent);
        /* A timed-out reply is unknown, not a failed write: end must still
         * reach audiod even if the request already changed the mixer. */
        snprintf(ctx->master_session, sizeof(ctx->master_session), "%s", session);
        n = le_adapter_call(adapter, "airplay_volume", args, response, sizeof(response));
        if (n != LE_ADAPTER_OK) { le_adapter_close(adapter); return; }
        /* The write is confirmed independently of status/ack. On a retry of
         * this same callback, only read status: a newer button choice wins. */
        ctx->write_confirmed = 1;
        ctx->applied = 0;
        ctx->applied_marker_dev = m.st_dev; ctx->applied_marker_ino = m.st_ino;
        ctx->applied_marker_time = m.st_ctim;
        ctx->applied_volume_dev = v.st_dev; ctx->applied_volume_ino = v.st_ino;
        ctx->applied_volume_time = v.st_ctim;
    }
    n = le_adapter_call(adapter, "status", "{}", response, sizeof(response));
    le_adapter_close(adapter);
    /* A failed status still leaves media gated, but never replays a confirmed
     * write. A changed callback/session has a different identity and writes. */
    if (n != LE_ADAPTER_OK) return;
    field = strstr(response, "\"volume\":");
    if (!field) return;
    field += strlen("\"volume\":");
    errno = 0;
    readback = strtol(field, &end, 10);
    if (errno || end == field || readback < 0 || readback > 100 ||
        (*end != ',' && *end != '}')) return;
    if (stat(marker, &current) < 0 || current.st_dev != m.st_dev || current.st_ino != m.st_ino ||
        current.st_ctim.tv_sec != m.st_ctim.tv_sec || current.st_ctim.tv_nsec != m.st_ctim.tv_nsec ||
        stat(volume, &current) < 0 || current.st_dev != v.st_dev || current.st_ino != v.st_ino ||
        current.st_ctim.tv_sec != v.st_ctim.tv_sec || current.st_ctim.tv_nsec != v.st_ctim.tv_nsec) return;
    length = snprintf(text, sizeof(text), "%llu %llu %lld %ld %llu %llu %lld %ld\n",
                      (unsigned long long)m.st_dev, (unsigned long long)m.st_ino,
                      (long long)m.st_ctim.tv_sec, m.st_ctim.tv_nsec,
                      (unsigned long long)v.st_dev, (unsigned long long)v.st_ino,
                      (long long)v.st_ctim.tv_sec, v.st_ctim.tv_nsec);
    if (length <= 0 || length >= (int)sizeof(text)) return;
    fd = mkstemp(temp);
    if (fd < 0) return;
    if (fchmod(fd, 0640) < 0 || write(fd, text, (size_t)length) != length ||
        fsync(fd) < 0) {
        close(fd); unlink(temp); return;
    }
    if (close(fd) < 0) { unlink(temp); return; }
    if (rename(temp, ack) < 0) { unlink(temp); return; }
    ctx->applied = 1;
    ctx->applied_marker_dev = m.st_dev; ctx->applied_marker_ino = m.st_ino;
    ctx->applied_marker_time = m.st_ctim;
    ctx->applied_volume_dev = v.st_dev; ctx->applied_volume_ino = v.st_ino;
    ctx->applied_volume_time = v.st_ctim;
}

static int json_bool(const char *json, const char *key, int *value)
{
    char needle[64];
    const char *p;
    int n;

    n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof(needle))
        return -1;
    p = strstr(json, needle);
    if (!p)
        return -1;
    p = strchr(p + n, ':');
    if (!p)
        return -1;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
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

static const char *bounded_find(const char *haystack, size_t haystack_length,
                                const char *needle, size_t needle_length)
{
    size_t i;

    if (!haystack || !needle || needle_length == 0 ||
        needle_length > haystack_length)
        return NULL;
    for (i = 0; i + needle_length <= haystack_length; ++i)
        if (!memcmp(haystack + i, needle, needle_length))
            return haystack + i;
    return NULL;
}

static void metadata_clear_fields(struct airplay_ctx *ctx)
{
    if (!ctx)
        return;
    ctx->playing = 0;
    ctx->title[0] = '\0';
    ctx->artist[0] = '\0';
    ctx->album[0] = '\0';
}

static void metadata_reset(struct airplay_ctx *ctx)
{
    if (!ctx)
        return;
    metadata_clear_fields(ctx);
    ctx->metadata_parser.used = 0;
    ctx->metadata_parser.item[0] = '\0';
}

static int metadata_element(const char *item, size_t item_length,
                            const char *name, const char **value,
                            size_t *value_length)
{
    char opening[32];
    char closing[32];
    const char *start;
    const char *end;
    int opening_length;
    int closing_length;
    size_t remaining;

    opening_length = snprintf(opening, sizeof(opening), "<%s>", name);
    closing_length = snprintf(closing, sizeof(closing), "</%s>", name);
    if (opening_length < 0 || closing_length < 0 ||
        (size_t)opening_length >= sizeof(opening) ||
        (size_t)closing_length >= sizeof(closing))
        return -1;
    start = bounded_find(item, item_length, opening, (size_t)opening_length);
    if (!start)
        return -1;
    start += opening_length;
    remaining = item_length - (size_t)(start - item);
    end = bounded_find(start, remaining, closing, (size_t)closing_length);
    if (!end)
        return -1;
    *value = start;
    *value_length = (size_t)(end - start);
    return 0;
}

static void trim_ascii_space(const char **value, size_t *length)
{
    while (*length > 0 &&
           (**value == ' ' || **value == '\t' ||
            **value == '\r' || **value == '\n')) {
        ++*value;
        --*length;
    }
    while (*length > 0) {
        char c = (*value)[*length - 1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
            break;
        --*length;
    }
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int metadata_fourcc(const char *value, size_t length, char code[5])
{
    size_t i;

    trim_ascii_space(&value, &length);
    if (length == 4) {
        for (i = 0; i < 4; ++i)
            if ((unsigned char)value[i] < 0x20 ||
                (unsigned char)value[i] > 0x7e)
                return -1;
        memcpy(code, value, 4);
        code[4] = '\0';
        return 0;
    }
    if (length != 8)
        return -1;
    for (i = 0; i < 4; ++i) {
        int high = hex_nibble(value[i * 2]);
        int low = hex_nibble(value[i * 2 + 1]);
        if (high < 0 || low < 0)
            return -1;
        code[i] = (char)((high << 4) | low);
        if ((unsigned char)code[i] < 0x20 ||
            (unsigned char)code[i] > 0x7e)
            return -1;
    }
    code[4] = '\0';
    return 0;
}

static int metadata_length(const char *value, size_t length, size_t *result)
{
    size_t parsed = 0;
    size_t i;

    trim_ascii_space(&value, &length);
    if (length == 0)
        return -1;
    for (i = 0; i < length; ++i) {
        unsigned int digit;
        if (value[i] < '0' || value[i] > '9')
            return -1;
        digit = (unsigned int)(value[i] - '0');
        if (parsed > (AIRPLAY_METADATA_ITEM_MAX - digit) / 10)
            return -1;
        parsed = parsed * 10 + digit;
    }
    *result = parsed;
    return 0;
}

static int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

static int metadata_base64_decode(const char *input, size_t input_length,
                                  unsigned char *output, size_t output_size,
                                  size_t *output_length)
{
    int quartet[4];
    size_t used = 0;
    size_t quartet_used = 0;
    size_t i;
    int finished = 0;

    for (i = 0; i < input_length; ++i) {
        int value;
        char c = input[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        if (finished)
            return -1;
        value = c == '=' ? -2 : base64_value(c);
        if (value < 0 && value != -2)
            return -1;
        quartet[quartet_used++] = value;
        if (quartet_used != 4)
            continue;
        if (quartet[0] < 0 || quartet[1] < 0 ||
            (quartet[2] == -2 && quartet[3] != -2))
            return -1;
        if (used >= output_size)
            return -1;
        output[used++] = (unsigned char)((quartet[0] << 2) |
                                        (quartet[1] >> 4));
        if (quartet[2] == -2) {
            finished = 1;
        } else {
            if (used >= output_size)
                return -1;
            output[used++] = (unsigned char)((quartet[1] << 4) |
                                            (quartet[2] >> 2));
            if (quartet[3] == -2) {
                finished = 1;
            } else {
                if (quartet[3] < 0 || used >= output_size)
                    return -1;
                output[used++] = (unsigned char)((quartet[2] << 6) |
                                                quartet[3]);
            }
        }
        quartet_used = 0;
    }
    if (quartet_used != 0)
        return -1;
    *output_length = used;
    return 0;
}

static int metadata_data(const char *item, size_t item_length,
                         const char **value, size_t *value_length)
{
    static const char data_start[] = "<data";
    static const char data_end[] = "</data>";
    static const char encoding_double[] = "encoding=\"base64\"";
    static const char encoding_single[] = "encoding='base64'";
    const char *start;
    const char *opening_end;
    const char *end;
    size_t remaining;
    size_t opening_length;

    start = bounded_find(item, item_length, data_start,
                         sizeof(data_start) - 1);
    if (!start)
        return -1;
    remaining = item_length - (size_t)(start - item);
    opening_end = bounded_find(start, remaining, ">", 1);
    if (!opening_end)
        return -1;
    opening_length = (size_t)(opening_end - start);
    if (!bounded_find(start, opening_length, encoding_double,
                      sizeof(encoding_double) - 1) &&
        !bounded_find(start, opening_length, encoding_single,
                      sizeof(encoding_single) - 1))
        return -1;
    ++opening_end;
    remaining = item_length - (size_t)(opening_end - item);
    end = bounded_find(opening_end, remaining, data_end,
                       sizeof(data_end) - 1);
    if (!end)
        return -1;
    *value = opening_end;
    *value_length = (size_t)(end - opening_end);
    return 0;
}

static int metadata_valid_utf8(const unsigned char *text, size_t length)
{
    size_t i = 0;

    while (i < length) {
        unsigned char c = text[i++];
        if (c == 0)
            return 0;
        if (c < 0x80)
            continue;
        if (c >= 0xc2 && c <= 0xdf) {
            if (i >= length || text[i] < 0x80 || text[i] > 0xbf)
                return 0;
            ++i;
        } else if (c == 0xe0) {
            if (i + 1 >= length || text[i] < 0xa0 || text[i] > 0xbf ||
                text[i + 1] < 0x80 || text[i + 1] > 0xbf)
                return 0;
            i += 2;
        } else if ((c >= 0xe1 && c <= 0xec) ||
                   (c >= 0xee && c <= 0xef)) {
            if (i + 1 >= length || text[i] < 0x80 || text[i] > 0xbf ||
                text[i + 1] < 0x80 || text[i + 1] > 0xbf)
                return 0;
            i += 2;
        } else if (c == 0xed) {
            if (i + 1 >= length || text[i] < 0x80 || text[i] > 0x9f ||
                text[i + 1] < 0x80 || text[i + 1] > 0xbf)
                return 0;
            i += 2;
        } else if (c == 0xf0) {
            if (i + 2 >= length || text[i] < 0x90 || text[i] > 0xbf ||
                text[i + 1] < 0x80 || text[i + 1] > 0xbf ||
                text[i + 2] < 0x80 || text[i + 2] > 0xbf)
                return 0;
            i += 3;
        } else if (c >= 0xf1 && c <= 0xf3) {
            if (i + 2 >= length || text[i] < 0x80 || text[i] > 0xbf ||
                text[i + 1] < 0x80 || text[i + 1] > 0xbf ||
                text[i + 2] < 0x80 || text[i + 2] > 0xbf)
                return 0;
            i += 3;
        } else if (c == 0xf4) {
            if (i + 2 >= length || text[i] < 0x80 || text[i] > 0x8f ||
                text[i + 1] < 0x80 || text[i + 1] > 0xbf ||
                text[i + 2] < 0x80 || text[i + 2] > 0xbf)
                return 0;
            i += 3;
        } else {
            return 0;
        }
    }
    return 1;
}

struct bplist {
    const unsigned char *data;
    size_t length;
    size_t offset_table;
    uint8_t offset_size;
    uint8_t ref_size;
    uint64_t objects;
    uint64_t top;
};

static uint64_t read_be(const unsigned char *data, size_t length)
{
    uint64_t value = 0;
    size_t i;

    for (i = 0; i < length; ++i)
        value = (value << 8) | data[i];
    return value;
}

static int bplist_init(struct bplist *plist, const unsigned char *data,
                       size_t length)
{
    const unsigned char *trailer;
    uint64_t offset_table;
    uint64_t objects;

    if (!plist || !data || length < 40 || memcmp(data, "bplist00", 8))
        return -1;
    trailer = data + length - 32;
    objects = read_be(trailer + 8, 8);
    offset_table = read_be(trailer + 24, 8);
    if (trailer[6] < 1 || trailer[6] > 8 ||
        trailer[7] < 1 || trailer[7] > 8 ||
        objects == 0 || objects > 4096 ||
        offset_table >= length ||
        objects > (length - offset_table) / trailer[6])
        return -1;
    plist->data = data;
    plist->length = length;
    plist->offset_table = (size_t)offset_table;
    plist->offset_size = trailer[6];
    plist->ref_size = trailer[7];
    plist->objects = objects;
    plist->top = read_be(trailer + 16, 8);
    return plist->top < plist->objects ? 0 : -1;
}

static int bplist_offset(const struct bplist *plist, uint64_t object,
                         size_t *offset)
{
    size_t table_offset;
    uint64_t value;

    if (!plist || object >= plist->objects || !offset)
        return -1;
    table_offset = plist->offset_table + (size_t)object * plist->offset_size;
    if (table_offset > plist->length ||
        plist->offset_size > plist->length - table_offset)
        return -1;
    value = read_be(plist->data + table_offset, plist->offset_size);
    if (value >= plist->length)
        return -1;
    *offset = (size_t)value;
    return 0;
}

static int bplist_object_length(const struct bplist *plist, size_t *offset,
                                unsigned char info, uint64_t *length)
{
    size_t pos = *offset;
    unsigned char marker;
    unsigned char bytes;

    if (info < 0x0f) {
        *length = info;
        return 0;
    }
    if (pos >= plist->length)
        return -1;
    marker = plist->data[pos++];
    if ((marker >> 4) != 0x1)
        return -1;
    bytes = (unsigned char)1u << (marker & 0x0f);
    if (bytes > 8 || bytes > plist->length - pos)
        return -1;
    *length = read_be(plist->data + pos, bytes);
    *offset = pos + bytes;
    return 0;
}

static int utf8_put(char *out, size_t out_size, size_t *used, uint32_t code)
{
    unsigned char bytes[3];
    size_t count;

    if (code == 0 || (code >= 0xd800 && code <= 0xdfff))
        return -1;
    if (code < 0x80) {
        bytes[0] = (unsigned char)code;
        count = 1;
    } else if (code < 0x800) {
        bytes[0] = (unsigned char)(0xc0 | (code >> 6));
        bytes[1] = (unsigned char)(0x80 | (code & 0x3f));
        count = 2;
    } else if (code < 0x10000) {
        bytes[0] = (unsigned char)(0xe0 | (code >> 12));
        bytes[1] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | (code & 0x3f));
        count = 3;
    } else {
        return -1;
    }
    if (*used + count >= out_size)
        return -1;
    memcpy(out + *used, bytes, count);
    *used += count;
    out[*used] = '\0';
    return 0;
}

static int bplist_copy_string(const struct bplist *plist, uint64_t object,
                              char *out, size_t out_size)
{
    size_t offset;
    size_t pos;
    uint64_t length;
    uint64_t i;
    unsigned char marker;
    unsigned char kind;
    size_t used = 0;

    if (!out || out_size == 0 ||
        bplist_offset(plist, object, &offset) < 0)
        return -1;
    marker = plist->data[offset++];
    kind = marker >> 4;
    if (kind != 0x5 && kind != 0x6)
        return -1;
    if (bplist_object_length(plist, &offset, marker & 0x0f, &length) < 0)
        return -1;
    pos = offset;
    if (kind == 0x5) {
        if (length >= out_size || length > plist->length - pos)
            return -1;
        memcpy(out, plist->data + pos, (size_t)length);
        out[length] = '\0';
        return metadata_valid_utf8((const unsigned char *)out,
                                   (size_t)length) ? 0 : -1;
    }
    if (length > (plist->length - pos) / 2)
        return -1;
    for (i = 0; i < length; ++i) {
        uint32_t code = (uint32_t)read_be(plist->data + pos + i * 2, 2);
        if (utf8_put(out, out_size, &used, code) < 0)
            return -1;
    }
    return 0;
}

static int bplist_dict_get(const struct bplist *plist, uint64_t dict,
                           const char *key, uint64_t *value)
{
    size_t offset;
    size_t keys;
    uint64_t count;
    uint64_t i;
    unsigned char marker;
    char name[96];

    if (bplist_offset(plist, dict, &offset) < 0)
        return -1;
    marker = plist->data[offset++];
    if ((marker >> 4) != 0xd ||
        bplist_object_length(plist, &offset, marker & 0x0f, &count) < 0 ||
        count > 1024)
        return -1;
    keys = offset;
    if (count > (plist->length - keys) / plist->ref_size / 2)
        return -1;
    for (i = 0; i < count; ++i) {
        size_t key_offset = keys + (size_t)i * plist->ref_size;
        size_t value_offset = keys + (size_t)(count + i) * plist->ref_size;
        uint64_t key_object = read_be(plist->data + key_offset,
                                      plist->ref_size);

        if (bplist_copy_string(plist, key_object, name, sizeof(name)) == 0 &&
            !strcmp(name, key)) {
            *value = read_be(plist->data + value_offset, plist->ref_size);
            return *value < plist->objects ? 0 : -1;
        }
    }
    return -1;
}

static void metadata_process_ap2_now_playing(struct airplay_ctx *ctx,
                                             const unsigned char *data,
                                             size_t length)
{
    struct bplist plist;
    uint64_t object;
    uint64_t inner;
    uint64_t fields;
    char type[64];

    if (length > AIRPLAY_METADATA_AP2_PLIST_MAX ||
        bplist_init(&plist, data, length) < 0 ||
        bplist_dict_get(&plist, plist.top, "type", &object) < 0 ||
        bplist_copy_string(&plist, object, type, sizeof(type)) < 0 ||
        strcmp(type, "updateMRNowPlayingInfo") ||
        bplist_dict_get(&plist, plist.top, "params", &inner) < 0 ||
        bplist_dict_get(&plist, inner, "params", &fields) < 0)
        return;

#define COPY_AP2_FIELD(key, target) \
    do { \
        if (bplist_dict_get(&plist, fields, (key), &object) == 0) \
            (void)bplist_copy_string(&plist, object, (target), \
                                     AIRPLAY_METADATA_FIELD_MAX + 1); \
    } while (0)
    COPY_AP2_FIELD("kMRMediaRemoteNowPlayingInfoTitle", ctx->title);
    COPY_AP2_FIELD("kMRMediaRemoteNowPlayingInfoArtist", ctx->artist);
    COPY_AP2_FIELD("kMRMediaRemoteNowPlayingInfoAlbum", ctx->album);
#undef COPY_AP2_FIELD
    if (ctx->title[0] || ctx->artist[0] || ctx->album[0])
        ctx->playing = 1;
}

static int metadata_process_item(struct airplay_ctx *ctx,
                                 const char *item, size_t item_length)
{
    const char *value;
    const char *encoded;
    size_t value_length;
    size_t encoded_length;
    size_t declared_length;
    size_t decoded_length;
    unsigned char decoded[AIRPLAY_METADATA_FIELD_MAX + 1];
    char type[5];
    char code[5];
    char *target;

    if (metadata_element(item, item_length, "type",
                         &value, &value_length) < 0 ||
        metadata_fourcc(value, value_length, type) < 0 ||
        metadata_element(item, item_length, "code",
                         &value, &value_length) < 0 ||
        metadata_fourcc(value, value_length, code) < 0 ||
        metadata_element(item, item_length, "length",
                         &value, &value_length) < 0 ||
        metadata_length(value, value_length, &declared_length) < 0)
        return -1;
    if (!strcmp(type, "ssnc") && !strcmp(code, "pbeg")) {
        metadata_clear_fields(ctx);
        ctx->playing = 1;
        return 0;
    }
    if (!strcmp(type, "ssnc") && !strcmp(code, "pres")) {
        ctx->playing = 1;
        return 0;
    }
    if (!strcmp(type, "ssnc") &&
        (!strcmp(code, "pend") || !strcmp(code, "paus"))) {
        metadata_clear_fields(ctx);
        return 0;
    }
    if (!strcmp(type, "ssnc") && !strcmp(code, "copl")) {
        unsigned char decoded_plist[AIRPLAY_METADATA_AP2_PLIST_MAX];

        if (declared_length <= sizeof(decoded_plist) &&
            metadata_data(item, item_length, &encoded, &encoded_length) == 0 &&
            metadata_base64_decode(encoded, encoded_length, decoded_plist,
                                   sizeof(decoded_plist), &decoded_length) == 0 &&
            decoded_length == declared_length)
            metadata_process_ap2_now_playing(ctx, decoded_plist,
                                             decoded_length);
        return 0;
    }
    if (strcmp(type, "core"))
        return 0;
    if (!strcmp(code, "minm"))
        target = ctx->title;
    else if (!strcmp(code, "asar"))
        target = ctx->artist;
    else if (!strcmp(code, "asal"))
        target = ctx->album;
    else
        return 0;
    if (declared_length > AIRPLAY_METADATA_FIELD_MAX ||
        metadata_data(item, item_length, &encoded, &encoded_length) < 0 ||
        metadata_base64_decode(encoded, encoded_length, decoded,
                               sizeof(decoded), &decoded_length) < 0 ||
        decoded_length != declared_length)
        return -1;
    if (decoded_length > 0 && decoded[decoded_length - 1] == '\0')
        --decoded_length;
    if (!metadata_valid_utf8(decoded, decoded_length))
        return -1;
    memcpy(target, decoded, decoded_length);
    target[decoded_length] = '\0';
    return 0;
}

static size_t metadata_start_suffix(const char *buffer, size_t length)
{
    static const char start[] = "<item>";
    size_t keep;

    for (keep = length < sizeof(start) - 1 ? length : sizeof(start) - 2;
         keep > 0; --keep)
        if (!memcmp(buffer + length - keep, start, keep))
            return keep;
    return 0;
}

static void metadata_parser_feed(struct airplay_ctx *ctx,
                                 const char *input, size_t input_length)
{
    static const char item_start[] = "<item>";
    static const char item_end[] = "</item>";
    size_t i;

    for (i = 0; i < input_length; ++i) {
        struct airplay_metadata_parser *parser = &ctx->metadata_parser;
        const char *start;
        const char *end;
        size_t complete_length;
        size_t keep;

        if (input[i] == '\0') {
            parser->used = 0;
            parser->item[0] = '\0';
            continue;
        }
        if (parser->used >= AIRPLAY_METADATA_ITEM_MAX) {
            parser->used = 0;
            parser->item[0] = '\0';
        }
        parser->item[parser->used++] = input[i];
        parser->item[parser->used] = '\0';
        for (;;) {
            start = bounded_find(parser->item, parser->used, item_start,
                                 sizeof(item_start) - 1);
            if (!start) {
                keep = metadata_start_suffix(parser->item, parser->used);
                if (keep > 0)
                    memmove(parser->item,
                            parser->item + parser->used - keep, keep);
                parser->used = keep;
                parser->item[parser->used] = '\0';
                break;
            }
            if (start != parser->item) {
                parser->used -= (size_t)(start - parser->item);
                memmove(parser->item, start, parser->used);
                parser->item[parser->used] = '\0';
            }
            end = bounded_find(parser->item, parser->used, item_end,
                               sizeof(item_end) - 1);
            if (!end) {
                if (parser->used >= AIRPLAY_METADATA_ITEM_MAX) {
                    parser->used = 0;
                    parser->item[0] = '\0';
                }
                break;
            }
            complete_length = (size_t)(end - parser->item) +
                              sizeof(item_end) - 1;
            (void)metadata_process_item(ctx, parser->item, complete_length);
            parser->used -= complete_length;
            if (parser->used > 0)
                memmove(parser->item, parser->item + complete_length,
                        parser->used);
            parser->item[parser->used] = '\0';
        }
    }
}

static int metadata_fifo_open(struct airplay_ctx *ctx)
{
    struct stat status;
    int flags;

    if (ctx->metadata_fd >= 0)
        return 0;
    if (lstat(ctx->metadata_path, &status) < 0) {
        if (errno != ENOENT || mkfifo(ctx->metadata_path, 0600) < 0)
            return -1;
    } else if (!S_ISFIFO(status.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    ctx->metadata_fd = open(ctx->metadata_path, O_RDWR | O_NONBLOCK);
    if (ctx->metadata_fd < 0)
        return -1;
    flags = fcntl(ctx->metadata_fd, F_GETFD);
    if (flags >= 0)
        (void)fcntl(ctx->metadata_fd, F_SETFD, flags | FD_CLOEXEC);
    return 0;
}

static void metadata_fifo_close(struct airplay_ctx *ctx)
{
    if (!ctx)
        return;
    if (ctx->metadata_fd >= 0)
        close(ctx->metadata_fd);
    ctx->metadata_fd = -1;
    metadata_reset(ctx);
}

static void metadata_fifo_drain(struct airplay_ctx *ctx)
{
    char buffer[1024];
    int reads;

    for (reads = 0; reads < AIRPLAY_METADATA_READ_MAX; ++reads) {
        ssize_t length = read(ctx->metadata_fd, buffer, sizeof(buffer));
        if (length > 0) {
            metadata_parser_feed(ctx, buffer, (size_t)length);
            continue;
        }
        if (length < 0 && errno == EINTR) {
            --reads;
            continue;
        }
        if (length < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (length < 0)
            metadata_fifo_close(ctx);
        return;
    }
}

static int json_append_raw(char *buffer, size_t size, size_t *used,
                           const char *text)
{
    size_t length = strlen(text);
    if (*used + length >= size)
        return -1;
    memcpy(buffer + *used, text, length);
    *used += length;
    buffer[*used] = '\0';
    return 0;
}

static int json_append_string(char *buffer, size_t size, size_t *used,
                              const char *text)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)text;

    if (json_append_raw(buffer, size, used, "\"") < 0)
        return -1;
    while (*p) {
        char escaped[7];
        size_t escaped_length;
        if (*p == '"' || *p == '\\') {
            escaped[0] = '\\';
            escaped[1] = (char)*p;
            escaped_length = 2;
        } else if (*p < 0x20) {
            escaped[0] = '\\';
            escaped[1] = 'u';
            escaped[2] = '0';
            escaped[3] = '0';
            escaped[4] = hex[*p >> 4];
            escaped[5] = hex[*p & 0x0f];
            escaped_length = 6;
        } else {
            escaped[0] = (char)*p;
            escaped_length = 1;
        }
        if (*used + escaped_length >= size)
            return -1;
        memcpy(buffer + *used, escaped, escaped_length);
        *used += escaped_length;
        buffer[*used] = '\0';
        ++p;
    }
    return json_append_raw(buffer, size, used, "\"");
}

static int metadata_append_status(const struct airplay_ctx *ctx,
                                  char *buffer, size_t size, size_t *used)
{
    if (json_append_raw(buffer, size, used,
                        ctx->playing ?
                        ",\"playback_state\":\"playing\",\"source\":\"airplay\"" :
                        ",\"playback_state\":\"stopped\"") < 0)
        return -1;
#define APPEND_FIELD(key, field) \
    do { \
        if ((field)[0] && \
            (json_append_raw(buffer, size, used, ",\"" key "\":") < 0 || \
             json_append_string(buffer, size, used, (field)) < 0)) \
            return -1; \
    } while (0)
    APPEND_FIELD("title", ctx->title);
    APPEND_FIELD("artist", ctx->artist);
    APPEND_FIELD("album", ctx->album);
#undef APPEND_FIELD
    return 0;
}

static int child_alive(pid_t pid)
{
    return pid > 0 && kill(pid, 0) == 0;
}

/* NQPTP binds its control port (UDP 9000) on loopback before it serves
 * clients. 1.2.9 no longer creates /dev/shm/nqptp at startup -- each client's
 * region is made when that client first names it -- so the bound control port,
 * not the shared-memory file, is the readiness signal for every version. */
#define NQPTP_CONTROL_PORT 9000
static int nqptp_control_bound(const char *table)
{
    char line[256], address[9];
    unsigned int port;
    int bound = 0;
    FILE *f = fopen(table, "r");
    if (!f)
        return 0;
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    while (!bound && fgets(line, sizeof(line), f))
        bound = sscanf(line, " %*u: %8[0-9A-Fa-f]:%x", address, &port) == 2 &&
                port == NQPTP_CONTROL_PORT &&
                (!strcmp(address, "0100007F") || !strcmp(address, "00000000"));
    fclose(f);
    return bound;
}

static int wait_for_nqptp(const struct airplay_ctx *ctx, int attempts)
{
    int i;
    for (i = 0; i < attempts; ++i) {
        if (!child_alive(ctx->nqptp_pid))
            return 0;
        if (nqptp_control_bound(ctx->nqptp_udp_table))
            return 1;
        usleep(100000);
    }
    return 0;
}

static int child_running(pid_t *pid)
{
    int status;
    pid_t result;

    if (!pid || *pid <= 0)
        return 0;
    result = waitpid(*pid, &status, WNOHANG);
    if (result == *pid) {
        *pid = -1;
        return 0;
    }
    return result < 0 ? 0 : child_alive(*pid);
}

static int wait_for_runtime_file(const struct airplay_ctx *ctx,
                                 const char *relative, int attempts)
{
    char path[256];
    int i;

    if (!ctx || !relative || attempts < 1)
        return 0;
    if (snprintf(path, sizeof(path), "%s%s", ctx->runtime_root, relative) < 0)
        return 0;
    for (i = 0; i < attempts; ++i) {
        if (access(path, F_OK) == 0)
            return 1;
        usleep(100000);
    }
    return 0;
}

static int reap(struct airplay_ctx *ctx)
{
    int status;
    pid_t pid;
    int lost = 0;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == ctx->nqptp_pid) {
            ctx->nqptp_pid = -1;
            lost = 1;
        }
        if (pid == ctx->audio_pid) {
            ctx->audio_pid = -1;
            lost = 1;
        }
        if (pid == ctx->engine_pid) {
            ctx->engine_pid = -1;
            lost = 1;
        }
        if (pid == ctx->shairport_pid) {
            /* Not fatal: it exits whenever Avahi is unreachable. NQPTP and
             * the audio bridge stay up, and airplay_mdns_poll starts it
             * again once discovery has settled. */
            ctx->shairport_pid = -1;
            if (ctx->enabled) {
                airplay_shairport_exited(ctx, airplay_monotonic_ms());
                le_log_warn("airplayd: Shairport Sync exited; restarting it in %llu ms once mDNS is ready",
                            (unsigned long long)ctx->shairport_backoff_ms);
            }
        }
        if (pid == ctx->sendspin_pid) {
            /* Not an AirPlay child: never tears the receiver down. A crash
             * soon after start backs off exponentially. */
            uint64_t now = airplay_monotonic_ms();
            ctx->sendspin_pid = -1;
            if (now - ctx->sendspin_started_ms >= SENDSPIN_HEALTHY_RUN_MS)
                ctx->sendspin_backoff_ms = SENDSPIN_BACKOFF_MIN_MS;
            else if (ctx->sendspin_backoff_ms < SENDSPIN_BACKOFF_MAX_MS)
                ctx->sendspin_backoff_ms *= 2;
            if (ctx->sendspin_backoff_ms > SENDSPIN_BACKOFF_MAX_MS)
                ctx->sendspin_backoff_ms = SENDSPIN_BACKOFF_MAX_MS;
            ctx->sendspin_next_start_ms = now + ctx->sendspin_backoff_ms;
            le_log_warn("airplayd: Sendspin player exited; retry in %llu ms",
                        (unsigned long long)ctx->sendspin_backoff_ms);
        }
    }
    return lost;
}

static void stop_child(pid_t *pid)
{
    int status;
    int i;

    if (!pid || *pid <= 0)
        return;
    (void)kill(*pid, SIGTERM);
    for (i = 0; i < 20; ++i) {
        if (waitpid(*pid, &status, WNOHANG) == *pid) {
            *pid = -1;
            return;
        }
        usleep(100000);
    }
    (void)kill(*pid, SIGKILL);
    (void)waitpid(*pid, &status, 0);
    *pid = -1;
}

static pid_t spawn_nqptp(const struct airplay_ctx *ctx)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    execl(AIRPLAY_CHROOT, AIRPLAY_CHROOT, "chroot", ctx->runtime_root,
          ctx->nqptp_path, (char *)NULL);
    _exit(127);
}

static pid_t spawn_shairport(const struct airplay_ctx *ctx)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    execl(AIRPLAY_CHROOT, AIRPLAY_CHROOT, "chroot", ctx->runtime_root,
          ctx->shairport_path,
          "--configfile", ctx->config_path, (char *)NULL);
    _exit(127);
}

static pid_t spawn_audio(const struct airplay_ctx *ctx)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    execl(AIRPLAY_CHROOT, AIRPLAY_CHROOT, "chroot", ctx->runtime_root,
          ctx->audio_path, (char *)NULL);
    _exit(127);
}

static int runtime_path_ok(const struct airplay_ctx *ctx, const char *relative,
                           int mode)
{
    char path[256];
    if (snprintf(path, sizeof(path), "%s%s", ctx->runtime_root, relative) >=
        (int)sizeof(path))
        return 0;
    return access(path, mode) == 0;
}

/* The payload really carries the player; older airplay2 payloads do not. */
static int sendspin_available(const struct airplay_ctx *ctx)
{
    return runtime_path_ok(ctx, ctx->sendspin_path, X_OK);
}

static int sendspin_sink_ready(const struct airplay_ctx *ctx)
{
    char path[256];
    struct stat st;
    if (snprintf(path, sizeof(path), "%s%s", ctx->runtime_root,
                 SENDSPIN_SINK_RELATIVE) >= (int)sizeof(path))
        return 0;
    return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

/* The player is a static executable shipped in the payload and runs from the
 * mounted payload outside the sandbox: it needs none of the payload's
 * libraries, and does need audiod's socket and its state file on /data. */
/* The owner's "play without pairing" choice, one plain file beside the state
 * file: -1 when the owner has never set it, 1 only for an explicit "1", else 0.
 * An unset choice is not passed to the player, so a payload that predates the
 * option still starts. */
static int sendspin_unpaired_setting(const struct airplay_ctx *ctx)
{
    char path[sizeof(ctx->sendspin_state) + 16], value[4] = "";
    int fd, n;

    if (snprintf(path, sizeof(path), "%s.unpaired", ctx->sendspin_state) >= (int)sizeof(path))
        return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -1;
    n = (int)read(fd, value, sizeof(value) - 1);
    close(fd);
    return (n > 0 && value[0] == '1') ? 1 : 0;
}

static int sendspin_unpaired_access(const struct airplay_ctx *ctx)
{
    return sendspin_unpaired_setting(ctx) == 1;
}

/* Stores the choice atomically, then restarts the player so it applies. */
static int sendspin_set_unpaired(struct airplay_ctx *ctx, int enabled)
{
    char path[sizeof(ctx->sendspin_state) + 16], temp[sizeof(ctx->sendspin_state) + 20];
    const char *text = enabled ? "1\n" : "0\n";
    size_t length = strlen(text);
    int fd;

    if (snprintf(path, sizeof(path), "%s.unpaired", ctx->sendspin_state) >= (int)sizeof(path) ||
        snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp))
        return -1;
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    if (write(fd, text, length) != (ssize_t)length || fsync(fd) != 0) {
        close(fd);
        unlink(temp);
        return -1;
    }
    close(fd);
    if (rename(temp, path) != 0) {
        unlink(temp);
        return -1;
    }
    if (ctx->sendspin_pid > 0) {
        stop_child(&ctx->sendspin_pid);
        le_log_info("airplayd: Sendspin player stopped to apply the pairing setting");
    }
    return 0;
}

static pid_t spawn_sendspin(const struct airplay_ctx *ctx)
{
    char name[96], path[256];
    int setting;
    pid_t pid;

    /* Advertise the device's own host name, as AirPlay does. */
    if (gethostname(name, sizeof(name)) != 0 || !name[0])
        snprintf(name, sizeof(name), "LibreEcho");
    name[sizeof(name) - 1] = '\0';
    if (snprintf(path, sizeof(path), "%s%s", ctx->runtime_root, ctx->sendspin_path) >=
        (int)sizeof(path))
        return -1;
    pid = fork();
    if (pid != 0)
        return pid;
    setting = sendspin_unpaired_setting(ctx);
    if (setting < 0)
        execl(path, path, "--run", "--quiet", "--name", name,
              "--state-file", ctx->sendspin_state, (char *)NULL);
    else
        execl(path, path, "--run", "--quiet", "--name", name,
              "--state-file", ctx->sendspin_state,
              "--unpaired-access", setting ? "on" : "off", (char *)NULL);
    _exit(127);
}

/* Start or stop the player to match intent and the engine's readiness. It
 * only runs while the engine is up and serving its Sendspin sink. */
static void sendspin_poll(struct airplay_ctx *ctx)
{
    uint64_t now;

    if (!ctx->sendspin_wanted || !child_alive(ctx->engine_pid) ||
        !sendspin_sink_ready(ctx) || !sendspin_available(ctx)) {
        if (ctx->sendspin_pid > 0) {
            stop_child(&ctx->sendspin_pid);
            le_log_info("airplayd: Sendspin player stopped");
        }
        return;
    }
    if (ctx->sendspin_pid > 0)
        return;
    now = airplay_monotonic_ms();
    if (now < ctx->sendspin_next_start_ms)
        return;
    ctx->sendspin_pid = spawn_sendspin(ctx);
    ctx->sendspin_started_ms = now;
    if (ctx->sendspin_pid < 0) {
        ctx->sendspin_next_start_ms = now + ctx->sendspin_backoff_ms;
        return;
    }
    le_log_info("airplayd: Sendspin player started");
}

/* Forget every paired server: stop the player, then remove its state file
 * (pairing records, Pairing PSK and identity), so the next start provisions
 * a fresh identity and a new pairing token.  The player is stopped first so
 * it cannot rewrite what was removed.  A running intent restarts it through
 * the normal poll.  Absent state is already reset. */
static int sendspin_reset_pairing(struct airplay_ctx *ctx)
{
    char dir[sizeof(ctx->sendspin_state)];
    char *slash;
    int fd;

    if (ctx->sendspin_pid > 0) {
        stop_child(&ctx->sendspin_pid);
        le_log_info("airplayd: Sendspin player stopped for a pairing reset");
    }
    if (unlink(ctx->sendspin_state) != 0 && errno != ENOENT)
        return -1;
    /* Make the removal durable before reporting success. */
    snprintf(dir, sizeof(dir), "%s", ctx->sendspin_state);
    slash = strrchr(dir, '/');
    if (slash) {
        if (slash == dir)
            slash[1] = '\0';
        else
            *slash = '\0';
        fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) {
            (void)fsync(fd);
            close(fd);
        }
    }
    ctx->sendspin_backoff_ms = SENDSPIN_BACKOFF_MIN_MS;
    ctx->sendspin_next_start_ms = 0;
    sendspin_poll(ctx);
    le_log_info("airplayd: Sendspin pairing reset");
    return 0;
}

/* The engine feeds the speaker's DMA ring. At normal priority, wake word,
 * speech and sound detection on a busy CPU can starve it long enough to
 * underrun (heard as music cutting out while a microwave beeped). Give it a
 * modest real-time priority; the kernel's RT throttling still leaves the
 * other cores' work room if it ever spins. Fall back to a high nice value
 * where real-time scheduling is refused. */
#define ENGINE_RT_PRIORITY 20
#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000 /* Linux uapi; children start normal */
#endif
#define ENGINE_FALLBACK_NICE (-10)

static void engine_raise_priority(void)
{
    struct sched_param param;

    memset(&param, 0, sizeof(param));
    param.sched_priority = ENGINE_RT_PRIORITY;
    if (sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &param) == 0)
        return;
    (void)setpriority(PRIO_PROCESS, 0, ENGINE_FALLBACK_NICE);
}

static pid_t spawn_engine(const struct airplay_ctx *ctx)
{
    pid_t pid = fork();
    if (pid != 0)
        return pid;
    engine_raise_priority();
    execl(AIRPLAY_CHROOT, AIRPLAY_CHROOT, "chroot", ctx->runtime_root,
          ctx->engine_path, (char *)NULL);
    _exit(127);
}

/* The shared supervisor owns D-Bus and Avahi for the whole image. This
 * controller only asks whether that responder is ready: it never starts,
 * stops or restarts one of its own, so discovery work cannot take AirPlay
 * audio down and two responders can never race for the same records. */
static int mdns_ready(const struct airplay_ctx *ctx)
{
    struct stat state;
    if (le_mdns_status(ctx->mdns_socket) == 1)
        return 1;
    return lstat(LE_MDNS_BUS_SOCKET, &state) == 0 && S_ISSOCK(state.st_mode);
}

static int set_enabled(struct airplay_ctx *ctx, int enabled)
{
    int i;
    if (enabled == ctx->enabled && (!enabled ||
                                    (child_alive(ctx->engine_pid) &&
                                     child_alive(ctx->nqptp_pid) &&
                                     child_alive(ctx->audio_pid) &&
                                     (child_alive(ctx->shairport_pid) ||
                                      ctx->shairport_retry_ms) &&
                                     ctx->metadata_fd >= 0)))
        return 0;
    if (!enabled) {
        stop_child(&ctx->shairport_pid);
        ctx->shairport_retry_ms = 0;
        stop_child(&ctx->audio_pid);
        (void)airplay_master_end(ctx);
        stop_child(&ctx->nqptp_pid);
        ctx->enabled = 0;
        metadata_fifo_close(ctx);
        le_log_info("airplayd: AirPlay 2 disabled");
        return 0;
    }
    char path[256];
#define RUNTIME_ACCESS(relative, mode) \
    (snprintf(path, sizeof(path), "%s%s", ctx->runtime_root, (relative)), \
     access(path, (mode)) < 0)
    if (access(AIRPLAY_CHROOT, X_OK) < 0 ||
        RUNTIME_ACCESS(ctx->nqptp_path, X_OK) ||
        RUNTIME_ACCESS(ctx->audio_path, X_OK) ||
        RUNTIME_ACCESS(ctx->engine_path, X_OK) ||
        RUNTIME_ACCESS(ctx->shairport_path, X_OK) ||
        RUNTIME_ACCESS(ctx->config_path, R_OK) ||
        !child_alive(ctx->engine_pid)) {
#undef RUNTIME_ACCESS
        return -1;
    }
#undef RUNTIME_ACCESS
    /* Discovery is an external dependency. AirPlay audio is still started when
     * the shared responder is unavailable, but the state is reported so the
     * caller can surface a degraded, undiscoverable integration. */
    if (!mdns_ready(ctx))
        le_log_warn("airplayd: shared mDNS supervisor is not ready; AirPlay is not discoverable");
    ctx->nqptp_pid = spawn_nqptp(ctx);
    if (ctx->nqptp_pid < 0)
        goto fail;
    if (!wait_for_nqptp(ctx, 50))
        goto fail;
    ctx->audio_pid = spawn_audio(ctx);
    if (ctx->audio_pid < 0)
        goto fail;
    metadata_reset(ctx);
    if (metadata_fifo_open(ctx) < 0)
        goto fail;
    airplay_mdns_generation_read(LE_MDNS_BUS_SOCKET, LE_MDNS_AVAHI_PIDFILE,
                                 &ctx->shairport_mdns);
    ctx->shairport_mdns_deferred = 0;
    ctx->shairport_retry_ms = 0;
    ctx->shairport_backoff_ms = 0;
    ctx->shairport_started_ms = airplay_monotonic_ms();
    ctx->shairport_pid = spawn_shairport(ctx);
    if (ctx->shairport_pid < 0)
        goto fail;
    /* A successful fork is not a successful enable: a child may reject its
     * configuration or a required runtime mount may still be absent. */
    for (i = 0; i < 20; ++i) {
        if (!child_running(&ctx->nqptp_pid) || !child_running(&ctx->audio_pid))
            goto fail;
        /* Shairport Sync exits when Avahi is not up yet (boot, a responder
         * restart): retried by airplay_mdns_poll, not a failed enable. */
        if (ctx->shairport_pid > 0 && !child_running(&ctx->shairport_pid))
            airplay_shairport_exited(ctx, airplay_monotonic_ms());
        usleep(100000);
    }
    ctx->enabled = 1;
    le_log_info("airplayd: AirPlay 2 enabled (NQPTP, Shairport Sync)");
    return 0;
fail:
    stop_child(&ctx->shairport_pid);
    metadata_fifo_close(ctx);
    stop_child(&ctx->audio_pid);
    stop_child(&ctx->nqptp_pid);
    return -1;
}

static void airplay_shairport_start(struct airplay_ctx *ctx,
                                    const struct airplay_mdns_generation *live,
                                    uint64_t now)
{
    ctx->shairport_mdns = *live;
    ctx->shairport_mdns_deferred = 0;
    ctx->shairport_started_ms = now;
    ctx->shairport_pid = spawn_shairport(ctx);
    if (ctx->shairport_pid < 0) {
        ctx->shairport_pid = -1;
        airplay_shairport_exited(ctx, now);
        le_log_warn("airplayd: Shairport Sync could not be started");
        return;
    }
    ctx->shairport_retry_ms = 0;
}

static void airplay_mdns_poll(struct airplay_ctx *ctx)
{
    static uint64_t last_check_ms;
    char target[256];
    struct airplay_mdns_generation live;
    uint64_t now = airplay_monotonic_ms();
    int result, settled;

    if (last_check_ms && now - last_check_ms < AIRPLAY_LED_BRIDGE_CHECK_MS)
        return;
    last_check_ms = now;
    if (!ctx->enabled)
        return;
    if (snprintf(target, sizeof(target), "%s%s", ctx->runtime_root,
                 AIRPLAY_SANDBOX_BUS_SOCKET) >= (int)sizeof(target))
        return;
    result = airplay_socket_bridge_refresh(LE_MDNS_BUS_SOCKET, target);
    if (result > 0)
        le_log_info("airplayd: D-Bus socket bridge re-attached to the live shared bus");
    else if (result < 0)
        le_log_warn("airplayd: D-Bus socket bridge re-attach failed: %s", strerror(errno));
    airplay_mdns_generation_read(LE_MDNS_BUS_SOCKET, LE_MDNS_AVAHI_PIDFILE, &live);
    settled = airplay_mdns_settled(ctx, &live,
                                   le_mdns_status(ctx->mdns_socket) == 1, now);
    if (ctx->shairport_pid <= 0) {
        if (ctx->shairport_retry_ms && settled && now >= ctx->shairport_retry_ms) {
            airplay_shairport_start(ctx, &live, now);
            if (ctx->shairport_pid > 0)
                le_log_info("airplayd: Shairport Sync restarted against the shared mDNS responder");
        }
        return;
    }
    if (!airplay_mdns_restart_due(&ctx->shairport_mdns, &live, settled,
                                  ctx->playing)) {
        if (settled && ctx->playing && !ctx->shairport_mdns_deferred &&
            memcmp(&ctx->shairport_mdns, &live, sizeof(live)) != 0) {
            le_log_info("airplayd: shared mDNS responder restarted; re-registering after playback");
            ctx->shairport_mdns_deferred = 1;
        }
        return;
    }
    stop_child(&ctx->shairport_pid);
    airplay_shairport_start(ctx, &live, now);
    if (ctx->shairport_pid > 0)
        le_log_info("airplayd: Shairport Sync restarted to re-register with the restarted mDNS responder");
}

/* A host name change is republished by the shared supervisor, which renders
 * its records from the current host name. This controller no longer owns that
 * stack, so a refresh only reports whether the external dependency is
 * available. */
static int refresh_hostname(struct airplay_ctx *ctx)
{
    if (!ctx->enabled)
        return 0;
    if (!mdns_ready(ctx))
        return -1;
    le_log_info("airplayd: shared mDNS supervisor ready after hostname change");
    return 0;
}

static int request(struct airplay_ctx *ctx, char *message,
                   char *response, size_t response_size)
{
    char command[64];
    char *args;
    unsigned long id;
    int enabled;

    if (le_adapter_parse_request(message, command, sizeof(command), &args, &id) < 0)
        return le_adapter_respond_err(response, response_size, 0, "malformed request");
    if (!strcmp(command, "status")) {
        char data[LE_ADAPTER_MSG_MAX - 128];
        char path[256];
        int available = access(AIRPLAY_CHROOT, X_OK) == 0;
        int mdns = mdns_ready(ctx);
        int length;
        size_t used;
#define RUNTIME_AVAILABLE(relative, mode) \
        (snprintf(path, sizeof(path), "%s%s", ctx->runtime_root, (relative)), \
         access(path, (mode)) == 0)
        available = available && child_alive(ctx->engine_pid) &&
                    RUNTIME_AVAILABLE(ctx->nqptp_path, X_OK) &&
                    RUNTIME_AVAILABLE(ctx->audio_path, X_OK) &&
                    RUNTIME_AVAILABLE(ctx->engine_path, X_OK) &&
                    RUNTIME_AVAILABLE(ctx->shairport_path, X_OK) &&
                    RUNTIME_AVAILABLE(ctx->config_path, R_OK);
#undef RUNTIME_AVAILABLE
        length = snprintf(data, sizeof(data),
                          "{\"available\":%s,\"enabled\":%s,\"engine_running\":%s,\"mdns_running\":%s,\"nqptp_running\":%s,\"audio_running\":%s,\"shairport_running\":%s,"
                          "\"sendspin_available\":%s,\"sendspin_enabled\":%s,\"sendspin_running\":%s,\"sendspin_unpaired_access\":%s",
                          available ? "true" : "false",
                          ctx->enabled ? "true" : "false",
                          child_alive(ctx->engine_pid) ? "true" : "false",
                          mdns ? "true" : "false",
                          child_alive(ctx->nqptp_pid) ? "true" : "false",
                          child_alive(ctx->audio_pid) ? "true" : "false",
                          child_alive(ctx->shairport_pid) ? "true" : "false",
                          sendspin_available(ctx) ? "true" : "false",
                          ctx->sendspin_wanted ? "true" : "false",
                          child_alive(ctx->sendspin_pid) ? "true" : "false",
                          sendspin_unpaired_access(ctx) ? "true" : "false");
        if (length < 0 || (size_t)length >= sizeof(data))
            return le_adapter_respond_err(response, response_size, id,
                                          "status response overflow");
        used = (size_t)length;
        if (metadata_append_status(ctx, data, sizeof(data), &used) < 0 ||
            json_append_raw(data, sizeof(data), &used, "}") < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "status response overflow");
        return le_adapter_respond_ok(response, response_size, id, data);
    }
    if (!strcmp(command, "set_enabled")) {
        if (json_bool(args, "enabled", &enabled) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "enabled must be boolean");
        /* AirPlay 2 was removed from this build: the receiver can be stopped, never started.
           This controller stays because it also runs the shared audio engine and Sendspin. */
        if (enabled)
            return le_adapter_respond_err(response, response_size, id,
                                          "AirPlay 2 is not part of this build");
        if (set_enabled(ctx, 0) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "AirPlay 2 binaries or configuration are unavailable");
        return le_adapter_respond_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_sendspin_enabled")) {
        if (json_bool(args, "enabled", &enabled) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "enabled must be boolean");
        if (enabled && !sendspin_available(ctx))
            return le_adapter_respond_err(response, response_size, id,
                                          "Sendspin is not installed in the audio feature");
        ctx->sendspin_wanted = enabled;
        ctx->sendspin_backoff_ms = SENDSPIN_BACKOFF_MIN_MS;
        ctx->sendspin_next_start_ms = 0;
        sendspin_poll(ctx);
        le_log_info("airplayd: Sendspin %s", enabled ? "enabled" : "disabled");
        return le_adapter_respond_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "set_sendspin_unpaired")) {
        if (json_bool(args, "enabled", &enabled) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "enabled must be boolean");
        if (sendspin_set_unpaired(ctx, enabled) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "Sendspin setting could not be stored");
        ctx->sendspin_backoff_ms = SENDSPIN_BACKOFF_MIN_MS;
        ctx->sendspin_next_start_ms = 0;
        sendspin_poll(ctx);
        le_log_info("airplayd: Sendspin play without pairing %s",
                    enabled ? "enabled" : "disabled");
        return le_adapter_respond_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "reset_sendspin_pairing")) {
        if (sendspin_reset_pairing(ctx) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "Sendspin pairing could not be reset");
        return le_adapter_respond_ok(response, response_size, id, "{}");
    }
    if (!strcmp(command, "refresh_hostname")) {
        if (refresh_hostname(ctx) < 0)
            return le_adapter_respond_err(response, response_size, id,
                                          "AirPlay 2 hostname refresh failed");
        return le_adapter_respond_ok(response, response_size, id, "{}");
    }
    return le_adapter_respond_err(response, response_size, id, "unknown command");
}

static int send_response(int fd, const char *response, int length)
{
    size_t sent = 0;
    while (sent < (size_t)length) {
        ssize_t n = write(fd, response + sent, (size_t)length - sent);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct airplay_ctx ctx;
    struct sigaction action;
    int foreground = 0;
    int enable_on_start = 0;
    int i;

    memset(&ctx, 0, sizeof(ctx));
    ctx.listener = -1;
    ctx.metadata_fd = -1;
    snprintf(ctx.runtime_root, sizeof(ctx.runtime_root),
             "/run/libreecho/features/airplay2/root");
    ctx.nqptp_pid = -1;
    ctx.audio_pid = -1;
    ctx.engine_pid = -1;
    ctx.shairport_pid = -1;
    ctx.sendspin_pid = -1;
    ctx.sendspin_backoff_ms = SENDSPIN_BACKOFF_MIN_MS;
    snprintf(ctx.socket_path, sizeof(ctx.socket_path), "%s", LE_ADAPTER_AIRPLAY_SOCK);
    snprintf(ctx.metadata_path, sizeof(ctx.metadata_path), "%s",
             AIRPLAY_METADATA_FIFO);
    snprintf(ctx.nqptp_path, sizeof(ctx.nqptp_path), "/usr/local/sbin/nqptp");
    snprintf(ctx.shairport_path, sizeof(ctx.shairport_path), "/usr/local/sbin/shairport-sync");
    snprintf(ctx.audio_path, sizeof(ctx.audio_path), "/usr/local/sbin/libreecho-airplay-audio");
    snprintf(ctx.engine_path, sizeof(ctx.engine_path), "/usr/local/sbin/libreecho-audio-engine");
    snprintf(ctx.sendspin_path, sizeof(ctx.sendspin_path), "/usr/local/sbin/libreecho-sendspind");
    snprintf(ctx.sendspin_state, sizeof(ctx.sendspin_state), "%s", SENDSPIN_STATE_FILE);
    snprintf(ctx.config_path, sizeof(ctx.config_path), "/etc/libreecho/airplay2.conf");
    snprintf(ctx.nqptp_udp_table, sizeof(ctx.nqptp_udp_table), "/proc/net/udp");
    snprintf(ctx.mdns_socket, sizeof(ctx.mdns_socket), "%s", LE_MDNS_SOCKET);
    snprintf(ctx.volume_root, sizeof(ctx.volume_root), "%s", "/run/libreecho-audio");
    snprintf(ctx.master_socket, sizeof(ctx.master_socket), "%s", LE_ADAPTER_AUDIO_SOCK);
    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--foreground")) foreground = 1;
        else if (!strcmp(argv[i], "--enable-on-start")) enable_on_start = 1;
        else if (!strcmp(argv[i], "--socket") && i + 1 < argc) snprintf(ctx.socket_path, sizeof(ctx.socket_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--root") && i + 1 < argc) snprintf(ctx.runtime_root, sizeof(ctx.runtime_root), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--nqptp") && i + 1 < argc) snprintf(ctx.nqptp_path, sizeof(ctx.nqptp_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--shairport-sync") && i + 1 < argc) snprintf(ctx.shairport_path, sizeof(ctx.shairport_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--audio") && i + 1 < argc) snprintf(ctx.audio_path, sizeof(ctx.audio_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--engine") && i + 1 < argc) snprintf(ctx.engine_path, sizeof(ctx.engine_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--sendspin") && i + 1 < argc) snprintf(ctx.sendspin_path, sizeof(ctx.sendspin_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--sendspin-state") && i + 1 < argc) snprintf(ctx.sendspin_state, sizeof(ctx.sendspin_state), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--sendspin-on-start")) ctx.sendspin_wanted = 1;
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) snprintf(ctx.config_path, sizeof(ctx.config_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--metadata") && i + 1 < argc) snprintf(ctx.metadata_path, sizeof(ctx.metadata_path), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--mdns-socket") && i + 1 < argc) snprintf(ctx.mdns_socket, sizeof(ctx.mdns_socket), "%s", argv[++i]);
        else { fprintf(stderr, "Usage: %s [--foreground] [--enable-on-start] [--socket PATH] [--root PATH] [--nqptp PATH] [--shairport-sync PATH] [--audio PATH] [--engine PATH] [--sendspin PATH] [--sendspin-state PATH] [--sendspin-on-start] [--config PATH] [--metadata PATH] [--mdns-socket PATH]\n", argv[0]); return 1; }
    }
    (void)foreground;
    le_log_init("airplayd", argc, argv);
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGTERM, &action, NULL);
    (void)sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    ctx.listener = le_adapter_listen(ctx.socket_path);
    if (ctx.listener < 0) {
        perror("airplayd: listen");
        return 1;
    }
    /* Nonblocking so the batched accept loop stops when the queue is empty,
     * and a deeper queue than the shared default: start-up bursts (web UI,
     * watchdog, audiod liveness probe) must not overflow it. */
    {
        int flags = fcntl(ctx.listener, F_GETFL, 0);
        if (flags < 0 || fcntl(ctx.listener, F_SETFL, flags | O_NONBLOCK) < 0 ||
            listen(ctx.listener, AIRPLAY_LISTEN_BACKLOG) < 0) {
            perror("airplayd: listener setup");
            return 1;
        }
    }
    ctx.engine_pid = spawn_engine(&ctx);
    if (ctx.engine_pid < 0 ||
        !wait_for_runtime_file(&ctx, "/run/libreecho-audio/media.pcm", 30) ||
        !child_running(&ctx.engine_pid)) {
        le_log_warn("airplayd: shared audio engine unavailable at startup");
        stop_child(&ctx.engine_pid);
    } else {
        le_log_info("airplayd: shared audio engine ready");
    }
    /* Discovery is owned by libreecho-mdnsd.init, not by this controller.
       Report the dependency state at startup so a missing responder is
       visible without AirPlay audio being withheld. */
    le_log_info("airplayd: starting (socket=%s, enable_on_start=%s, mdns=%s)",
                ctx.socket_path, enable_on_start ? "yes" : "no",
                mdns_ready(&ctx) ? "ready" : "unavailable");
    if (enable_on_start)
        le_log_info("airplayd: --enable-on-start ignored; AirPlay 2 is not part of this build");
    while (running) {
        struct pollfd pfd[2];
        nfds_t descriptors = 1;
        int poll_result;
        int client, served;
        if (reap(&ctx) && ctx.enabled) {
            /* A child can exit after enable succeeded, most notably when an
             * ALSA stream is opened.  Clear runtime state and reap the
             * remaining children so the next enable starts cleanly instead
             * of accumulating orphaned audio processes. */
            ctx.enabled = 0;
            le_log_warn("airplayd: AirPlay child exited; stopping remaining children");
            stop_child(&ctx.shairport_pid);
            stop_child(&ctx.audio_pid);
            (void)airplay_master_end(&ctx);
            stop_child(&ctx.nqptp_pid);
            metadata_fifo_close(&ctx);
        }
        if (!child_alive(ctx.engine_pid)) {
            /* The player's engine session died with the engine: stop it
             * first, and start it again against the new engine epoch. */
            sendspin_poll(&ctx);
            ctx.engine_pid = spawn_engine(&ctx);
            if (ctx.engine_pid < 0 ||
                !wait_for_runtime_file(&ctx, "/run/libreecho-audio/media.pcm", 10) ||
                !child_running(&ctx.engine_pid))
                stop_child(&ctx.engine_pid);
            else
                le_log_info("airplayd: shared audio engine restarted");
        }
        if (ctx.enabled && ctx.metadata_fd < 0)
            (void)metadata_fifo_open(&ctx);
        airplay_master_poll(&ctx);
        airplay_led_bridge_poll(&ctx);
        airplay_mdns_poll(&ctx);
        sendspin_poll(&ctx);
        pfd[0].fd = ctx.listener;
        pfd[0].events = POLLIN;
        pfd[0].revents = 0;
        if (ctx.metadata_fd >= 0) {
            pfd[1].fd = ctx.metadata_fd;
            pfd[1].events = POLLIN;
            pfd[1].revents = 0;
            descriptors = 2;
        }
        poll_result = poll(pfd, descriptors, 500);
        if (poll_result < 0 && errno != EINTR)
            break;
        if (poll_result <= 0)
            continue;
        if (descriptors == 2 && (pfd[1].revents & POLLIN))
            metadata_fifo_drain(&ctx);
        if (descriptors == 2 &&
            (pfd[1].revents & (POLLERR | POLLNVAL)))
            metadata_fifo_close(&ctx);
        if (!(pfd[0].revents & POLLIN))
            continue;
        /* Serve every queued request on this wake-up (bounded). audiod uses
         * this socket as its liveness probe; leaving a backlog lets the
         * accept queue fill and look like controller loss to the probe. */
        for (served = 0; served < AIRPLAY_ACCEPT_BATCH_MAX; ++served) {
            struct timeval receive_timeout = { 0, 200000 };
            char message[INPUT_MAX], response[INPUT_MAX];
            ssize_t n;
            client = le_adapter_accept(ctx.listener);
            if (client < 0)
                break;
            /* A connected but silent client cannot stall the loop. */
            (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                             &receive_timeout, sizeof(receive_timeout));
            n = read(client, message, sizeof(message) - 1);
            if (n > 0) {
                int length;
                message[n] = '\0';
                length = request(&ctx, message, response, sizeof(response));
                if (length > 0) (void)send_response(client, response, length);
            }
            close(client);
        }
    }
    stop_child(&ctx.sendspin_pid);  /* always before the engine */
    set_enabled(&ctx, 0);
    stop_child(&ctx.engine_pid);
    close(ctx.listener);
    unlink(ctx.socket_path);
    return 0;
}
