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
        test_bond_name_clip_preserves_utf8())
        return 1;
    printf("bluetooth status capacity: ok\n");
    return 0;
}
