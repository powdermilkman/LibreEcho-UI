#include "esphome_ble_gatt.h"

#include "esphome_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Connection states. */
enum { ST_FREE, ST_CONNECTING, ST_MTU, ST_READY };

/* ATT steps for the request at the head of the queue. */
enum {
    OP_NONE,
    OP_MTU,
    OP_READ,            /* Read Request, then Read Blob while full */
    OP_WRITE,           /* Write Request */
    OP_PREPARE,         /* Prepare Write chunks */
    OP_EXECUTE,         /* Execute Write */
    OP_PRIMARY,         /* Read By Group Type (primary services) */
    OP_CHARS,           /* Read By Type (characteristic declarations) */
    OP_DESCS,           /* Find Information */
};

/* ATT opcodes */
#define ATT_ERROR_RSP        0x01
#define ATT_MTU_REQ          0x02
#define ATT_MTU_RSP          0x03
#define ATT_FIND_INFO_REQ    0x04
#define ATT_FIND_INFO_RSP    0x05
#define ATT_FIND_BY_TYPE_REQ 0x06
#define ATT_READ_BY_TYPE_REQ 0x08
#define ATT_READ_BY_TYPE_RSP 0x09
#define ATT_READ_REQ         0x0a
#define ATT_READ_RSP         0x0b
#define ATT_READ_BLOB_REQ    0x0c
#define ATT_READ_BLOB_RSP    0x0d
#define ATT_READ_GROUP_REQ   0x10
#define ATT_READ_GROUP_RSP   0x11
#define ATT_WRITE_REQ        0x12
#define ATT_WRITE_RSP        0x13
#define ATT_PREPARE_REQ      0x16
#define ATT_PREPARE_RSP      0x17
#define ATT_EXECUTE_REQ      0x18
#define ATT_EXECUTE_RSP      0x19
#define ATT_NOTIFY           0x1b
#define ATT_INDICATE         0x1d
#define ATT_CONFIRM          0x1e
#define ATT_WRITE_CMD        0x52

#define ATT_E_REQ_NOT_SUPPORTED 0x06
#define ATT_E_ATTR_NOT_LONG     0x0b
#define ATT_E_NOT_FOUND         0x0a

#define UUID_PRIMARY        0x2800
#define UUID_CHARACTERISTIC 0x2803

#define OUT_MAX 8192U

static void put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

void le_gatt_uuid_split(const struct le_gatt_uuid *uuid, uint64_t *high,
                        uint64_t *low)
{
    unsigned i;

    if (uuid->length == 2) {
        /* 0000xxxx-0000-1000-8000-00805f9b34fb */
        *high = (uint64_t)get16(uuid->bytes) << 32 | 0x1000U;
        *low = 0x800000805f9b34fbULL;
        return;
    }
    *high = *low = 0;
    for (i = 0; i < 8; i++) {
        *high = *high << 8 | uuid->bytes[15 - i];
        *low = *low << 8 | uuid->bytes[7 - i];
    }
}

static void take_uuid(struct le_gatt_uuid *uuid, const uint8_t *p,
                      size_t length)
{
    uuid->length = (uint8_t)length;
    memset(uuid->bytes, 0, sizeof uuid->bytes);
    memcpy(uuid->bytes, p, length);
}

/* ---- outgoing ESPHome messages ---- */

static void emit(struct le_gatt *g, int client, unsigned type,
                 struct ep_writer *w)
{
    if (client < 0 || w->error || !g->send)
        return;
    (void)g->send(g->context, client, type, w->data, w->length);
}

static void send_connection(struct le_gatt *g, int client, uint64_t address,
                            int connected, unsigned mtu, int error)
{
    unsigned char b[48];
    struct ep_writer w = {b, sizeof b, 0, 0};

    ep_uint(&w, 1, address);
    ep_uint(&w, 2, connected ? 1 : 0);
    ep_uint(&w, 3, mtu);
    ep_uint(&w, 4, (uint64_t)(int64_t)error);
    emit(g, client, LE_GATT_MSG_CONNECTION, &w);
}

static void send_handle(struct le_gatt *g, int client, unsigned type,
                        uint64_t address, unsigned handle)
{
    unsigned char b[32];
    struct ep_writer w = {b, sizeof b, 0, 0};

    ep_uint(&w, 1, address);
    ep_uint(&w, 2, handle);
    emit(g, client, type, &w);
}

static void send_gatt_error(struct le_gatt *g, int client, uint64_t address,
                            unsigned handle, int error)
{
    unsigned char b[48];
    struct ep_writer w = {b, sizeof b, 0, 0};

    ep_uint(&w, 1, address);
    ep_uint(&w, 2, handle);
    ep_uint(&w, 3, (uint64_t)(int64_t)error);
    emit(g, client, LE_GATT_MSG_ERROR, &w);
}

