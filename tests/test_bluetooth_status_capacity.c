/*
 * Discovery regression tests for btd.
 *
 * Two failures made a scan look broken from the web UI, both silently:
 *
 *   1. The device table is bounded at BT_MAX_DEVICES and nothing ever left it.
 *      LE peers advertise with rotating resolvable private addresses, so the
 *      table saturated within a scan or two, get_device() started returning
 *      NULL, and no newly discovered device could ever be reported again.
 *
 *   2. The status document is assembled into one bounded adapter message.  A
 *      full table of long EIR names overflowed it, status_json() returned -1,
 *      and btd answered with no reply at all -- the web API turned that into a
 *      503 that the Bluetooth page swallows to preserve its last good state,
 *      so the Nearby devices area simply stopped updating.
 *
 * The daemon source is compiled into this test so the real status writer and
 * the real discovery bookkeeping are exercised; the profile service layer is
 * stubbed out because it needs an L2CAP socket and the SBC codec.
 */
#define main btd_main
#include "adapter/btd.c"
#undef main

#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

int le_profile_open(struct le_profiles *p, const char *name)
{
    (void)p; (void)name; return -1;
}
void le_profile_close(struct le_profiles *p) { (void)p; }
int le_profile_poll_setup(struct le_profiles *p, struct pollfd *pollfds,
                          int max_fds, int *fd_map)
{
    (void)p; (void)pollfds; (void)max_fds; (void)fd_map; return 0;
}
void le_profile_poll_events(struct le_profiles *p, const struct pollfd *pollfds,
                            const int *fd_map, int count)
{
    (void)p; (void)pollfds; (void)fd_map; (void)count;
}
int le_profile_registered_sdp(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_registered_a2dp_sink(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_registered_avrcp(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_stream_active(const struct le_profiles *p) { (void)p; return 0; }
void le_profile_set_volume_handler(struct le_profiles *p,
                                   int (*set)(void *context, int percent),
                                   void *context)
{ (void)p; (void)set; (void)context; }
void le_profile_set_local_volume(struct le_profiles *p, int percent)
{ (void)p; (void)percent; }

/* A table full of the worst case the controller can hand us: every slot taken,
 * every entry both freshly discovered and bonded, and a 63-character EIR name
 * on each one. */
static void fill_table(struct bt_context *context, int bonded)
{
    size_t i;

    memset(context, 0, sizeof(*context));
    context->mgmt_fd = -1;
    context->enabled = 1;
    strcpy(context->local_name, "LibreEcho");
    for (i = 0; i < BT_MAX_DEVICES; ++i) {
        struct bt_device *device = &context->devices[context->device_count++];

        device->address[0] = (uint8_t)i;
        device->address[5] = 0xAA;
        device->type = 1;
        device->discovered = 1;
        device->paired = bonded;
        device->rssi = -101;
        device->rssi_valid = 1;
        snprintf(device->name, sizeof(device->name),
                 "%02u Long Bluetooth Friendly Name Carried In EIR Data!!",
                 (unsigned)i);
    }
}

static int status_reply(struct bt_context *context, char *response,
                        size_t response_size)
{
    char message[LE_ADAPTER_MSG_MAX];

    strcpy(message, "{\"v\":1,\"id\":4294967295,\"cmd\":\"status\",\"args\":{}}");
    return handle_request(context, message, response, response_size);
}

static int test_full_table_still_answers_status(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX];
    int length;

    fill_table(&context, 1);
    length = status_reply(&context, response, sizeof(response));
    CHECK(length > 0);
    CHECK((size_t)length < sizeof(response));
    CHECK(strstr(response, "\"ok\":true") != NULL);
    CHECK(strstr(response, "\"discovered\":[") != NULL);
    /* Bonds come first, so a crowded discovery list never starves the list the
     * user acts on. */
    CHECK(strstr(response, "\"known_devices\":[{\"address\"") != NULL);
    /* Clipped, not abandoned: the document must still close cleanly. */
    CHECK(strstr(response, "]}}\n") != NULL);
    return 0;
}

static int test_status_lists_every_device_when_it_fits(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX];
    size_t i, listed = 0;
    const char *at;

    fill_table(&context, 0);
    for (i = 0; i < context.device_count; ++i)
        snprintf(context.devices[i].name, sizeof(context.devices[i].name),
                 "Device %02u", (unsigned)i);
    CHECK(status_reply(&context, response, sizeof(response)) > 0);
    for (at = response; (at = strstr(at, "{\"address\"")) != NULL; ++at)
        ++listed;
    CHECK(listed == BT_MAX_DEVICES);
    return 0;
}

/* set_discovery() reaches the controller, which this host does not have.  A
 * socketpair whose peer is closed fails the management write immediately, so
 * the bookkeeping under test runs without a five-second command timeout. */
static int test_scan_start_frees_the_table(void)
{
    struct bt_context context;
    int pair[2];
    uint8_t address[6];

    fill_table(&context, 0);
    context.devices[0].paired = 1;
    context.devices[1].connected = 1;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    close(pair[1]);
    context.mgmt_fd = pair[0];
    signal(SIGPIPE, SIG_IGN);
    (void)set_discovery(&context, 1);
    close(pair[0]);
    context.mgmt_fd = -1;

    CHECK(context.device_count == 2);
    CHECK(context.devices[0].paired == 1);
    CHECK(context.devices[1].connected == 1);
    CHECK(context.devices[0].discovered == 0);
    /* The freed slots must accept the addresses the next scan reports. */
    memset(address, 0x5a, sizeof(address));
    CHECK(get_device(&context, address, 1) != NULL);
    return 0;
}

/* Queue one management reply (Command Complete) on the controller side. */
static void queue_complete(int fd, uint16_t opcode, uint8_t status,
                           const uint8_t *data, size_t data_size)
{
    uint8_t packet[32];
    size_t length = 3 + data_size;

    packet[0] = MGMT_EV_CMD_COMPLETE & 0xff;
    packet[1] = MGMT_EV_CMD_COMPLETE >> 8;
    packet[2] = 0;
    packet[3] = 0;
    packet[4] = (uint8_t)length;
    packet[5] = 0;
    packet[6] = (uint8_t)opcode;
    packet[7] = (uint8_t)(opcode >> 8);
    packet[8] = status;
    if (data_size)
        memcpy(packet + 9, data, data_size);
    (void)write(fd, packet, 6 + length);
}

/* Read the next command btd wrote: returns its opcode, first payload byte in
 * *param (or -1 when it had none). */
static int next_command(int fd, int *param)
{
    uint8_t packet[64];
    ssize_t n = read(fd, packet, sizeof(packet));

    if (n < 6)
        return -1;
    *param = n > 6 ? packet[6] : -1;
    return packet[0] | (packet[1] << 8);
}

/*
 * The MT8163 bring-up leaves LE host support off, so the kernel rejects
 * interleaved discovery (status 0x0b) and the web scan silently fell back to
 * classic inquiry: no LE device was ever scanned for.  A scan must now enable
 * LE once, retry interleaved discovery, and turn LE off again afterwards.
 */
static int test_scan_enables_le_host_when_rejected(void)
{
    struct bt_context context;
    int pair[2], param;
    const uint8_t interleaved = MGMT_DISCOVERY_INTERLEAVED;
    uint8_t settings[4] = { 0 };

    fill_table(&context, 0);
    context.device_count = 0;
    context.supported_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                                 MGMT_SETTING_LE;
    context.current_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];
    queue_complete(pair[1], MGMT_OP_START_DISCOVERY, MGMT_STATUS_REJECTED,
                   &interleaved, 1);
    queue_complete(pair[1], MGMT_OP_SET_LE, MGMT_STATUS_SUCCESS, settings, 4);
    queue_complete(pair[1], MGMT_OP_START_DISCOVERY, MGMT_STATUS_SUCCESS,
                   &interleaved, 1);

    CHECK(set_discovery(&context, 1) == 0);
    CHECK(context.scanning == 1);
    CHECK(context.discovery_type == MGMT_DISCOVERY_INTERLEAVED);
    CHECK(context.le_host_temporary == 1);
    CHECK(context.current_settings & MGMT_SETTING_LE);
    CHECK(next_command(pair[1], &param) == MGMT_OP_START_DISCOVERY &&
          param == MGMT_DISCOVERY_INTERLEAVED);
    CHECK(next_command(pair[1], &param) == MGMT_OP_SET_LE && param == 1);
    CHECK(next_command(pair[1], &param) == MGMT_OP_START_DISCOVERY &&
          param == MGMT_DISCOVERY_INTERLEAVED);

    /* The kernel ends discovery; with no relay lease, LE goes back off. */
    context.scanning = 0;
    queue_complete(pair[1], MGMT_OP_SET_LE, MGMT_STATUS_SUCCESS, settings, 4);
    proxy_scan_expire(&context);
    CHECK(context.le_host_temporary == 0);
    CHECK(!(context.current_settings & MGMT_SETTING_LE));
    CHECK(next_command(pair[1], &param) == MGMT_OP_SET_LE && param == 0);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/* Read the next command btd wrote into buf; returns its opcode and sets
 * *length to the payload size. */
static int next_command_payload(int fd, uint8_t *buf, size_t size,
                                size_t *length)
{
    uint8_t packet[64];
    ssize_t n = read(fd, packet, sizeof(packet));

    if (n < 6)
        return -1;
    *length = (size_t)n - 6;
    if (*length > size)
        *length = size;
    memcpy(buf, packet + 6, *length);
    return packet[0] | (packet[1] << 8);
}

/*
 * The relay runs a continuous passive scan on the kernel mesh receiver
 * instead of 10 s discovery bursts with duplicate filtering: LE on, mesh
 * experimental feature on, receiver on at 30 ms / 320 ms with no AD filter.
 * Every MESH_DEVICE_FOUND enters the ring, and the lease end undoes it all.
 */
static int test_proxy_runs_passive_mesh_scan(void)
{
    struct bt_context context;
    int pair[2];
    uint8_t settings[4] = { 0 }, feature[20] = { 0 }, buf[32], ev[40];
    size_t length;
    char batch[512];

    fill_table(&context, 0);
    context.device_count = 0;
    context.supported_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                                 MGMT_SETTING_LE;
    context.current_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];
    queue_complete(pair[1], MGMT_OP_SET_LE, MGMT_STATUS_SUCCESS, settings, 4);
    queue_complete(pair[1], MGMT_OP_SET_EXP_FEATURE, MGMT_STATUS_SUCCESS,
                   feature, 20);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    CHECK(start_proxy_passive(&context, 0) == 0);
    context.proxy_started = 1;
    CHECK(context.proxy_passive == 1 && context.le_host_temporary == 1);
    CHECK(context.scanning == 0);

    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_LE && length == 1 && buf[0] == 1);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_EXP_FEATURE && length == 17);
    CHECK(memcmp(buf, mgmt_mesh_feature_uuid, 16) == 0 && buf[16] == 1);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && length == 6);
    CHECK(buf[0] == 1 && buf[1] == 0x30 && buf[2] == 0x00 &&
          buf[3] == 0x00 && buf[4] == 0x02 && buf[5] == 0);

    /* A passive report: addr, LE random, RSSI -71, 3-byte payload. */
    bt_adv_lease(&context.adv, bt_monotonic_ms(), 5000);
    memset(ev, 0, sizeof(ev));
    ev[0] = 0x66; ev[1] = 0x55; ev[2] = 0x44; ev[3] = 0x33; ev[4] = 0x22;
    ev[5] = 0xc1; ev[6] = 2; ev[7] = (uint8_t)-71;
    ev[20] = 3; ev[22] = 0x02; ev[23] = 0x01; ev[24] = 0x06;
    process_event(&context, MGMT_EV_MESH_DEVICE_FOUND, ev, 25);
    CHECK(context.adv.last_seq == 1);
    CHECK(bt_adv_query(&context.adv, 0, batch, sizeof(batch)) > 0);
    CHECK(strstr(batch, "c12233445566" "01" "b9" "03" "020106") != NULL);
    /* Discovery reports are not doubled into the ring meanwhile. */
    memset(ev, 0, sizeof(ev));
    ev[6] = 1;
    process_event(&context, MGMT_EV_DEVICE_FOUND, ev, 14);
    CHECK(context.adv.last_seq == 1);

    /* Lease end: receiver off, feature off, LE back off. */
    bt_adv_lease(&context.adv, 0, 0);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    queue_complete(pair[1], MGMT_OP_SET_EXP_FEATURE, MGMT_STATUS_SUCCESS,
                   feature, 20);
    queue_complete(pair[1], MGMT_OP_SET_LE, MGMT_STATUS_SUCCESS, settings, 4);
    proxy_scan_expire(&context);
    CHECK(context.proxy_passive == 0 && context.proxy_started == 0);
    CHECK(context.le_host_temporary == 0);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 0);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_EXP_FEATURE && buf[16] == 0);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_LE && buf[0] == 0);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/*
 * Home Assistant can ask for an active scan (scan responses carry names and
 * service data).  The receiver then runs with enable 0x02, switches back to
 * passive on request, and stays passive on a kernel that rejects 0x02.
 */
