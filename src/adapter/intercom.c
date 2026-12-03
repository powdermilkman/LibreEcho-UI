#define _POSIX_C_SOURCE 200809L
#include "intercom.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const uint8_t MAGIC[4] = {'L', 'E', 'I', 'C'};
#define KIND_AUDIO 1U
#define KIND_BYE 2U

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int le_intercom_parse_token(const char *hex, uint8_t token[LE_INTERCOM_TOKEN_BYTES])
{
    size_t i;

    if (!hex || strlen(hex) != 2U * LE_INTERCOM_TOKEN_BYTES)
        return -1;
    for (i = 0; i < LE_INTERCOM_TOKEN_BYTES; i++) {
        int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);

        if (hi < 0 || lo < 0)
            return -1;
        token[i] = (uint8_t)(hi * 16 + lo);
    }
    return 0;
}

void le_intercom_init(struct le_intercom *ic)
{
    memset(ic, 0, sizeof *ic);
    ic->fd = -1;
}

static int frame_is_voice(const int16_t *frame)
{
    int64_t sum = 0;
    unsigned i;

    for (i = 0; i < LE_INTERCOM_FRAME; i++)
        sum += (int64_t)frame[i] * frame[i];
    return sum >= (int64_t)LE_INTERCOM_VOICE_RMS * LE_INTERCOM_VOICE_RMS *
                      (int64_t)LE_INTERCOM_FRAME;
}

static void reset_jitter(struct le_intercom *ic)
{
    memset(ic->have, 0, sizeof ic->have);
    ic->playing = 0;
    ic->seq_known = 0;
}

int le_intercom_start(struct le_intercom *ic, const char *peer_ip,
                      unsigned peer_port, unsigned local_port,
                      const char *token_hex, int caller, uint64_t now_ms)
{
    struct sockaddr_in local;
    int one = 1;

    if (ic->state != LE_INTERCOM_IDLE || !peer_ip || peer_port == 0 ||
        peer_port > 65535 || local_port > 65535)
        return -1;
    memset(&ic->peer, 0, sizeof ic->peer);
    ic->peer.sin_family = AF_INET;
    ic->peer.sin_port = htons((uint16_t)peer_port);
    if (!le_intercom_peer_allowed(peer_ip) ||
        inet_pton(AF_INET, peer_ip, &ic->peer.sin_addr) != 1)
        return -1;
    if (le_intercom_parse_token(token_hex, ic->token) < 0)
        return -1;
    ic->fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (ic->fd < 0)
        return -1;
    (void)setsockopt(ic->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&local, 0, sizeof local);
    local.sin_family = AF_INET;
    local.sin_port = htons((uint16_t)local_port);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ic->fd, (struct sockaddr *)&local, sizeof local) < 0) {
        close(ic->fd);
        ic->fd = -1;
        return -1;
    }
    ic->state = LE_INTERCOM_ACTIVE;
    ic->caller = caller ? 1 : 0;
    ic->started_ms = ic->last_rx_ms = ic->last_voice_ms = now_ms;
    ic->send_seq = 0;
    ic->peer_hung_up = 0;
    ic->frames_received = ic->frames_late = ic->frames_missing = 0;
    reset_jitter(ic);
    return 0;
}

static void header(const struct le_intercom *ic, uint8_t *p, unsigned kind,
                   uint16_t seq)
{
    memcpy(p, MAGIC, 4);
    p[4] = 1;
    p[5] = (uint8_t)kind;
    p[6] = (uint8_t)(seq & 0xffU);
    p[7] = (uint8_t)(seq >> 8);
    memcpy(p + 8, ic->token, LE_INTERCOM_TOKEN_BYTES);
}

int le_intercom_send(struct le_intercom *ic, const int16_t *frame, uint64_t now_ms)
{
    uint8_t packet[LE_INTERCOM_PACKET];
    unsigned i;

    if (ic->state != LE_INTERCOM_ACTIVE || !frame)
        return -1;
    header(ic, packet, KIND_AUDIO, ic->send_seq++);
    for (i = 0; i < LE_INTERCOM_FRAME; i++) {
        uint16_t v = (uint16_t)frame[i];

        packet[LE_INTERCOM_HEADER + 2 * i] = (uint8_t)(v & 0xffU);
        packet[LE_INTERCOM_HEADER + 2 * i + 1] = (uint8_t)(v >> 8);
    }
    if (frame_is_voice(frame))
        ic->last_voice_ms = now_ms;
    /* A full socket buffer just drops this frame, like a lost packet. */
    (void)sendto(ic->fd, packet, sizeof packet, MSG_DONTWAIT,
                 (const struct sockaddr *)&ic->peer, sizeof ic->peer);
    return 0;
}