static void send_data(struct le_gatt *g, int client, unsigned type,
                      uint64_t address, unsigned handle, const uint8_t *data,
                      size_t length)
{
    unsigned char b[LE_GATT_VALUE_MAX + 48];
    struct ep_writer w = {b, sizeof b, 0, 0};

    ep_uint(&w, 1, address);
    ep_uint(&w, 2, handle);
    ep_bytes(&w, 3, data, length);
    emit(g, client, type, &w);
}

static void send_result(struct le_gatt *g, int client, unsigned type,
                        uint64_t address, int success, int error)
{
    unsigned char b[48];
    struct ep_writer w = {b, sizeof b, 0, 0};

    ep_uint(&w, 1, address);
    ep_uint(&w, 2, success ? 1 : 0);
    ep_uint(&w, 3, (uint64_t)(int64_t)error);
    emit(g, client, type, &w);
}

static void put_uuid(struct ep_writer *w, const struct le_gatt_uuid *uuid)
{
    uint64_t high, low;

    le_gatt_uuid_split(uuid, &high, &low);
    ep_uint(w, 1, high);
    ep_uint(w, 1, low);
}

unsigned le_gatt_in_use(const struct le_gatt *g)
{
    unsigned i, n = 0;

    for (i = 0; i < LE_GATT_SLOTS; i++)
        if (g->conns[i].state != ST_FREE)
            n++;
    return n;
}

static void send_free(struct le_gatt *g, int client)
{
    unsigned char b[128];
    struct ep_writer w = {b, sizeof b, 0, 0};
    unsigned i, used = le_gatt_in_use(g);

    ep_uint(&w, 1, used < g->limit ? g->limit - used : 0);
    ep_uint(&w, 2, g->limit);
    for (i = 0; i < LE_GATT_SLOTS; i++)
        if (g->conns[i].state != ST_FREE)
            ep_uint(&w, 3, g->conns[i].address);
    emit(g, client, LE_GATT_MSG_FREE, &w);
}

static void free_changed(struct le_gatt *g)
{
    g->free_dirty |= g->subscribers;
}

static void flush_free(struct le_gatt *g)
{
    unsigned i;

    for (i = 0; i < LE_GATT_CLIENTS && g->free_dirty; i++)
        if (g->free_dirty & 1U << i) {
            g->free_dirty &= ~(1U << i);
            send_free(g, (int)i);
        }
}

/* ---- connection lifecycle ---- */

static struct le_gatt_conn *find(struct le_gatt *g, uint64_t address)
{
    unsigned i;

    for (i = 0; i < LE_GATT_SLOTS; i++)
        if (g->conns[i].state != ST_FREE && g->conns[i].address == address)
            return &g->conns[i];
    return NULL;
}

static void conn_reset(struct le_gatt_conn *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->client = -1;
    c->state = ST_FREE;
    c->address = 0;
    c->op = OP_NONE;
    c->queue_head = c->queue_count = 0;
}

/* Fail every queued request, then free the slot.  The client hears
 * connected=false with error (0 for its own disconnect). */
static void conn_end(struct le_gatt *g, struct le_gatt_conn *c, int error)
{
    int client = c->client;
    uint64_t address = c->address;

    conn_reset(c);
    send_connection(g, client, address, 0, 0, error);
    free_changed(g);
}

static int att_send(struct le_gatt_conn *c, const uint8_t *pdu, size_t length)
{
    ssize_t n = send(c->fd, pdu, length, MSG_DONTWAIT | MSG_NOSIGNAL);

    if (n == (ssize_t)length)
        return 0;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS))
        return 1;
    return -1;
}

static struct le_gatt_request *head(struct le_gatt_conn *c)
{
    return c->queue_count ? &c->queue[c->queue_head] : NULL;
}

static void pop(struct le_gatt_conn *c)
{
    c->queue_head = (c->queue_head + 1) % LE_GATT_QUEUE;
    c->queue_count--;
    c->op = OP_NONE;
}

/* ---- discovery ---- */

static int disc_primary(struct le_gatt_conn *c)
{
    uint8_t pdu[7] = {ATT_READ_GROUP_REQ};

    put16(pdu + 1, c->next_handle);
    put16(pdu + 3, 0xffff);
    put16(pdu + 5, UUID_PRIMARY);
    c->op = OP_PRIMARY;
    return att_send(c, pdu, sizeof pdu);
}

static int disc_chars(struct le_gatt_conn *c)
{
    uint8_t pdu[7] = {ATT_READ_BY_TYPE_REQ};

    put16(pdu + 1, c->next_handle);
    put16(pdu + 3, c->services[c->service_index].end);
    put16(pdu + 5, UUID_CHARACTERISTIC);
    c->op = OP_CHARS;
    return att_send(c, pdu, sizeof pdu);
}

/* Last handle that can belong to characteristic char_index. */
static unsigned char_end(const struct le_gatt_conn *c, unsigned index)
{
    if (index + 1 < c->char_count)
        return c->chars[index + 1].declaration - 1U;
    return c->services[c->service_index].end;
}