static int test_proxy_active_scan(void)
{
    struct bt_context context;
    int pair[2];
    uint8_t feature[20] = { 0 }, buf[32];
    size_t length;

    fill_table(&context, 0);
    context.device_count = 0;
    context.supported_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                                 MGMT_SETTING_LE;
    context.current_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                               MGMT_SETTING_LE;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];

    queue_complete(pair[1], MGMT_OP_SET_EXP_FEATURE, MGMT_STATUS_SUCCESS,
                   feature, 20);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    CHECK(start_proxy_passive(&context, 1) == 0);
    CHECK(context.proxy_passive == 1 && context.proxy_active == 1);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_EXP_FEATURE);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && length == 6 && buf[0] == 2);

    /* Back to passive (HA's auto mode ends an active window). */
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    proxy_set_active(&context, 0);
    CHECK(context.proxy_active == 0);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 1);
    proxy_set_active(&context, 0);  /* no change, nothing sent */

    /* A kernel without active receiver support keeps the passive scan. */
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER,
                   MGMT_STATUS_INVALID_PARAMS, NULL, 0);
    proxy_set_active(&context, 1);
    CHECK(context.proxy_active == 0 && context.proxy_passive == 1);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 2);

    /* Starting active on such a kernel falls back to passive at once. */
    context.proxy_passive = 0;
    queue_complete(pair[1], MGMT_OP_SET_EXP_FEATURE, MGMT_STATUS_SUCCESS,
                   feature, 20);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER,
                   MGMT_STATUS_INVALID_PARAMS, NULL, 0);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    CHECK(start_proxy_passive(&context, 1) == 0);
    CHECK(context.proxy_passive == 1 && context.proxy_active == 0);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_EXP_FEATURE);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 2);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 1);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/* A kernel without the mesh receiver leaves the relay on discovery. */
