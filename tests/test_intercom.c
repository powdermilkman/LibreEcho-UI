/* Echo intercom transport (src/adapter/intercom.c) over loopback UDP: two
 * ends exchange audio, the jitter buffer prebuffers, reorders and fills gaps,
 * wrong tokens and wrong addresses are dropped, and every way a call ends. */
#define _POSIX_C_SOURCE 200809L
#include "adapter/intercom.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "check failed at %s:%d: %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)
#define TOKEN "00112233445566778899aabbccddeeff"
#define OTHER "ffeeddccbbaa99887766554433221100"
#define PA 46055
#define PB 46056

static void fill(int16_t *f, int16_t v) { for (unsigned i = 0; i < LE_INTERCOM_FRAME; i++) f[i] = v; }

static int start_pair(struct le_intercom *a, struct le_intercom *b, uint64_t now)
{
    le_intercom_init(a);
    le_intercom_init(b);
    if (le_intercom_start(a, "127.0.0.1", PB, PA, TOKEN, 1, now)) return -1;
    if (le_intercom_start(b, "127.0.0.1", PA, PB, TOKEN, 0, now)) return -1;
    return 0;
}

static void settle(void) { struct timespec t = {0, 20000000L}; nanosleep(&t, NULL); }

static int test_token(void)
{
    uint8_t t[16];
    CHECK(le_intercom_parse_token(TOKEN, t) == 0 && t[0] == 0x00 && t[15] == 0xff);
    CHECK(le_intercom_parse_token("short", t) < 0);
    CHECK(le_intercom_parse_token("zz112233445566778899aabbccddeeff", t) < 0);
    return 0;
}

static int test_audio_both_ways_with_prebuffer(void)
{
    struct le_intercom a, b;
    int16_t f[LE_INTERCOM_FRAME], out[LE_INTERCOM_FRAME];
    uint64_t now = 1000;

    CHECK(start_pair(&a, &b, now) == 0);
    fill(f, 1000);
    CHECK(le_intercom_send(&a, f, now) == 0);
    CHECK(le_intercom_send(&a, f, now) == 0);
    settle();
    CHECK(le_intercom_receive(&b, now) == 2);
    CHECK(le_intercom_pull(&b, out) == 0); /* 40 ms buffered, prebuffer is 60 */
    CHECK(le_intercom_send(&a, f, now) == 0);
    settle();
    CHECK(le_intercom_receive(&b, now) == 1);
    for (int i = 0; i < 3; i++) {
        CHECK(le_intercom_pull(&b, out) == 1);
        CHECK(out[0] == 1000 && out[LE_INTERCOM_FRAME - 1] == 1000);
    }
    CHECK(le_intercom_pull(&b, out) == 0); /* dry: back to prebuffering */
    fill(f, -7);
    CHECK(le_intercom_send(&b, f, now) == 0);
    settle();
    CHECK(le_intercom_receive(&a, now) == 1);
    le_intercom_stop(&a, 0);
    le_intercom_stop(&b, 0);
    return 0;
}

/* Inject a raw packet from a socket bound to the given port. */
static int inject(unsigned from_port, unsigned to_port, const char *token_hex, uint16_t seq, int16_t value)
{
    uint8_t p[LE_INTERCOM_PACKET], tok[16];
    struct sockaddr_in me, to;
    int fd = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    if (fd < 0 || le_intercom_parse_token(token_hex, tok)) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&me, 0, sizeof me); me.sin_family = AF_INET; me.sin_port = htons((uint16_t)from_port); me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (from_port && bind(fd, (struct sockaddr *)&me, sizeof me)) { close(fd); return -1; }
    memcpy(p, "LEIC", 4); p[4] = 1; p[5] = 1; p[6] = (uint8_t)seq; p[7] = (uint8_t)(seq >> 8); memcpy(p + 8, tok, 16);
    for (unsigned i = 0; i < LE_INTERCOM_FRAME; i++) { p[24 + 2 * i] = (uint8_t)value; p[25 + 2 * i] = (uint8_t)((uint16_t)value >> 8); }
    memset(&to, 0, sizeof to); to.sin_family = AF_INET; to.sin_port = htons((uint16_t)to_port); to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ssize_t n = sendto(fd, p, sizeof p, 0, (struct sockaddr *)&to, sizeof to);
    close(fd);
    return n == (ssize_t)sizeof p ? 0 : -1;
}

static int test_reorder_gap_and_late(void)
{
    struct le_intercom b;
    int16_t out[LE_INTERCOM_FRAME];
    uint64_t now = 0;

    le_intercom_init(&b);
    /* The peer is 127.0.0.1 (any port: packets are matched on address and token). */
    CHECK(le_intercom_start(&b, "127.0.0.1", PA, PB, TOKEN, 0, now) == 0);
    CHECK(inject(0, PB, TOKEN, 10, 10) == 0);
    CHECK(inject(0, PB, TOKEN, 12, 12) == 0); /* 11 missing */
    CHECK(inject(0, PB, TOKEN, 13, 13) == 0);
    settle();
    CHECK(le_intercom_receive(&b, now) == 3);
    CHECK(le_intercom_pull(&b, out) == 1 && out[0] == 10);
    CHECK(inject(0, PB, TOKEN, 11, 11) == 0); /* arrives late but in time */
    settle();
    CHECK(le_intercom_receive(&b, now) == 1);
    CHECK(le_intercom_pull(&b, out) == 1 && out[0] == 11);
    CHECK(le_intercom_pull(&b, out) == 1 && out[0] == 12);
    CHECK(inject(0, PB, TOKEN, 11, 99) == 0); /* too late now: dropped */
    settle();
    le_intercom_receive(&b, now);
    CHECK(b.frames_late == 1);
    CHECK(le_intercom_pull(&b, out) == 1 && out[0] == 13);
    /* A gap inside the buffer plays as silence. */
    CHECK(inject(0, PB, TOKEN, 15, 15) == 0);
    CHECK(inject(0, PB, TOKEN, 16, 16) == 0);
    CHECK(inject(0, PB, TOKEN, 17, 17) == 0);
    settle();
    le_intercom_receive(&b, now);
    CHECK(le_intercom_pull(&b, out) == 1 && out[0] == 0 && b.frames_missing == 1);
    CHECK(le_intercom_pull(&b, out) == 1 && out[0] == 15);
    le_intercom_stop(&b, 0);
    return 0;
}