static int disc_descs(struct le_gatt_conn *c)
{
    uint8_t pdu[5] = {ATT_FIND_INFO_REQ};

    put16(pdu + 1, c->next_handle);
    put16(pdu + 3, char_end(c, c->char_index));
    c->op = OP_DESCS;
    return att_send(c, pdu, sizeof pdu);
}

static void emit_service(struct le_gatt *g, struct le_gatt_conn *c)
{
    static unsigned char out[OUT_MAX], service[OUT_MAX], ch[1024], de[64];
    struct ep_writer w = {out, sizeof out, 0, 0};
    struct ep_writer s = {service, sizeof service, 0, 0};
    const struct le_gatt_service *sv = &c->services[c->service_index];
    unsigned i, k;

    put_uuid(&s, &sv->uuid);
    ep_uint(&s, 2, sv->start);
    for (i = 0; i < c->char_count; i++) {
        const struct le_gatt_char *cr = &c->chars[i];
        struct ep_writer cw = {ch, sizeof ch, 0, 0};

        put_uuid(&cw, &cr->uuid);
        ep_uint(&cw, 2, cr->value);
        ep_uint(&cw, 3, cr->properties);
        for (k = 0; k < cr->descs; k++) {
            const struct le_gatt_desc *d = &c->descs[cr->first_desc + k];
            struct ep_writer dw = {de, sizeof de, 0, 0};

            put_uuid(&dw, &d->uuid);
            ep_uint(&dw, 2, d->handle);
            ep_bytes(&cw, 4, de, dw.length);
        }
        if (!cw.error)
            ep_bytes(&s, 3, ch, cw.length);
    }
    ep_uint(&w, 1, c->address);
    if (!s.error)
        ep_bytes(&w, 2, service, s.length);
    emit(g, c->client, LE_GATT_MSG_SERVICES, &w);
}

/* Move discovery on to the next characteristic needing descriptors, the
 * next service, or the end.  Returns the att_send result, or 2 when
 * discovery finished. */
static int disc_next(struct le_gatt *g, struct le_gatt_conn *c)
{
    for (;;) {
        if (c->service_index >= c->service_count) {
            unsigned char b[16];
            struct ep_writer w = {b, sizeof b, 0, 0};

            ep_uint(&w, 1, c->address);
            emit(g, c->client, LE_GATT_MSG_SERVICES_DONE, &w);
            return 2;
        }
        if (c->op == OP_PRIMARY || c->op == OP_NONE) {
            /* start this service */
            c->char_count = c->desc_count = c->char_index = 0;
            c->next_handle = c->services[c->service_index].start;
            return disc_chars(c);
        }
        while (c->char_index < c->char_count) {
            unsigned start = c->chars[c->char_index].value + 1U;

            c->next_handle = (uint16_t)start;
            if (c->next_handle <= char_end(c, c->char_index) &&
                c->next_handle != 0)
                return disc_descs(c);
            c->char_index++;
            c->op = OP_CHARS;
        }
        emit_service(g, c);
        c->service_index++;
        c->op = OP_NONE;
    }
}

/* ---- request processing ---- */

static void finish_error(struct le_gatt *g, struct le_gatt_conn *c, int error)
{
    struct le_gatt_request *r = head(c);

    if (r->type == LE_GATT_MSG_GET_SERVICES)
        send_gatt_error(g, c->client, c->address, 0, error);
    else
        send_gatt_error(g, c->client, c->address, r->handle, error);
    pop(c);
}

static int send_prepare(struct le_gatt_conn *c);

/* Start the request at the head of the queue.  Returns <0 on a dead socket,
 * 1 when the socket is full (try again), 0 otherwise. */
static int start(struct le_gatt_conn *c)
{
    struct le_gatt_request *r = head(c);
    uint8_t pdu[LE_GATT_MTU];
    int rc;

    switch (r->type) {
    case LE_GATT_MSG_READ:
    case LE_GATT_MSG_READ_DESC:
        pdu[0] = ATT_READ_REQ;
        put16(pdu + 1, r->handle);
        c->value_length = 0;
        c->op = OP_READ;
        return att_send(c, pdu, 3);
    case LE_GATT_MSG_WRITE:
    case LE_GATT_MSG_WRITE_DESC:
        if (r->type == LE_GATT_MSG_WRITE && !r->response) {
            if (r->length + 3U > c->mtu) {
                pop(c);
                return 0;
            }
            pdu[0] = ATT_WRITE_CMD;
            put16(pdu + 1, r->handle);
            memcpy(pdu + 3, r->data, r->length);
            rc = att_send(c, pdu, 3U + r->length);
            if (!rc)
                pop(c);
            return rc;
        }
        if (r->length + 3U <= c->mtu) {
            pdu[0] = ATT_WRITE_REQ;
            put16(pdu + 1, r->handle);
            memcpy(pdu + 3, r->data, r->length);
            c->op = OP_WRITE;
            return att_send(c, pdu, 3U + r->length);
        }
        c->offset = 0;  /* long write: prepared chunks, then execute */
        return send_prepare(c);
    case LE_GATT_MSG_GET_SERVICES:
        c->service_count = c->service_index = 0;
        c->next_handle = 1;
        return disc_primary(c);
    }
    pop(c);
    return 0;
}