static int test_proxy_falls_back_without_mesh(void)
{
    struct bt_context context;
    int pair[2];
    uint8_t buf[32];
    size_t length;
    const uint8_t le = MGMT_DISCOVERY_LE;

    fill_table(&context, 0);
    context.device_count = 0;
    context.supported_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                                 MGMT_SETTING_LE;
    context.current_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                               MGMT_SETTING_LE;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];
    queue_complete(pair[1], MGMT_OP_SET_EXP_FEATURE,
                   MGMT_STATUS_NOT_SUPPORTED, NULL, 0);
    queue_complete(pair[1], MGMT_OP_START_DISCOVERY, MGMT_STATUS_SUCCESS,
                   &le, 1);
    CHECK(start_proxy_passive(&context, 0) == -1);
    CHECK(context.proxy_passive == 0);
    CHECK(start_proxy_discovery(&context) == 0);
    CHECK(context.scanning == 1 && context.discovery_type == MGMT_DISCOVERY_LE);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_EXP_FEATURE);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_START_DISCOVERY && buf[0] == MGMT_DISCOVERY_LE);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/*
 * A relay that stopped while the kernel still reported Discovering (the
 * "scanning" flag) must start again on the next lease.  Echos were seen stuck
 * this way: every lease was acknowledged but no Set Mesh Receiver was sent.
 */