static void accept_audio(struct le_intercom *ic, uint16_t seq,
                         const uint8_t *payload, uint64_t now_ms)
{
    int16_t *slot;
    int16_t diff;
    unsigned i;

    if (!ic->seq_known) {
        ic->play_seq = seq;
        ic->seq_known = 1;
    }
    diff = (int16_t)(uint16_t)(seq - ic->play_seq);
    if (diff < 0) {
        ic->frames_late++;
        return;
    }
    if (diff >= (int16_t)LE_INTERCOM_JITTER_FRAMES) {
        /* Far ahead (a long stall or the peer restarted): start over here. */
        reset_jitter(ic);
        ic->play_seq = seq;
        ic->seq_known = 1;
    }
    slot = ic->ring[seq % LE_INTERCOM_JITTER_FRAMES];
    for (i = 0; i < LE_INTERCOM_FRAME; i++)
        slot[i] = (int16_t)(uint16_t)((unsigned)payload[2 * i] |
                                      ((unsigned)payload[2 * i + 1] << 8));
    ic->have[seq % LE_INTERCOM_JITTER_FRAMES] = 1;
    ic->frames_received++;
    if (frame_is_voice(slot))
        ic->last_voice_ms = now_ms;
}

int le_intercom_peer_allowed(const char *peer_ip)
{
    struct in_addr ip;
    uint32_t a;

    if (!peer_ip || inet_pton(AF_INET, peer_ip, &ip) != 1)
        return 0;
    a = ntohl(ip.s_addr);
    return (a >> 24) == 10 ||                 /* 10.0.0.0/8 */
           (a >> 20) == ((172U << 4) | 1) ||  /* 172.16.0.0/12 */
           (a >> 16) == ((192U << 8) | 168) ||/* 192.168.0.0/16 */
           (a >> 16) == ((169U << 8) | 254) ||/* 169.254.0.0/16 */
           (a >> 24) == 127;                  /* loopback (tests) */
}

/* Constant-time: the token is the call's only secret. */
static int token_equal(const uint8_t *a, const uint8_t *b)
{
    uint8_t diff = 0;

    for (unsigned i = 0; i < LE_INTERCOM_TOKEN_BYTES; i++)
        diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

int le_intercom_receive(struct le_intercom *ic, uint64_t now_ms)
{
    uint8_t packet[LE_INTERCOM_PACKET + 1];
    int accepted = 0;

    if (ic->state != LE_INTERCOM_ACTIVE)
        return 0;
    /* At most this many datagrams per call: a flood to the call port must not
     * hold the daemon's single event loop. A real peer sends one per 20 ms. */
    for (unsigned budget = 64; budget; budget--) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof from;
        ssize_t n = recvfrom(ic->fd, packet, sizeof packet, MSG_DONTWAIT,
                             (struct sockaddr *)&from, &from_len);
        uint16_t seq;

        if (n < 0)
            break;
        if (from_len != sizeof from || from.sin_family != AF_INET ||
            from.sin_addr.s_addr != ic->peer.sin_addr.s_addr)
            continue;
        if ((size_t)n < LE_INTERCOM_HEADER || memcmp(packet, MAGIC, 4) ||
            packet[4] != 1 || !token_equal(packet + 8, ic->token))
            continue;
        seq = (uint16_t)(packet[6] | (packet[7] << 8));
        if (packet[5] == KIND_BYE && (size_t)n == LE_INTERCOM_HEADER) {
            ic->peer_hung_up = 1;
            ic->last_rx_ms = now_ms;
            continue;
        }
        if (packet[5] != KIND_AUDIO || (size_t)n != LE_INTERCOM_PACKET)
            continue;
        ic->last_rx_ms = now_ms;
        accept_audio(ic, seq, packet + LE_INTERCOM_HEADER, now_ms);
        accepted++;
    }
    return accepted;
}