static int send_prepare(struct le_gatt_conn *c)
{
    struct le_gatt_request *r = head(c);
    uint8_t pdu[LE_GATT_MTU];
    unsigned part = r->length - c->offset;

    if (!part) {
        pdu[0] = ATT_EXECUTE_REQ;
        pdu[1] = 0x01;
        c->op = OP_EXECUTE;
        return att_send(c, pdu, 2);
    }
    if (part > c->mtu - 5U)
        part = c->mtu - 5U;
    pdu[0] = ATT_PREPARE_REQ;
    put16(pdu + 1, r->handle);
    put16(pdu + 3, c->offset);
    memcpy(pdu + 5, r->data + c->offset, part);
    c->value_length = (uint16_t)part;
    c->op = OP_PREPARE;
    return att_send(c, pdu, 5U + part);
}

/* A response to the outstanding request.  Returns <0 when the socket died. */
static int on_response(struct le_gatt *g, struct le_gatt_conn *c,
                       const uint8_t *p, size_t n)
{
    struct le_gatt_request *r = head(c);
    unsigned i, length;
    int rc;

    if (c->op == OP_MTU) {
        if (p[0] == ATT_MTU_RSP && n >= 3) {
            unsigned server = get16(p + 1);

            c->mtu = (uint16_t)(server < LE_GATT_MTU ? server : LE_GATT_MTU);
            if (c->mtu < 23)
                c->mtu = 23;
        } else {
            c->mtu = 23;  /* the server does not do MTU exchange */
        }
        c->op = OP_NONE;
        c->state = ST_READY;
        send_connection(g, c->client, c->address, 1, c->mtu, 0);
        return 0;
    }
    if (!r)
        return 0;

    if (p[0] == ATT_ERROR_RSP) {
        int code = n >= 5 ? p[4] : 0x0e;

        switch (c->op) {
        case OP_PRIMARY:
            if (code != ATT_E_NOT_FOUND)
                break;
            c->service_index = 0;
            c->op = OP_PRIMARY;
            rc = disc_next(g, c);
            if (rc == 2) {
                pop(c);
                return 0;
            }
            return rc < 0 ? rc : 0;
        case OP_CHARS:
        case OP_DESCS:
            if (code != ATT_E_NOT_FOUND)
                break;
            if (c->op == OP_DESCS)
                c->char_index++;
            c->op = OP_CHARS;
            rc = disc_next(g, c);
            if (rc == 2) {
                pop(c);
                return 0;
            }
            return rc < 0 ? rc : 0;
        case OP_READ:
            /* a Read Blob past a value of exactly the size of one read */
            if (c->value_length && code == ATT_E_ATTR_NOT_LONG) {
                send_data(g, c->client, LE_GATT_MSG_READ_RESPONSE, c->address,
                          r->handle, c->value, c->value_length);
                pop(c);
                return 0;
            }
            break;
        }
        finish_error(g, c, code);
        return 0;
    }

    switch (c->op) {
    case OP_READ:
        if (p[0] != ATT_READ_RSP && p[0] != ATT_READ_BLOB_RSP)
            return 0;
        length = (unsigned)n - 1U;
        if (length > LE_GATT_VALUE_MAX - c->value_length)
            length = LE_GATT_VALUE_MAX - c->value_length;
        memcpy(c->value + c->value_length, p + 1, length);
        c->value_length = (uint16_t)(c->value_length + length);
        if (n - 1U == c->mtu - 1U && c->value_length < LE_GATT_VALUE_MAX) {
            uint8_t pdu[5] = {ATT_READ_BLOB_REQ};

            put16(pdu + 1, r->handle);
            put16(pdu + 3, c->value_length);
            return att_send(c, pdu, sizeof pdu) < 0 ? -1 : 0;
        }
        send_data(g, c->client, LE_GATT_MSG_READ_RESPONSE, c->address,
                  r->handle, c->value, c->value_length);
        pop(c);
        return 0;
    case OP_WRITE:
        if (p[0] != ATT_WRITE_RSP)
            return 0;
        send_handle(g, c->client, LE_GATT_MSG_WRITE_RESPONSE, c->address,
                    r->handle);
        pop(c);
        return 0;
    case OP_PREPARE:
        if (p[0] != ATT_PREPARE_RSP)
            return 0;
        c->offset = (uint16_t)(c->offset + c->value_length);
        return send_prepare(c) < 0 ? -1 : 0;
    case OP_EXECUTE:
        if (p[0] != ATT_EXECUTE_RSP)
            return 0;
        send_handle(g, c->client, LE_GATT_MSG_WRITE_RESPONSE, c->address,
                    r->handle);
        pop(c);
        return 0;
    case OP_PRIMARY: {
        unsigned last = 0;

        if (p[0] != ATT_READ_GROUP_RSP || n < 2)
            return 0;
        length = p[1];
        if (length != 6 && length != 20) {
            finish_error(g, c, 0x0e);
            return 0;
        }
        for (i = 2; i + length <= n; i += length) {
            if (c->service_count < LE_GATT_SERVICES_MAX) {
                struct le_gatt_service *s = &c->services[c->service_count++];

                s->start = (uint16_t)get16(p + i);
                s->end = (uint16_t)get16(p + i + 2);
                take_uuid(&s->uuid, p + i + 4, length - 4U);
            }
            last = get16(p + i + 2);
        }
        if (last && last < 0xffff && last + 1U > c->next_handle) {
            c->next_handle = (uint16_t)(last + 1U);
            return disc_primary(c) < 0 ? -1 : 0;
        }
        c->service_index = 0;
        rc = disc_next(g, c);
        if (rc == 2)
            pop(c);
        return rc < 0 ? rc : 0;
    }
    case OP_CHARS: {
        unsigned last = 0;
        const struct le_gatt_service *sv = &c->services[c->service_index];

        if (p[0] != ATT_READ_BY_TYPE_RSP || n < 2)
            return 0;
        length = p[1];
        if (length != 7 && length != 21) {
            finish_error(g, c, 0x0e);
            return 0;
        }
        for (i = 2; i + length <= n; i += length) {
            last = get16(p + i);
            if (c->char_count < LE_GATT_CHARS_MAX) {
                struct le_gatt_char *ch = &c->chars[c->char_count++];

                ch->declaration = (uint16_t)last;
                ch->properties = p[i + 2];
                ch->value = (uint16_t)get16(p + i + 3);
                take_uuid(&ch->uuid, p + i + 5, length - 5U);
                ch->first_desc = (uint16_t)c->desc_count;
                ch->descs = 0;
            }
        }
        if (last && last < sv->end && last + 1U > c->next_handle) {
            c->next_handle = (uint16_t)(last + 1U);
            return disc_chars(c) < 0 ? -1 : 0;
        }
        c->char_index = 0;
        rc = disc_next(g, c);
        if (rc == 2)
            pop(c);
        return rc < 0 ? rc : 0;
    }
    case OP_DESCS: {
        unsigned last = 0, format;
        struct le_gatt_char *ch = &c->chars[c->char_index];

        if (p[0] != ATT_FIND_INFO_RSP || n < 2)
            return 0;
        format = p[1];
        length = format == 1 ? 4 : format == 2 ? 18 : 0;
        if (!length) {
            finish_error(g, c, 0x0e);
            return 0;
        }
        for (i = 2; i + length <= n; i += length) {
            last = get16(p + i);
            if (c->desc_count < LE_GATT_DESCS_MAX) {
                struct le_gatt_desc *d = &c->descs[c->desc_count++];

                d->handle = (uint16_t)last;
                take_uuid(&d->uuid, p + i + 2, length - 2U);
                ch->descs++;
            }
        }
        if (last && last < char_end(c, c->char_index)) {
            c->next_handle = (uint16_t)(last + 1U);
            return disc_descs(c) < 0 ? -1 : 0;
        }
        c->char_index++;
        c->op = OP_CHARS;
        rc = disc_next(g, c);
        if (rc == 2)
            pop(c);
        return rc < 0 ? rc : 0;
    }
    }
    return 0;
}