static int test_proxy_restarts_despite_stale_scanning(void)
{
    struct bt_context context;
    int pair[2];
    uint8_t feature[20] = { 0 }, buf[32];
    size_t length;
    char request[160], response[512];

    fill_table(&context, 0);
    context.device_count = 0;
    context.enabled = 1;
    context.pairing_mode = 0;
    context.supported_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                                 MGMT_SETTING_LE;
    context.current_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR |
                               MGMT_SETTING_LE;
    context.scanning = 1;          /* left over from the stopped relay */
    context.proxy_passive = 0;
    context.proxy_started = 0;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];
    queue_complete(pair[1], MGMT_OP_SET_EXP_FEATURE, MGMT_STATUS_SUCCESS,
                   feature, 20);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":7,\"cmd\":\"proxy_scan\",\"args\":"
             "{\"enabled\":true,\"ttl_ms\":5000,\"active\":false}}");
    CHECK(handle_request(&context, request, response, sizeof(response)) > 0);
    CHECK(strstr(response, "\"passive\"") != NULL);
    CHECK(context.proxy_passive == 1 && context.proxy_started == 1);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_EXP_FEATURE);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 1);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/*
 * A leased receiver that has delivered nothing for BT_PROXY_REARM_MS is
 * switched off and on again, keeping its active/passive mode; one that is
 * still reporting is left alone.
 */
