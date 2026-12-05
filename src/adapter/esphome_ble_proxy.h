#ifndef LIBREECHO_ESPHOME_BLE_PROXY_H
#define LIBREECHO_ESPHOME_BLE_PROXY_H

#include <stddef.h>
#include <stdint.h>

/*
 * ESPHome Bluetooth proxy, passive raw-advertisement slice.
 *
 * One Home Assistant client may subscribe with SubscribeBluetoothLEAdvertisements
 * (message 66, flags bit 0 = raw advertisements).  While subscribed, esphomed
 * keeps a short "proxy_scan" lease on btd and drains "adverts" batches, which
 * it re-encodes as BluetoothLERawAdvertisementsResponse (message 93).
 *
 * Pure logic only: no sockets, no clocks, no client table.  esphomed.c owns
 * the transport and passes the monotonic time in.  Field numbers and flag
 * values follow ESPHome api.proto (aioesphomeapi 46.2.0).
 */

/* PASSIVE_SCAN | RAW_ADVERTISEMENTS | FEATURE_STATE_AND_MODE.  Without
 * STATE_AND_MODE, Home Assistant never learns a scan mode and lists the
 * proxy as "No scanning" even while advertisements arrive. */
#define LE_BLE_PROXY_FEATURES     97U
#define LE_BLE_PROXY_SUB_RAW      1U    /* SubscriptionFlag RAW_ADVERTISEMENTS */
#define LE_BLE_PROXY_MSG_SUBSCRIBE 66
#define LE_BLE_PROXY_MSG_RAW_ADVS  93
#define LE_BLE_PROXY_MSG_STATE     126  /* BluetoothScannerStateResponse */
#define LE_BLE_PROXY_MSG_SET_MODE  127  /* BluetoothScannerSetModeRequest */

/* BluetoothScannerState values.  BluetoothScannerMode: 0 PASSIVE, 1 ACTIVE. */
#define LE_BLE_SCANNER_STARTING 1
#define LE_BLE_SCANNER_RUNNING  2
#define LE_BLE_SCANNER_FAILED   3

/* Job kinds that esphomed.c uses for btd requests (distinct from its own). */
#define LE_BLE_JOB_LEASE 15
#define LE_BLE_JOB_POLL  16

#define LE_BLE_LEASE_TTL_MS 5000U
#define LE_BLE_LEASE_EVERY_MS 1000U
#define LE_BLE_POLL_EVERY_MS 100U
#define LE_BLE_RECORDS_MAX  2048U  /* hex string budget for one batch */

struct le_ble_proxy {
    int owner;               /* subscribed client index, -1 when none */
    int cursor_valid;
    int stop_pending;
    uint32_t cursor;         /* btd "last" seq to pass as after= */
    uint64_t lease_due_ms;
    uint64_t poll_due_ms;
    int scanner_state;       /* LE_BLE_SCANNER_*, reported to the owner */
    int state_dirty;         /* the owner has not been told scanner_state */
    int want_active;         /* the owner asked for an active scan */
    int active;              /* btd reports the scan as active */
};

void le_ble_proxy_init(struct le_ble_proxy *proxy);

/* Handle a SubscribeBluetoothLEAdvertisementsRequest from client.  Returns 0,
 * or -1 when the request is malformed or another client already owns the
 * subscription (the caller then closes that client). */
int le_ble_proxy_subscribe(struct le_ble_proxy *proxy, int client,
                           const void *msg, size_t length);
void le_ble_proxy_close(struct le_ble_proxy *proxy, int client);

/* Record the outcome of a "proxy_scan" lease request (ok nonzero when btd
 * accepted it; active nonzero when btd reports an active scan).  A failure
 * (Bluetooth off, pairing mode) reports FAILED to Home Assistant until a
 * later lease succeeds. */
void le_ble_proxy_lease_result(struct le_ble_proxy *proxy, int ok, int active);

/* A BluetoothScannerSetModeRequest from client (mode 1 = ACTIVE).  The next
 * lease asks btd for that scan at once; the state answer carries the mode
 * btd actually runs. */
void le_ble_proxy_set_mode(struct le_ble_proxy *proxy, int client, int mode);

/* When the owner has not yet been told the current scanner state, encode a
 * BluetoothScannerStateResponse body into out and return its length;
 * otherwise return 0. */
size_t le_ble_proxy_state_message(struct le_ble_proxy *proxy,
                                  unsigned char *out, size_t out_size);

/* Next btd request that is due at now_ms: LE_BLE_JOB_LEASE with args for
 * "proxy_scan", LE_BLE_JOB_POLL with args for "adverts", or 0 for none.
 * args receives the JSON object text (NUL-terminated). Call again until 0. */
int le_ble_proxy_due(struct le_ble_proxy *proxy, uint64_t now_ms,
                     char *args, size_t args_size);

/* Consume a successful "adverts" response line and encode the records it
 * carries as a BluetoothLERawAdvertisementsResponse body in out.  Returns the
 * body length, or 0 when there is nothing to send. Advances the cursor. */
size_t le_ble_proxy_poll_result(struct le_ble_proxy *proxy,
                                const char *line, size_t line_length,
                                unsigned char *out, size_t out_size);

#endif