/* One PDU from the device.  Returns <0 when the socket died. */
static int on_pdu(struct le_gatt *g, struct le_gatt_conn *c, const uint8_t *p,
                  size_t n)
{
    uint8_t reply[5];

    if (!n)
        return 0;
    switch (p[0]) {
    case ATT_NOTIFY:
    case ATT_INDICATE:
        if (n < 3)
            return 0;
        if (p[0] == ATT_INDICATE) {
            reply[0] = ATT_CONFIRM;
            if (att_send(c, reply, 1) < 0)
                return -1;
        }
        send_data(g, c->client, LE_GATT_MSG_NOTIFY_DATA, c->address,
                  get16(p + 1), p + 3, n - 3U);
        return 0;
    case ATT_MTU_REQ:
        /* The device asks too: answer with ours; both sides use the lower. */
        if (n >= 3) {
            unsigned peer = get16(p + 1);

            reply[0] = ATT_MTU_RSP;
            put16(reply + 1, LE_GATT_MTU);
            if (att_send(c, reply, 3) < 0)
                return -1;
            if (c->state == ST_READY && peer >= 23 && peer < c->mtu)
                c->mtu = (uint16_t)peer;
        }
        return 0;
    }
    /* There is no local GATT server: a request from the device gets an
     * error (discovery requests "not found" so the device's discovery ends
     * cleanly), and commands are ignored. */
    if (!(p[0] & 0x40) && !(p[0] & 1) && p[0] != ATT_CONFIRM) {
        reply[0] = ATT_ERROR_RSP;
        reply[1] = p[0];
        put16(reply + 2, n >= 3 ? get16(p + 1) : 0);
        reply[4] = (p[0] == ATT_FIND_INFO_REQ || p[0] == ATT_FIND_BY_TYPE_REQ ||
                    p[0] == ATT_READ_BY_TYPE_REQ || p[0] == ATT_READ_GROUP_REQ)
                       ? ATT_E_NOT_FOUND
                       : ATT_E_REQ_NOT_SUPPORTED;
        return att_send(c, reply, 5) < 0 ? -1 : 0;
    }
    if (c->op == OP_NONE)
        return 0;
    c->deadline_ms = 0;
    return on_response(g, c, p, n);
}