int le_intercom_pull(struct le_intercom *ic, int16_t *frame)
{
    unsigned i, buffered = 0, slot;

    if (ic->state != LE_INTERCOM_ACTIVE || !ic->seq_known)
        return 0;
    for (i = 0; i < LE_INTERCOM_JITTER_FRAMES; i++)
        buffered += ic->have[i];
    if (!ic->playing) {
        if (buffered < LE_INTERCOM_PREBUFFER_FRAMES)
            return 0;
        ic->playing = 1;
    } else if (!buffered) {
        /* Ran dry: wait for the prebuffer again rather than click. */
        ic->playing = 0;
        return 0;
    }
    slot = ic->play_seq % LE_INTERCOM_JITTER_FRAMES;
    if (ic->have[slot]) {
        memcpy(frame, ic->ring[slot], sizeof ic->ring[slot]);
        ic->have[slot] = 0;
    } else {
        memset(frame, 0, LE_INTERCOM_FRAME * sizeof *frame);
        ic->frames_missing++;
    }
    ic->play_seq++;
    return 1;
}

enum le_intercom_end le_intercom_check(const struct le_intercom *ic, uint64_t now_ms)
{
    if (ic->state != LE_INTERCOM_ACTIVE)
        return LE_INTERCOM_RUNNING;
    if (ic->peer_hung_up)
        return LE_INTERCOM_END_PEER_HUNG_UP;
    if (now_ms - ic->started_ms >= LE_INTERCOM_MAX_MS)
        return LE_INTERCOM_END_TOO_LONG;
    if (now_ms - ic->last_rx_ms >= LE_INTERCOM_PEER_LOST_MS)
        return LE_INTERCOM_END_PEER_LOST;
    if (now_ms - ic->last_voice_ms >= LE_INTERCOM_SILENCE_MS)
        return LE_INTERCOM_END_SILENCE;
    return LE_INTERCOM_RUNNING;
}

void le_intercom_stop(struct le_intercom *ic, int send_bye)
{
    if (ic->state == LE_INTERCOM_ACTIVE && send_bye && ic->fd >= 0) {
        uint8_t packet[LE_INTERCOM_HEADER];
        int i;

        header(ic, packet, KIND_BYE, ic->send_seq);
        /* Three tries: a lost bye only means the peer times out instead. */
        for (i = 0; i < 3; i++)
            (void)sendto(ic->fd, packet, sizeof packet, MSG_DONTWAIT,
                         (const struct sockaddr *)&ic->peer, sizeof ic->peer);
    }
    if (ic->fd >= 0)
        close(ic->fd);
    ic->fd = -1;
    ic->state = LE_INTERCOM_IDLE;
    memset(ic->token, 0, sizeof ic->token);
    reset_jitter(ic);
}

const char *le_intercom_end_name(enum le_intercom_end end)
{
    switch (end) {
    case LE_INTERCOM_END_PEER_LOST: return "peer_lost";
    case LE_INTERCOM_END_SILENCE: return "silence";
    case LE_INTERCOM_END_TOO_LONG: return "too_long";
    case LE_INTERCOM_END_PEER_HUNG_UP: return "peer_hung_up";
    case LE_INTERCOM_RUNNING: break;
    }
    return "running";
}

/* Soft struck notes like the voice earcons (a sine with a little of the 4th
 * harmonic, short attack, exponential decay), about -16 dBFS at the peak. */
size_t le_intercom_tone(enum le_intercom_tone tone, int16_t *out, size_t max)
{
    static const double start_hz[2] = {659.25, 987.77};  /* E5 then B5 */
    static const double end_hz[2] = {987.77, 587.33};    /* B5 then D5 */
    const double *hz = tone == LE_INTERCOM_TONE_END ? end_hz : start_hz;
    const double rate = 16000.0, pi = 3.14159265358979323846;
    const unsigned note_len = 2800U, gap = 2400U;        /* 175 ms notes, 150 ms apart */
    size_t total = gap + note_len, i;

    if (!out)
        return 0;
    if (total > max)
        total = max;
    for (i = 0; i < total; i++)
        out[i] = 0;
    for (unsigned n = 0; n < 2; n++) {
        size_t first = n * gap;

        for (unsigned k = 0; k < note_len && first + k < total; k++) {
            double t = k / rate, env = exp(-t / 0.055), v;

            if (k < 48U)
                env *= k / 48.0;                         /* 3 ms ramp: no click */
            v = 0.16 * env * (sin(2 * pi * hz[n] * t) + 0.12 * sin(8 * pi * hz[n] * t));
            v += out[first + k] / 32768.0;
            if (v > 0.99)
                v = 0.99;
            if (v < -0.99)
                v = -0.99;
            out[first + k] = (int16_t)lrint(v * 32767.0);
        }
    }
    return total;
}