static int test_proxy_rearms_a_silent_receiver(void)
{
    struct bt_context context;
    int pair[2];
    uint8_t buf[32];
    size_t length;
    uint64_t now;

    fill_table(&context, 0);
    context.device_count = 0;
    context.enabled = 1;
    context.proxy_passive = 1;
    context.proxy_started = 1;
    context.proxy_active = 1;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];
    now = bt_monotonic_ms();
    bt_adv_lease(&context.adv, now, 5000);

    context.proxy_heard_ms = now - 1000;     /* recent: nothing happens */
    proxy_scan_expire(&context);
    CHECK(context.proxy_heard_ms == now - 1000);

    context.proxy_heard_ms = now - BT_PROXY_REARM_MS - 1000;
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    queue_complete(pair[1], MGMT_OP_SET_MESH_RECEIVER, MGMT_STATUS_SUCCESS,
                   NULL, 0);
    proxy_scan_expire(&context);
    CHECK(context.proxy_passive == 1 && context.proxy_active == 1);
    CHECK(context.proxy_heard_ms >= now);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 0);
    CHECK(next_command_payload(pair[1], buf, sizeof(buf), &length) ==
          MGMT_OP_SET_MESH_RECEIVER && buf[0] == 2);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/* A controller without LE keeps the classic fallback and never sends Set LE. */
static int test_scan_without_le_falls_back_to_classic(void)
{
    struct bt_context context;
    int pair[2], param;
    const uint8_t bredr = MGMT_DISCOVERY_BREDR;
    const uint8_t interleaved = MGMT_DISCOVERY_INTERLEAVED;

    fill_table(&context, 0);
    context.device_count = 0;
    context.supported_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR;
    context.current_settings = MGMT_SETTING_POWERED | MGMT_SETTING_BREDR;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];
    queue_complete(pair[1], MGMT_OP_START_DISCOVERY, MGMT_STATUS_REJECTED,
                   &interleaved, 1);
    queue_complete(pair[1], MGMT_OP_START_DISCOVERY, MGMT_STATUS_SUCCESS,
                   &bredr, 1);

    CHECK(set_discovery(&context, 1) == 0);
    CHECK(context.discovery_type == MGMT_DISCOVERY_BREDR);
    CHECK(context.le_host_temporary == 0);
    CHECK(next_command(pair[1], &param) == MGMT_OP_START_DISCOVERY &&
          param == MGMT_DISCOVERY_INTERLEAVED);
    CHECK(next_command(pair[1], &param) == MGMT_OP_START_DISCOVERY &&
          param == MGMT_DISCOVERY_BREDR);

    close(pair[0]);
    close(pair[1]);
    context.mgmt_fd = -1;
    return 0;
}