static void conn_tick(struct le_gatt *g, struct le_gatt_conn *c,
                      uint64_t now)
{
    uint8_t pdu[LE_GATT_MTU + 8];
    unsigned budget;

    if (c->state == ST_CONNECTING) {
        struct pollfd pf = {c->fd, POLLOUT, 0};
        int err = 0;
        socklen_t len = sizeof err;

        if (poll(&pf, 1, 0) <= 0 || !pf.revents) {
            if (now >= c->deadline_ms)
                conn_end(g, c, LE_GATT_ERR_CONN_TIMEOUT);
            return;
        }
        if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &len) || err ||
            (pf.revents & (POLLERR | POLLHUP) && !(pf.revents & POLLOUT))) {
            conn_end(g, c, err == ETIMEDOUT ? LE_GATT_ERR_CONN_TIMEOUT
                                           : LE_GATT_ERR_CONN_FAILED);
            return;
        }
        pdu[0] = ATT_MTU_REQ;
        put16(pdu + 1, LE_GATT_MTU);
        c->state = ST_MTU;
        c->op = OP_MTU;
        c->mtu = 23;
        c->deadline_ms = now + 5000U;
        if (att_send(c, pdu, 3) < 0) {
            conn_end(g, c, LE_GATT_ERR_CONN_FAILED);
            return;
        }
    }

    for (budget = 16; budget; budget--) {
        ssize_t n = recv(c->fd, pdu, sizeof pdu, MSG_DONTWAIT);

        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                break;
            conn_end(g, c, LE_GATT_ERR_REMOTE_CLOSED);
            return;
        }
        if (n == 0) {
            conn_end(g, c, LE_GATT_ERR_REMOTE_CLOSED);
            return;
        }
        if (on_pdu(g, c, pdu, (size_t)n) < 0) {
            conn_end(g, c, LE_GATT_ERR_REMOTE_CLOSED);
            return;
        }
        if (c->state == ST_FREE)
            return;
    }

    if (c->op != OP_NONE) {
        if (c->deadline_ms && now >= c->deadline_ms) {
            if (c->op == OP_MTU) {
                /* No answer to MTU exchange: carry on with the default. */
                c->op = OP_NONE;
                c->state = ST_READY;
                c->mtu = 23;
                send_connection(g, c->client, c->address, 1, c->mtu, 0);
            } else {
                /* ATT timeout: the bearer is unusable (Core Vol 3 F 3.3.3). */
                finish_error(g, c, LE_GATT_ERR_CONN_TIMEOUT);
                conn_end(g, c, LE_GATT_ERR_CONN_TIMEOUT);
                return;
            }
        } else if (!c->deadline_ms) {
            c->deadline_ms = now + LE_GATT_ATT_TIMEOUT_MS;
        }
        if (c->op != OP_NONE)
            return;
    }

    while (c->state == ST_READY && c->op == OP_NONE && c->queue_count) {
        int rc = start(c);

        if (rc < 0) {
            conn_end(g, c, LE_GATT_ERR_REMOTE_CLOSED);
            return;
        }
        if (rc > 0) {
            c->op = OP_NONE;  /* socket full: retry next tick */
            return;
        }
        c->deadline_ms = c->op != OP_NONE ? now + LE_GATT_ATT_TIMEOUT_MS : 0;
    }
}

void le_gatt_tick(struct le_gatt *g, uint64_t now_ms)
{
    unsigned i;

    for (i = 0; i < LE_GATT_SLOTS; i++)
        if (g->conns[i].state != ST_FREE)
            conn_tick(g, &g->conns[i], now_ms);
    flush_free(g);
}

/* ---- client messages ---- */

struct parsed {
    uint64_t address, type, handle, response, has_addr_type, addr_type;
    const unsigned char *data;
    size_t length;
};

