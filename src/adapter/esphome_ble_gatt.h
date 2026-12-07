#ifndef LIBREECHO_ESPHOME_BLE_GATT_H
#define LIBREECHO_ESPHOME_BLE_GATT_H

#include <stddef.h>
#include <stdint.h>

/*
 * ESPHome Bluetooth proxy, active connection slice.
 *
 * Home Assistant (bleak_esphome) opens BLE connections through the proxy with
 * BluetoothDeviceRequest and then drives GATT by handle.  Each connection is
 * an L2CAP socket on the LE ATT fixed channel (CID 4): the kernel creates and
 * tears down the link, and this module is the ATT client on top of it
 * (MTU exchange, service/characteristic/descriptor discovery, read, long
 * read, write, long write, notifications and indications).
 *
 * There is no host GATT cache: the advertised REMOTE_CACHING feature means
 * Home Assistant keeps the services it was sent and only asks again when it
 * has none, so every GetServices request discovers from the device.
 *
 * Everything is fixed-size; no allocation.  esphomed.c owns the clients and
 * passes the monotonic time in; sockets are serviced without blocking from
 * le_gatt_tick().  Field numbers follow ESPHome api.proto (aioesphomeapi
 * 46.2.0).
 */

/* ACTIVE_CONNECTIONS | REMOTE_CACHING | CACHE_CLEARING. */
#define LE_GATT_FEATURES 22U

#define LE_GATT_SLOTS          3U   /* simultaneous connections offered */
#define LE_GATT_CLIENTS        8U   /* client indexes tracked for free-slot updates */
#define LE_GATT_MTU            247U /* ATT_MTU this client offers */
#define LE_GATT_VALUE_MAX      512U /* longest attribute value (spec maximum) */
#define LE_GATT_QUEUE          8U   /* API requests waiting per connection */
#define LE_GATT_SERVICES_MAX   48U
#define LE_GATT_CHARS_MAX      64U  /* per service */
#define LE_GATT_DESCS_MAX      128U /* per service */
#define LE_GATT_CONNECT_MS     30000U
#define LE_GATT_ATT_TIMEOUT_MS 20000U

#define LE_GATT_MSG_DEVICE_REQUEST  68
#define LE_GATT_MSG_CONNECTION      69
#define LE_GATT_MSG_GET_SERVICES    70
#define LE_GATT_MSG_SERVICES        71
#define LE_GATT_MSG_SERVICES_DONE   72
#define LE_GATT_MSG_READ            73
#define LE_GATT_MSG_READ_RESPONSE   74
#define LE_GATT_MSG_WRITE           75
#define LE_GATT_MSG_READ_DESC       76
#define LE_GATT_MSG_WRITE_DESC      77
#define LE_GATT_MSG_NOTIFY          78
#define LE_GATT_MSG_NOTIFY_DATA     79
#define LE_GATT_MSG_SUBSCRIBE_FREE  80
#define LE_GATT_MSG_FREE            81
#define LE_GATT_MSG_ERROR           82
#define LE_GATT_MSG_WRITE_RESPONSE  83
#define LE_GATT_MSG_NOTIFY_RESPONSE 84
#define LE_GATT_MSG_CLEAR_CACHE     88

/* BluetoothDeviceRequestType */
#define LE_GATT_REQ_CONNECT            0
#define LE_GATT_REQ_DISCONNECT         1
#define LE_GATT_REQ_PAIR               2
#define LE_GATT_REQ_UNPAIR             3
#define LE_GATT_REQ_CONNECT_WITH_CACHE 4
#define LE_GATT_REQ_CONNECT_NO_CACHE   5
#define LE_GATT_REQ_CLEAR_CACHE        6

/* Errors reported in BluetoothDeviceConnectionResponse / GATT errors.  ATT
 * error codes (0x01-0x11) are passed through unchanged, as on ESP-IDF. */
#define LE_GATT_ERR_CONN_FAILED   0x3e  /* HCI: connection failed to be established */
#define LE_GATT_ERR_CONN_TIMEOUT  0x08  /* HCI: connection timeout */
#define LE_GATT_ERR_REMOTE_CLOSED 0x13  /* HCI: remote user terminated */
#define LE_GATT_ERR_NO_RESOURCES  0x80  /* no free slot / queue full */
#define LE_GATT_ERR_BUSY          0x81
#define LE_GATT_ERR_TOO_LONG      0x0d  /* ATT: invalid attribute value length */
#define LE_GATT_ERR_NOT_CONNECTED 0x85