static int test_wrong_token_dropped(void)
{
    struct le_intercom b;
    le_intercom_init(&b);
    CHECK(le_intercom_start(&b, "127.0.0.1", PA, PB, TOKEN, 0, 0) == 0);
    CHECK(inject(0, PB, OTHER, 1, 5) == 0);
    settle();
    CHECK(le_intercom_receive(&b, 0) == 0);
    le_intercom_stop(&b, 0);
    /* And from another address: the peer is 127.0.0.2, the packet comes from 127.0.0.1. */
    le_intercom_init(&b);
    CHECK(le_intercom_start(&b, "127.0.0.2", PA, PB, TOKEN, 0, 0) == 0);
    CHECK(inject(0, PB, TOKEN, 1, 5) == 0);
    settle();
    CHECK(le_intercom_receive(&b, 0) == 0);
    le_intercom_stop(&b, 0);
    return 0;
}

static int test_endings(void)
{
    struct le_intercom a, b;
    int16_t loud[LE_INTERCOM_FRAME], quiet[LE_INTERCOM_FRAME];
    fill(loud, 3000);
    fill(quiet, 20);

    CHECK(start_pair(&a, &b, 0) == 0);
    CHECK(le_intercom_check(&a, 1000) == LE_INTERCOM_RUNNING);
    CHECK(le_intercom_check(&a, LE_INTERCOM_PEER_LOST_MS) == LE_INTERCOM_END_PEER_LOST);
    /* Quiet audio keeps the link up but is not talking. */
    for (uint64_t t = 0; t <= LE_INTERCOM_SILENCE_MS; t += 1000) {
        le_intercom_send(&b, quiet, t);
        le_intercom_send(&a, quiet, t);
        settle();
        le_intercom_receive(&a, t);
        le_intercom_receive(&b, t);
        int16_t sink[LE_INTERCOM_FRAME];
        while (le_intercom_pull(&a, sink)) {}
        while (le_intercom_pull(&b, sink)) {}
        if (t == 30000) {
            le_intercom_send(&b, loud, t); /* someone in the kitchen talks */
            settle();
            le_intercom_receive(&a, t);
        }
    }
    CHECK(le_intercom_check(&a, LE_INTERCOM_SILENCE_MS) == LE_INTERCOM_RUNNING);
    CHECK(le_intercom_check(&a, 30000 + LE_INTERCOM_SILENCE_MS) == LE_INTERCOM_END_PEER_LOST ||
          le_intercom_check(&a, 30000 + LE_INTERCOM_SILENCE_MS) == LE_INTERCOM_END_SILENCE);
    le_intercom_send(&b, quiet, 30000 + LE_INTERCOM_SILENCE_MS);
    settle();
    le_intercom_receive(&a, 30000 + LE_INTERCOM_SILENCE_MS);
    CHECK(le_intercom_check(&a, 30000 + LE_INTERCOM_SILENCE_MS) == LE_INTERCOM_END_SILENCE);
    CHECK(le_intercom_check(&a, LE_INTERCOM_MAX_MS) == LE_INTERCOM_END_TOO_LONG);
    /* Hanging up tells the other side. */
    le_intercom_stop(&b, 1);
    settle();
    le_intercom_receive(&a, 61000);
    CHECK(le_intercom_check(&a, 61000) == LE_INTERCOM_END_PEER_HUNG_UP);
    CHECK(!strcmp(le_intercom_end_name(LE_INTERCOM_END_PEER_HUNG_UP), "peer_hung_up"));
    le_intercom_stop(&a, 0);
    CHECK(a.fd < 0 && a.state == LE_INTERCOM_IDLE);
    CHECK(le_intercom_send(&a, loud, 0) < 0);
    return 0;
}

static int test_tones(void)
{
    int16_t a[LE_INTERCOM_TONE_MAX], b[LE_INTERCOM_TONE_MAX];
    size_t na = le_intercom_tone(LE_INTERCOM_TONE_START, a, LE_INTERCOM_TONE_MAX);
    size_t nb = le_intercom_tone(LE_INTERCOM_TONE_END, b, LE_INTERCOM_TONE_MAX);
    int peak = 0;

    CHECK(na > 3200 && na <= LE_INTERCOM_TONE_MAX && nb == na);
    CHECK(a[0] == 0 && abs(a[1]) < 200);           /* ramps in, no click */
    for (size_t i = 0; i < na; i++)
        if (abs(a[i]) > peak)
            peak = abs(a[i]);
    CHECK(peak > 3000 && peak < 8000);              /* audible, about -16 dBFS */
    CHECK(memcmp(a, b, na * sizeof *a) != 0);       /* start and end differ */
    CHECK(le_intercom_tone(LE_INTERCOM_TONE_START, a, 100) == 100);
    CHECK(le_intercom_tone(LE_INTERCOM_TONE_START, NULL, 100) == 0);
    return 0;
}

int main(void)
{
    if (test_token() || test_audio_both_ways_with_prebuffer() || test_reorder_gap_and_late() ||
        test_wrong_token_dropped() || test_endings() || test_tones())
        return 1;
    puts("intercom: PASS");
    return 0;
}