static int parse(const void *body, size_t length, struct parsed *m)
{
    struct ep_reader r;
    struct ep_field f;
    int rc;

    memset(m, 0, sizeof *m);
    ep_reader_init(&r, body, length);
    while ((rc = ep_next(&r, &f)) > 0) {
        if (f.wire == 2) {
            if (f.number == 3 || f.number == 4) {
                m->data = f.data;
                m->length = f.length;
            }
            continue;
        }
        switch (f.number) {
        case 1: m->address = f.value; break;
        case 2: m->type = f.value; m->handle = f.value; break;
        case 3: m->response = f.value; m->has_addr_type = f.value; break;
        case 4: m->addr_type = f.value; break;
        }
    }
    return rc < 0 ? -1 : 0;
}

static void device_request(struct le_gatt *g, int client,
                           const struct parsed *m, uint64_t now)
{
    struct le_gatt_conn *c = find(g, m->address);
    unsigned i;
    int fd;

    switch (m->type) {
    case LE_GATT_REQ_CONNECT:
    case LE_GATT_REQ_CONNECT_WITH_CACHE:
    case LE_GATT_REQ_CONNECT_NO_CACHE:
        if (c) {
            if (c->state == ST_READY)
                send_connection(g, client, c->address, 1, c->mtu, 0);
            c->client = client;
            return;
        }
        for (i = 0; i < LE_GATT_SLOTS && i < g->limit; i++)
            if (g->conns[i].state == ST_FREE)
                break;
        if (i >= LE_GATT_SLOTS || i >= g->limit) {
            send_connection(g, client, m->address, 0, 0,
                            LE_GATT_ERR_NO_RESOURCES);
            return;
        }
        fd = g->open ? g->open(g->context, m->address,
                               m->has_addr_type ? (unsigned)m->addr_type : 0)
                     : -ENOSYS;
        if (fd < 0) {
            send_connection(g, client, m->address, 0, 0,
                            LE_GATT_ERR_CONN_FAILED);
            return;
        }
        c = &g->conns[i];
        conn_reset(c);
        c->fd = fd;
        c->client = client;
        c->address = m->address;
        c->addr_type = (uint8_t)m->addr_type;
        c->state = ST_CONNECTING;
        c->mtu = 23;
        c->deadline_ms = now + LE_GATT_CONNECT_MS;
        free_changed(g);
        return;
    case LE_GATT_REQ_DISCONNECT:
        if (c)
            conn_end(g, c, 0);
        else
            send_connection(g, client, m->address, 0, 0, 0);
        return;
    case LE_GATT_REQ_CLEAR_CACHE:
        /* No cache is kept here, so there is never anything to clear. */
        send_result(g, client, LE_GATT_MSG_CLEAR_CACHE, m->address, 1, 0);
        return;
    case LE_GATT_REQ_PAIR:
        send_result(g, client, 85, m->address, 0, LE_GATT_ERR_BUSY);
        return;
    case LE_GATT_REQ_UNPAIR:
        send_result(g, client, 86, m->address, 0, LE_GATT_ERR_BUSY);
        return;
    }
}

static void queue_request(struct le_gatt *g, int client, unsigned type,
                          const struct parsed *m)
{
    struct le_gatt_conn *c = find(g, m->address);
    struct le_gatt_request *r;
    unsigned handle = type == LE_GATT_MSG_GET_SERVICES ? 0 : (unsigned)m->handle;

    if (!c || c->state != ST_READY) {
        send_gatt_error(g, client, m->address, handle, LE_GATT_ERR_NOT_CONNECTED);
        return;
    }
    if (c->queue_count >= LE_GATT_QUEUE) {
        send_gatt_error(g, client, m->address, handle, LE_GATT_ERR_NO_RESOURCES);
        return;
    }
    if (m->length > LE_GATT_VALUE_MAX) {
        send_gatt_error(g, client, m->address, handle, LE_GATT_ERR_TOO_LONG);
        return;
    }
    r = &c->queue[(c->queue_head + c->queue_count) % LE_GATT_QUEUE];
    r->type = (uint8_t)type;
    r->handle = (uint16_t)handle;
    r->response = type == LE_GATT_MSG_WRITE ? (m->response != 0) : 1;
    r->length = (uint16_t)m->length;
    if (m->length)
        memcpy(r->data, m->data, m->length);
    c->queue_count++;
    c->client = client;
}