struct le_gatt_uuid {
    uint8_t length;          /* 2 or 16 */
    uint8_t bytes[16];       /* ATT order (least significant byte first) */
};

struct le_gatt_service {
    uint16_t start, end;
    struct le_gatt_uuid uuid;
};

struct le_gatt_char {
    uint16_t declaration, value;
    uint8_t properties;
    struct le_gatt_uuid uuid;
    uint16_t first_desc, descs;
};

struct le_gatt_desc {
    uint16_t handle;
    struct le_gatt_uuid uuid;
};

struct le_gatt_request {
    uint8_t type;            /* LE_GATT_MSG_* that asked */
    uint8_t response;        /* write: with response */
    uint16_t handle;
    uint16_t length;
    uint8_t data[LE_GATT_VALUE_MAX];
};

struct le_gatt_conn {
    int fd;                  /* -1 when the slot is free */
    int client;
    int state;               /* LE_GATT_STATE_* (private) */
    uint64_t address;        /* ESPHome order: 48-bit integer, MSB first */
    uint8_t addr_type;       /* 0 public, 1 random */
    uint16_t mtu;
    uint64_t deadline_ms;    /* connect or outstanding ATT request */

    /* the request at the head of the queue, while in progress */
    int op;                  /* private ATT step, 0 = none outstanding */
    uint16_t offset;
    uint16_t value_length;
    uint8_t value[LE_GATT_VALUE_MAX];

    /* discovery */
    uint16_t next_handle;
    unsigned service_count, service_index, char_count, char_index, desc_count;
    struct le_gatt_service services[LE_GATT_SERVICES_MAX];
    struct le_gatt_char chars[LE_GATT_CHARS_MAX];
    struct le_gatt_desc descs[LE_GATT_DESCS_MAX];

    struct le_gatt_request queue[LE_GATT_QUEUE];
    unsigned queue_head, queue_count;
};

/* Sends one ESPHome message body to client.  Returns 0 or -1. */
typedef int (*le_gatt_send_fn)(void *context, int client, unsigned type,
                                const unsigned char *body, size_t length);
/* Starts a connection to address (addr_type 0 public, 1 random) and returns a
 * non-blocking SOCK_SEQPACKET descriptor whose connect is under way (POLLOUT
 * once connected), or -errno. */
typedef int (*le_gatt_open_fn)(void *context, uint64_t address,
                               unsigned addr_type);

struct le_gatt {
    struct le_gatt_conn conns[LE_GATT_SLOTS];
    unsigned limit;
    unsigned subscribers;    /* bit per client index: wants free-slot updates */
    unsigned free_dirty;     /* bit per client index: not yet told */
    le_gatt_send_fn send;
    le_gatt_open_fn open;
    void *context;
};

void le_gatt_init(struct le_gatt *gatt, le_gatt_send_fn send,
                  le_gatt_open_fn open, void *context);

/* Handle one client message.  Returns 1 when it was a connection/GATT
 * message, 0 when type is not one, -1 when it was malformed. */
int le_gatt_message(struct le_gatt *gatt, int client, unsigned type,
                    const void *body, size_t length, uint64_t now_ms);

/* Service every open connection without blocking. */
void le_gatt_tick(struct le_gatt *gatt, uint64_t now_ms);

/* The client went away: its connections close and it stops getting
 * free-slot updates. */
void le_gatt_client_close(struct le_gatt *gatt, int client);

/* Close every connection (proxy turned off, shutdown). */
void le_gatt_close_all(struct le_gatt *gatt);

/* Connections open or opening. */
unsigned le_gatt_in_use(const struct le_gatt *gatt);

/* Default transport: an L2CAP LE ATT socket (AF_BLUETOOTH). */
int le_gatt_open_l2cap(void *context, uint64_t address, unsigned addr_type);

/* Test transport: context is a NUL-terminated AF_UNIX SOCK_SEQPACKET path.
 * After connecting, a 7-byte hello (address in ATT order, then addr_type)
 * tells the fake peripheral which device was asked for. */
int le_gatt_open_unix(void *context, uint64_t address, unsigned addr_type);

/* 128-bit form of uuid as ESPHome's split uuid: high and low 64 bits. */
void le_gatt_uuid_split(const struct le_gatt_uuid *uuid, uint64_t *high,
                        uint64_t *low);

#endif