/*
 * Turning Bluetooth off and on again from the web page answered "activation
 * already attempted; reboot before retry": the one-shot WMT bring-up guard
 * also blocked a plain power-on.  Once WMT is up, power-on is SET_POWERED.
 */
static int test_power_on_again_after_power_off(void)
{
    struct bt_context context;
    int pair[2], param;
    uint8_t settings[4] = { 0 };
    char request[128], response[2048];

    fill_table(&context, 0);
    context.device_count = 0;
    context.enabled = 1;
    context.capability_ready = 1;
    context.activation_attempted = 1;
    context.wmt_ready = 1;
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    context.mgmt_fd = pair[0];

    queue_complete(pair[1], MGMT_OP_SET_POWERED, MGMT_STATUS_SUCCESS, settings, 4);
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":1,\"cmd\":\"set_enabled\",\"args\":{\"enabled\":false}}");
    CHECK(handle_request(&context, request, response, sizeof(response)) >= 0);
    CHECK(strstr(response, "\"enabled\":false") != NULL);
    CHECK(next_command(pair[1], &param) == MGMT_OP_SET_POWERED && param == 0);
    CHECK(context.enabled == 0);

    /* hci0 is absent here, so the controller-info wait fails after the
     * power-on; what matters is that power-on is attempted at all. */
    queue_complete(pair[1], MGMT_OP_SET_POWERED, MGMT_STATUS_SUCCESS, settings, 4);
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":2,\"cmd\":\"set_enabled\",\"args\":{\"enabled\":true}}");
    CHECK(handle_request(&context, request, response, sizeof(response)) >= 0);
    CHECK(strstr(response, "reboot before retry") == NULL);
    CHECK(next_command(pair[1], &param) == MGMT_OP_SET_POWERED && param == 1);

    /* A bring-up that never succeeded still needs a reboot. */
    context.wmt_ready = 0;
    context.enabled = 0;
    snprintf(request, sizeof(request),
             "{\"v\":1,\"id\":3,\"cmd\":\"set_enabled\",\"args\":{\"enabled\":true}}");
    CHECK(handle_request(&context, request, response, sizeof(response)) >= 0);
    CHECK(strstr(response, "reboot before retry") != NULL ||
          strstr(response, "WMT device is unavailable") != NULL);
    close(pair[0]);
    close(pair[1]);
    return 0;
}

static int test_bond_name_clip_preserves_utf8(void)
{
    char name[64];
    char escaped[BT_STATUS_BOND_NAME_MAX * 2 + 8];

    memset(name, 'a', 29);
    memcpy(name + 29, "\xe2\x82\xac", 3); /* Euro sign: three UTF-8 bytes. */
    memcpy(name + 32, "tail", 5);
    bond_name_json(name, escaped, sizeof(escaped));
    CHECK(strstr(escaped, "\xe2\x82\xac...") != NULL);
    CHECK(strstr(escaped, "\xe2\x82\\x...") == NULL);
    return 0;
}

int main(void)
{
    if (test_full_table_still_answers_status() ||
        test_status_lists_every_device_when_it_fits() ||
        test_scan_start_frees_the_table() ||
        test_scan_enables_le_host_when_rejected() ||
        test_scan_without_le_falls_back_to_classic() ||
        test_proxy_runs_passive_mesh_scan() ||
        test_proxy_falls_back_without_mesh() ||
        test_proxy_active_scan() ||
        test_proxy_restarts_despite_stale_scanning() ||
        test_proxy_rearms_a_silent_receiver() ||
        test_power_on_again_after_power_off() ||
        test_bond_name_clip_preserves_utf8())
        return 1;
    printf("bluetooth status capacity: ok\n");
    return 0;
}