int le_gatt_message(struct le_gatt *g, int client, unsigned type,
                    const void *body, size_t length, uint64_t now_ms)
{
    struct parsed m;

    switch (type) {
    case LE_GATT_MSG_DEVICE_REQUEST:
    case LE_GATT_MSG_GET_SERVICES:
    case LE_GATT_MSG_READ:
    case LE_GATT_MSG_WRITE:
    case LE_GATT_MSG_READ_DESC:
    case LE_GATT_MSG_WRITE_DESC:
    case LE_GATT_MSG_NOTIFY:
        break;
    case LE_GATT_MSG_SUBSCRIBE_FREE:
        if (client >= 0 && (unsigned)client < LE_GATT_CLIENTS) {
            g->subscribers |= 1U << client;
            g->free_dirty |= 1U << client;
            flush_free(g);
        }
        return 1;
    default:
        return 0;
    }
    if (parse(body, length, &m))
        return -1;
    if (type == LE_GATT_MSG_DEVICE_REQUEST) {
        device_request(g, client, &m, now_ms);
    } else if (type == LE_GATT_MSG_NOTIFY) {
        /* Notifications are forwarded for every handle; Home Assistant
         * writes the CCCD itself (REMOTE_CACHING). */
        struct le_gatt_conn *c = find(g, m.address);

        if (!c || c->state != ST_READY)
            send_gatt_error(g, client, m.address, (unsigned)m.handle,
                            LE_GATT_ERR_NOT_CONNECTED);
        else
            send_handle(g, client, LE_GATT_MSG_NOTIFY_RESPONSE, m.address,
                        (unsigned)m.handle);
    } else {
        queue_request(g, client, type, &m);
    }
    flush_free(g);
    return 1;
}

void le_gatt_client_close(struct le_gatt *g, int client)
{
    unsigned i;

    for (i = 0; i < LE_GATT_SLOTS; i++)
        if (g->conns[i].state != ST_FREE && g->conns[i].client == client) {
            conn_reset(&g->conns[i]);
            free_changed(g);
        }
    if (client >= 0 && (unsigned)client < LE_GATT_CLIENTS) {
        g->subscribers &= ~(1U << client);
        g->free_dirty &= ~(1U << client);
    }
    flush_free(g);
}

void le_gatt_close_all(struct le_gatt *g)
{
    unsigned i;

    for (i = 0; i < LE_GATT_SLOTS; i++)
        if (g->conns[i].state != ST_FREE)
            conn_end(g, &g->conns[i], LE_GATT_ERR_CONN_FAILED);
    flush_free(g);
}

void le_gatt_init(struct le_gatt *g, le_gatt_send_fn send,
                  le_gatt_open_fn open, void *context)
{
    unsigned i;

    memset(g, 0, sizeof *g);
    for (i = 0; i < LE_GATT_SLOTS; i++) {
        g->conns[i].fd = -1;
        conn_reset(&g->conns[i]);
    }
    g->limit = LE_GATT_SLOTS;
    g->send = send;
    g->open = open;
    g->context = context;
}

/* ---- transports ---- */

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_L2CAP 0
#define BDADDR_LE_PUBLIC 1
#define BDADDR_LE_RANDOM 2
#define L2CAP_CID_ATT 4

struct le_sockaddr_l2 {
    sa_family_t l2_family;
    unsigned short l2_psm;
    uint8_t l2_bdaddr[6];
    unsigned short l2_cid;
    uint8_t l2_bdaddr_type;
};

static void att_address(uint64_t address, uint8_t out[6])
{
    unsigned i;

    for (i = 0; i < 6; i++)
        out[i] = (uint8_t)(address >> (8 * i));
}

int le_gatt_open_l2cap(void *context, uint64_t address, unsigned addr_type)
{
    struct le_sockaddr_l2 local, peer;
    int fd, saved;

    (void)context;
    fd = socket(AF_BLUETOOTH, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC,
                BTPROTO_L2CAP);
    if (fd < 0)
        return -errno;
    memset(&local, 0, sizeof local);
    local.l2_family = AF_BLUETOOTH;
    local.l2_cid = (unsigned short)L2CAP_CID_ATT;  /* little-endian host */
    local.l2_bdaddr_type = BDADDR_LE_PUBLIC;
    if (bind(fd, (struct sockaddr *)&local, sizeof local) < 0)
        goto fail;
    memset(&peer, 0, sizeof peer);
    peer.l2_family = AF_BLUETOOTH;
    peer.l2_cid = (unsigned short)L2CAP_CID_ATT;
    peer.l2_bdaddr_type = addr_type == 1 ? BDADDR_LE_RANDOM : BDADDR_LE_PUBLIC;
    att_address(address, peer.l2_bdaddr);
    if (connect(fd, (struct sockaddr *)&peer, sizeof peer) < 0 &&
        errno != EINPROGRESS && errno != EAGAIN)
        goto fail;
    return fd;
fail:
    saved = errno;
    close(fd);
    return -saved;
}

int le_gatt_open_unix(void *context, uint64_t address, unsigned addr_type)
{
    struct sockaddr_un a;
    uint8_t hello[7];
    const char *path = context;
    int fd, saved;

    if (!path || strlen(path) >= sizeof a.sun_path)
        return -EINVAL;
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -errno;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, path, strlen(path));
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0)
        goto fail;
    att_address(address, hello);
    hello[6] = (uint8_t)addr_type;
    if (send(fd, hello, sizeof hello, MSG_NOSIGNAL) != (ssize_t)sizeof hello)
        goto fail;
    if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0)
        goto fail;
    return fd;
fail:
    saved = errno;
    close(fd);
    return -saved ? -saved : -EIO;
}
