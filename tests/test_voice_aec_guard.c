#define _POSIX_C_SOURCE 200809L

#include "adapter/voice_aec_guard.h"

#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", \
                __FILE__, __LINE__, #x, errno); \
        result = 1; \
        goto out; \
    } \
} while (0)

struct test_packet {
    struct le_voice_reference_header header;
    int16_t samples[LE_VOICE_REFERENCE_MAX_PACKET_FRAMES];
};

/* Fake reference sender: 2048 frames at 48 kHz -> about 682 samples at 16. */
static int send_packet(int fd, const char *path, uint32_t sequence)
{
    struct sockaddr_un address;
    struct test_packet packet;
    size_t bytes;
    size_t i;

    memset(&packet, 0, sizeof(packet));
    packet.header.magic = LE_VOICE_REFERENCE_MAGIC;
    packet.header.version = LE_VOICE_REFERENCE_VERSION;
    packet.header.header_bytes = sizeof(packet.header);
    packet.header.sequence = sequence;
    packet.header.sample_rate = LE_VOICE_REFERENCE_INPUT_RATE;
    packet.header.channels = 1;
    packet.header.frames = LE_VOICE_REFERENCE_MAX_PACKET_FRAMES;
    packet.header.activity_mask = 1;
    packet.header.monotonic_ns = 1000000000ULL;
    for (i = 0; i < packet.header.frames; ++i)
        packet.samples[i] = (int16_t)(((i % 200U) - 100U) * 20);
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path);
    bytes = sizeof(packet.header) +
            packet.header.frames * sizeof(packet.samples[0]);
    return sendto(fd, &packet, bytes, 0, (struct sockaddr *)&address,
                  (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                              strlen(path) + 1U)) == (ssize_t)bytes
        ? 0 : -1;
}

/* Like send_packet, but white noise, so the canceller has something to
 * learn the echo path from. */
static uint32_t noise_state = 0x4c455245U;

static int send_noise_packet(int fd, const char *path, uint32_t sequence,
                             uint64_t monotonic_ns)
{
    struct sockaddr_un address;
    struct test_packet packet;
    size_t bytes;
    size_t i;

    memset(&packet, 0, sizeof(packet));
    packet.header.magic = LE_VOICE_REFERENCE_MAGIC;
    packet.header.version = LE_VOICE_REFERENCE_VERSION;
    packet.header.header_bytes = sizeof(packet.header);
    packet.header.sequence = sequence;
    packet.header.sample_rate = LE_VOICE_REFERENCE_INPUT_RATE;
    packet.header.channels = 1;
    packet.header.frames = LE_VOICE_REFERENCE_MAX_PACKET_FRAMES;
    packet.header.activity_mask = 1;
    packet.header.monotonic_ns = monotonic_ns;
    for (i = 0; i < packet.header.frames; ++i) {
        noise_state = noise_state * 1664525U + 1013904223U;
        packet.samples[i] = (int16_t)(((noise_state >> 16) & 0x3fffU) - 8192);
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, path);
    bytes = sizeof(packet.header) +
            packet.header.frames * sizeof(packet.samples[0]);
    return sendto(fd, &packet, bytes, 0, (struct sockaddr *)&address,
                  (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                              strlen(path) + 1U)) == (ssize_t)bytes
        ? 0 : -1;
}

/* One 10 ms lock-step frame with a synthetic mic, as waked does it. */
static void frame(struct le_voice_aec *aec,
                  struct le_voice_aec_guard *guard,
                  struct le_voice_reference *reference,
                  int active, uint64_t now_ns, uint64_t *aec_frames)
{
    int16_t mic[LE_VOICE_AEC_FRAME_SAMPLES];
    int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
    int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
    size_t i;

    for (i = 0; i < LE_VOICE_AEC_FRAME_SAMPLES; ++i)
        mic[i] = (int16_t)(((i * 7U) % 300U) - 150);
    (void)le_voice_aec_guard_update(guard, aec, reference, active, now_ns);
    if (active) {
        le_voice_reference_read(reference, far_end,
                                LE_VOICE_AEC_FRAME_SAMPLES);
        le_voice_aec_process(aec, mic, far_end, clean);
        ++*aec_frames;
    }
}

static unsigned int status_value(const char *path, const char *key)
{
    char line[96];
    size_t klen = strlen(key);
    unsigned int value = 0xFFFFFFFFU;
    FILE *file = fopen(path, "r");

    if (!file)
        return value;
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, klen) == 0 && line[klen] == '=')
            value = (unsigned int)strtoul(line + klen + 1, NULL, 10);
    }
    fclose(file);
    return value;
}

int main(void)
{
    char root[] = "/tmp/libreecho-aec-guard.XXXXXX";
    char sock[108];
    char status[108];
    char tmp[120];
    struct le_voice_reference reference;
    struct le_voice_aec_guard guard;
    struct le_voice_aec aec;
    uint64_t aec_frames = 0;
    uint64_t now = 5000000000ULL;
    size_t before;
    int sender = -1;
    int result = 0;
    int i;

    memset(&reference, 0, sizeof(reference));
    reference.fd = -1;
    memset(&aec, 0, sizeof(aec));
    /* Default path must be readable by SSH users: /run/libreecho is 0700. */
    CHECK(strcmp(LE_VOICE_AEC_GUARD_STATUS_PATH,
                 "/run/libreecho-audio/waked-aec.status") == 0);
    CHECK(mkdtemp(root) != NULL);
    CHECK(snprintf(sock, sizeof(sock), "%s/ref.sock", root) > 0);
    CHECK(snprintf(status, sizeof(status), "%s/aec.status", root) > 0);
    CHECK(le_voice_reference_open(&reference, sock) == 0);
    CHECK(le_voice_aec_init(&aec, LE_VOICE_AEC_FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&guard, status);
    sender = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(sender >= 0);

    /* Idle: stale audio sits in the ring, nothing consumes it. */
    CHECK(send_packet(sender, sock, 0) == 0);
    CHECK(send_packet(sender, sock, 1) == 0);
    CHECK(le_voice_reference_drain(&reference) == 2);
    CHECK(reference.count > 1000);
    frame(&aec, &guard, &reference, 0, now, &aec_frames);
    CHECK(guard.aec_resets == 0);
    CHECK(reference.count > 1000);

    /* Rising edge: ring cleared, AEC filter kept. */
    now += 10000000ULL;
    frame(&aec, &guard, &reference, 1, now, &aec_frames);
    CHECK(guard.aec_resets == 0 && guard.edge_clears == 1);
    CHECK(guard.discontinuity_resets == 0);
    CHECK(reference.count == 0 || reference.underflows >= 1);
    CHECK(reference.count < 200);

    /* Continuous reference: no further resets, ring not cleared. */
    for (i = 2; i < 7; ++i)
        CHECK(send_packet(sender, sock, (uint32_t)i) == 0);
    CHECK(le_voice_reference_drain(&reference) == 5);
    before = reference.count;
    CHECK(before > 1000);
    for (i = 0; i < 20; ++i) {
        now += 10000000ULL;
        frame(&aec, &guard, &reference, 1, now, &aec_frames);
    }
    CHECK(guard.aec_resets == 0);
    CHECK(reference.count == before - 20U * LE_VOICE_AEC_FRAME_SAMPLES);
    CHECK(reference.discontinuities == 0);

    /* Sequence gap: reference drops its ring, AEC is reset. */
    CHECK(send_packet(sender, sock, 9) == 0);
    CHECK(le_voice_reference_drain(&reference) == 1);
    CHECK(reference.discontinuities == 1);
    CHECK(reference.count < 700);
    now += 10000000ULL;
    frame(&aec, &guard, &reference, 1, now, &aec_frames);
    CHECK(guard.aec_resets == 1 && guard.discontinuity_resets == 1);
    CHECK(guard.edge_clears == 1);
    for (i = 0; i < 5; ++i) {
        now += 10000000ULL;
        frame(&aec, &guard, &reference, 1, now, &aec_frames);
    }
    CHECK(guard.aec_resets == 1);

    /* Playback stops, then starts again: second rising edge. */
    now += 500000000ULL;
    frame(&aec, &guard, &reference, 0, now, &aec_frames);
    CHECK(send_packet(sender, sock, 10) == 0);
    CHECK(le_voice_reference_drain(&reference) == 1);
    now += 10000000ULL;
    frame(&aec, &guard, &reference, 1, now, &aec_frames);
    CHECK(guard.aec_resets == 1 && guard.edge_clears == 2);
    CHECK(reference.count < 200);

    /* Status file: counters, rate-limited rewrite, forced rewrite. */
    le_voice_aec_guard_status(&guard, &reference, 1, aec_frames, now, 0);
    CHECK(status_value(status, "aec_resets") == 1);
    CHECK(status_value(status, "ref_edge_clears") == 2);
    CHECK(status_value(status, "aec_discontinuity_resets") == 1);
    CHECK(status_value(status, "ref_discontinuities") == 1);
    CHECK(status_value(status, "ref_packets") == reference.packets);
    CHECK(status_value(status, "ref_underflows") == reference.underflows);
    CHECK(status_value(status, "ref_overruns") == reference.overruns);
    CHECK(status_value(status, "ref_active") == 1);
    CHECK(status_value(status, "aec_frames") == (unsigned int)aec_frames);
    now += 1000000000ULL;
    le_voice_aec_guard_status(&guard, &reference, 0, aec_frames + 5U, now,
                              0);
    CHECK(status_value(status, "aec_frames") == (unsigned int)aec_frames);
    le_voice_aec_guard_status(&guard, &reference, 0, aec_frames + 5U, now,
                              1);
    CHECK(status_value(status, "aec_frames") ==
          (unsigned int)aec_frames + 5U);
    CHECK(status_value(status, "ref_active") == 0);
    now += 10000000000ULL;
    le_voice_aec_guard_status(&guard, &reference, 0, aec_frames + 9U, now,
                              0);
    CHECK(status_value(status, "aec_frames") ==
          (unsigned int)aec_frames + 9U);
    puts("voice_aec_guard: reference placed on rising edge, AEC reset on "
         "sequence gap, status file ok");

    /*
     * Delay tracking.  The echo reaches the mic 100 ms after the sample the
     * cursor starts on, half the filter.  The guard must find the peak there
     * and move the cursor so the echo sits 10 ms into the filter, then
     * leave it alone, and the canceller must still remove the echo.
     */
    {
        struct le_voice_reference ref2;
        struct le_voice_aec_guard guard2;
        struct le_voice_aec aec2;
        char sock2[108];
        char status2[108];
        const int64_t echo_delay = 1600;
        int64_t start;
        uint64_t t = 20000000000ULL;
        uint64_t packet_ns = t;
        uint32_t sequence = 0;
        unsigned int frames;
        unsigned int moves_after_settle = 0;
        double mic_energy = 0.0, clean_energy = 0.0;

        memset(&ref2, 0, sizeof(ref2));
        ref2.fd = -1;
        memset(&aec2, 0, sizeof(aec2));
        CHECK(snprintf(sock2, sizeof(sock2), "%s/ref2.sock", root) > 0);
        CHECK(snprintf(status2, sizeof(status2), "%s/aec2.status", root) > 0);
        CHECK(le_voice_reference_open(&ref2, sock2) == 0);
        CHECK(le_voice_aec_init(&aec2, LE_VOICE_AEC_FRAME_SAMPLES,
                                LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
        le_voice_aec_guard_init(&guard2, status2);
        /* Prime: enough reference for the echo history, then the edge. */
        for (i = 0; i < 4; ++i) {
            CHECK(send_noise_packet(sender, sock2, sequence++, packet_ns) == 0);
            packet_ns += 42666666ULL;
        }
        CHECK(le_voice_reference_drain(&ref2) == 4);
        (void)le_voice_aec_guard_update(&guard2, &aec2, &ref2, 1, t);
        ref2.cursor = (int64_t)ref2.written - 400;
        start = ref2.cursor;
        for (frames = 0; frames < 1200; ++frames) {
            int16_t mic[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
            int64_t k0 = (int64_t)frames * LE_VOICE_AEC_FRAME_SAMPLES;
            unsigned int moves = guard2.delay_moves;
            size_t j;

            /* Keep the reference a little ahead of the cursor. */
            while ((int64_t)ref2.written <
                   start + k0 + 2 * (int64_t)LE_VOICE_AEC_FRAME_SAMPLES) {
                CHECK(send_noise_packet(sender, sock2, sequence++,
                                        packet_ns) == 0);
                packet_ns += 42666666ULL;
                CHECK(le_voice_reference_drain(&ref2) == 1);
            }
            /* The room: what the speaker played echo_delay samples ago. */
            for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                int64_t at = start + k0 + (int64_t)j - echo_delay;

                mic[j] = at < 0 ? 0 : (int16_t)(ref2.ring[(uint64_t)at &
                    (LE_VOICE_REFERENCE_RING_SAMPLES - 1U)] / 2);
            }
            t += 10000000ULL;
            (void)le_voice_aec_guard_update(&guard2, &aec2, &ref2, 1, t);
            le_voice_reference_read(&ref2, far_end,
                                    LE_VOICE_AEC_FRAME_SAMPLES);
            le_voice_aec_process(&aec2, mic, far_end, clean);
            (void)le_voice_aec_guard_track(&guard2, &aec2, &ref2, mic,
                                           far_end, clean,
                                           LE_VOICE_AEC_FRAME_SAMPLES, t);
            if (frames >= 800) {
                if (guard2.delay_moves != moves)
                    ++moves_after_settle;
                for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                    mic_energy += (double)mic[j] * mic[j];
                    clean_energy += (double)clean[j] * clean[j];
                }
            }
        }
        printf("voice_aec_guard: echo at 100 ms found, peak now %.1f ms, "
               "%u move(s), %.1f dB removed after\n",
               guard2.last_peak_sample / 16.0, guard2.delay_moves,
               10.0 * log10(mic_energy / (clean_energy + 1.0)));
        CHECK(guard2.delay_moves >= 1);
        CHECK(guard2.delay_resets >= 1);
        CHECK(moves_after_settle == 0);
        CHECK(guard2.last_peak_sample >=
                  (int)(LE_VOICE_AEC_GUARD_TARGET_SAMPLES -
                        LE_VOICE_AEC_GUARD_EARLY_SAMPLES) &&
              guard2.last_peak_sample <=
                  (int)(LE_VOICE_AEC_GUARD_TARGET_SAMPLES +
                        LE_VOICE_AEC_GUARD_LATE_SAMPLES));
        CHECK(mic_energy > clean_energy * 100.0);
        /* The learned delay is kept for the next playback session. */
        CHECK(ref2.holdback_samples > 400);
        le_voice_aec_guard_status(&guard2, &ref2, 1, frames, t, 1);
        CHECK(status_value(status2, "delay_moves") == guard2.delay_moves);
        CHECK(status_value(status2, "ref_anchors") == 1);
        le_voice_reference_close(&ref2);
        le_voice_aec_destroy(&aec2);
        unlink(status2);
    }

    /*
     * An echo near the end of the tail, under loud room noise: the filter
     * can only model part of it and the noise stays in the output, so ERLE
     * reads low (as on a real Echo: peak at 184.5 ms, 23 dB clear, ERLE
     * 1.2 dB).  The peak stays put, so the guard must still move it in.
     */
    {
        struct le_voice_reference ref4;
        struct le_voice_aec_guard guard4;
        struct le_voice_aec aec4;
        char sock4[108];
        const int64_t echo_delay = 2952;
        int64_t start;
        uint64_t t = 60000000000ULL;
        uint64_t packet_ns = t;
        uint32_t sequence = 0;
        uint32_t room = 0x4e4f4953U;
        unsigned int frames;
        double mic_energy = 0.0, clean_energy = 0.0;
        float first_erle = -1.0f;

        memset(&ref4, 0, sizeof(ref4));
        ref4.fd = -1;
        memset(&aec4, 0, sizeof(aec4));
        CHECK(snprintf(sock4, sizeof(sock4), "%s/ref4.sock", root) > 0);
        CHECK(le_voice_reference_open(&ref4, sock4) == 0);
        CHECK(le_voice_aec_init(&aec4, LE_VOICE_AEC_FRAME_SAMPLES,
                                LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
        le_voice_aec_guard_init(&guard4, "");
        for (frames = 0; frames < 4; ++frames) {
            CHECK(send_noise_packet(sender, sock4, sequence++, packet_ns) == 0);
            packet_ns += 42666666ULL;
        }
        CHECK(le_voice_reference_drain(&ref4) == 4);
        (void)le_voice_aec_guard_update(&guard4, &aec4, &ref4, 1, t);
        ref4.cursor = (int64_t)ref4.written - 400;
        start = ref4.cursor;
        for (frames = 0; frames < 1500; ++frames) {
            int16_t mic[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
            int64_t k0 = (int64_t)frames * LE_VOICE_AEC_FRAME_SAMPLES;
            unsigned int moves = guard4.delay_moves;
            size_t j;

            while ((int64_t)ref4.written <
                   start + k0 + 2 * (int64_t)LE_VOICE_AEC_FRAME_SAMPLES) {
                CHECK(send_noise_packet(sender, sock4, sequence++,
                                        packet_ns) == 0);
                packet_ns += 42666666ULL;
                CHECK(le_voice_reference_drain(&ref4) == 1);
            }
            for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                int64_t at = start + k0 + (int64_t)j - echo_delay;
                int echo = at < 0 ? 0 : ref4.ring[(uint64_t)at &
                    (LE_VOICE_REFERENCE_RING_SAMPLES - 1U)] / 2;

                room = room * 1664525U + 1013904223U;
                mic[j] = (int16_t)(echo + (int)((room >> 16) % 8001) - 4000);
            }
            t += 10000000ULL;
            (void)le_voice_aec_guard_update(&guard4, &aec4, &ref4, 1, t);
            le_voice_reference_read(&ref4, far_end,
                                    LE_VOICE_AEC_FRAME_SAMPLES);
            le_voice_aec_process(&aec4, mic, far_end, clean);
            (void)le_voice_aec_guard_track(&guard4, &aec4, &ref4, mic,
                                           far_end, clean,
                                           LE_VOICE_AEC_FRAME_SAMPLES, t);
            if (first_erle < 0.0f && guard4.delay_checks > 0)
                first_erle = (float)(10.0 * log10(mic_energy /
                                                  (clean_energy + 1.0)));
            if (guard4.delay_moves != moves || guard4.delay_checks == 0) {
                mic_energy = clean_energy = 0.0;
            }
            for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                mic_energy += (double)mic[j] * mic[j];
                clean_energy += (double)clean[j] * clean[j];
            }
        }
        printf("voice_aec_guard: echo at 184.5 ms under noise (ERLE %.1f dB "
               "before the move): %u move(s), peak now %.1f ms (%.0f dB clear)\n",
               first_erle, guard4.delay_moves,
               guard4.last_peak_sample / 16.0,
               10.0 * log10(guard4.last_peak_ratio + 1e-9));
        CHECK(first_erle < 6.0f);
        CHECK(guard4.delay_moves >= 1);
        CHECK(guard4.last_peak_sample >=
                  (int)(LE_VOICE_AEC_GUARD_TARGET_SAMPLES -
                        LE_VOICE_AEC_GUARD_EARLY_SAMPLES) &&
              guard4.last_peak_sample <=
                  (int)(LE_VOICE_AEC_GUARD_TARGET_SAMPLES +
                        LE_VOICE_AEC_GUARD_LATE_SAMPLES));
        le_voice_reference_close(&ref4);
        le_voice_aec_destroy(&aec4);
    }

    /*
     * An echo 24 ms in, just past the tolerance, under room noise: one move
     * to 10 ms, and then it must stay put.  A filter kept across a small move still showed
     * its old peak at the next check, so the cursor used to creep 10 ms a
     * check without end (240 -> 418 ms on a real Echo).
     */
    {
        struct le_voice_reference ref5;
        struct le_voice_aec_guard guard5;
        struct le_voice_aec aec5;
        char sock5[108];
        const int64_t echo_delay = 384;
        int64_t start, holdback_after_first = -1;
        uint64_t t = 80000000000ULL;
        uint64_t packet_ns = t;
        uint32_t sequence = 0;
        unsigned int frames, moves_late = 0;
        uint32_t room = 0x31534d53U;
        double mic_energy = 0.0, clean_energy = 0.0;

        memset(&ref5, 0, sizeof(ref5));
        ref5.fd = -1;
        memset(&aec5, 0, sizeof(aec5));
        CHECK(snprintf(sock5, sizeof(sock5), "%s/ref5.sock", root) > 0);
        CHECK(le_voice_reference_open(&ref5, sock5) == 0);
        CHECK(le_voice_aec_init(&aec5, LE_VOICE_AEC_FRAME_SAMPLES,
                                LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
        le_voice_aec_guard_init(&guard5, "");
        for (frames = 0; frames < 4; ++frames) {
            CHECK(send_noise_packet(sender, sock5, sequence++, packet_ns) == 0);
            packet_ns += 42666666ULL;
        }
        CHECK(le_voice_reference_drain(&ref5) == 4);
        (void)le_voice_aec_guard_update(&guard5, &aec5, &ref5, 1, t);
        ref5.cursor = (int64_t)ref5.written - 400;
        start = ref5.cursor;
        for (frames = 0; frames < 3000; ++frames) {
            int16_t mic[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
            int64_t k0 = (int64_t)frames * LE_VOICE_AEC_FRAME_SAMPLES;
            unsigned int moves = guard5.delay_moves;
            size_t j;

            while ((int64_t)ref5.written <
                   start + k0 + 2 * (int64_t)LE_VOICE_AEC_FRAME_SAMPLES) {
                CHECK(send_noise_packet(sender, sock5, sequence++,
                                        packet_ns) == 0);
                packet_ns += 42666666ULL;
                CHECK(le_voice_reference_drain(&ref5) == 1);
            }
            for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                int64_t at = start + k0 + (int64_t)j - echo_delay;

                int echo = at < 0 ? 0 : ref5.ring[(uint64_t)at &
                    (LE_VOICE_REFERENCE_RING_SAMPLES - 1U)] / 2;

                /* Room noise as loud as the echo slows the filter down,
                 * as music does on the real speaker. */
                room = room * 1664525U + 1013904223U;
                mic[j] = (int16_t)(echo + (int)((room >> 16) % 8001) - 4000);
            }
            t += 10000000ULL;
            (void)le_voice_aec_guard_update(&guard5, &aec5, &ref5, 1, t);
            le_voice_reference_read(&ref5, far_end,
                                    LE_VOICE_AEC_FRAME_SAMPLES);
            le_voice_aec_process(&aec5, mic, far_end, clean);
            (void)le_voice_aec_guard_track(&guard5, &aec5, &ref5, mic,
                                           far_end, clean,
                                           LE_VOICE_AEC_FRAME_SAMPLES, t);
            if (guard5.delay_moves != moves) {
                if (holdback_after_first < 0)
                    holdback_after_first = ref5.holdback_samples;
                else
                    ++moves_late;
            }
            if (frames >= 2000) {
                for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                    mic_energy += (double)mic[j] * mic[j];
                    clean_energy += (double)clean[j] * clean[j];
                }
            }
        }
        printf("voice_aec_guard: echo at 24 ms: %u move(s), holdback %.1f ms "
               "after the first, %.1f ms at the end, peak now %.1f ms, "
               "%.1f dB removed over the last 10 s\n",
               guard5.delay_moves, holdback_after_first / 16.0,
               ref5.holdback_samples / 16.0,
               guard5.last_peak_sample / 16.0,
               10.0 * log10(mic_energy / (clean_energy + 1.0)));
        CHECK(guard5.delay_moves == 1);
        CHECK(moves_late == 0);
        CHECK(ref5.holdback_samples == holdback_after_first);
        CHECK(guard5.last_peak_sample >=
                  (int)(LE_VOICE_AEC_GUARD_TARGET_SAMPLES -
                        LE_VOICE_AEC_GUARD_EARLY_SAMPLES) &&
              guard5.last_peak_sample <=
                  (int)(LE_VOICE_AEC_GUARD_TARGET_SAMPLES +
                        LE_VOICE_AEC_GUARD_LATE_SAMPLES));
        le_voice_reference_close(&ref5);
        le_voice_aec_destroy(&aec5);
    }

    /*
     * No echo at all (music the mics do not pick up, only room noise): a
     * filter fitted to noise has a biggest tap by chance, but it removes
     * nothing, so the cursor must stay where it is.
     */
    {
        struct le_voice_reference ref3;
        struct le_voice_aec_guard guard3;
        struct le_voice_aec aec3;
        char sock3[108];
        uint64_t t = 40000000000ULL;
        uint64_t packet_ns = t;
        uint32_t sequence = 0;
        uint32_t room = 0x524f4f4dU;
        unsigned int frames;

        memset(&ref3, 0, sizeof(ref3));
        ref3.fd = -1;
        memset(&aec3, 0, sizeof(aec3));
        CHECK(snprintf(sock3, sizeof(sock3), "%s/ref3.sock", root) > 0);
        CHECK(le_voice_reference_open(&ref3, sock3) == 0);
        CHECK(le_voice_aec_init(&aec3, LE_VOICE_AEC_FRAME_SAMPLES,
                                LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
        le_voice_aec_guard_init(&guard3, "");
        for (frames = 0; frames < 800; ++frames) {
            int16_t mic[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t far_end[LE_VOICE_AEC_FRAME_SAMPLES];
            int16_t clean[LE_VOICE_AEC_FRAME_SAMPLES];
            size_t j;

            while (ref3.written < (uint64_t)(frames + 4) *
                                      LE_VOICE_AEC_FRAME_SAMPLES) {
                CHECK(send_noise_packet(sender, sock3, sequence++,
                                        packet_ns) == 0);
                packet_ns += 42666666ULL;
                CHECK(le_voice_reference_drain(&ref3) == 1);
            }
            for (j = 0; j < LE_VOICE_AEC_FRAME_SAMPLES; ++j) {
                room = room * 1664525U + 1013904223U;
                mic[j] = (int16_t)(((room >> 16) & 0x1ffU) - 256);
            }
            t += 10000000ULL;
            (void)le_voice_aec_guard_update(&guard3, &aec3, &ref3, 1, t);
            le_voice_reference_read(&ref3, far_end,
                                    LE_VOICE_AEC_FRAME_SAMPLES);
            le_voice_aec_process(&aec3, mic, far_end, clean);
            (void)le_voice_aec_guard_track(&guard3, &aec3, &ref3, mic,
                                           far_end, clean,
                                           LE_VOICE_AEC_FRAME_SAMPLES, t);
        }
        CHECK(guard3.delay_checks >= 5);
        CHECK(guard3.delay_moves == 0);
        CHECK(ref3.shifts == 0);
        puts("voice_aec_guard: no echo, no delay moves");
        le_voice_reference_close(&ref3);
        le_voice_aec_destroy(&aec3);
    }

out:
    if (sender >= 0)
        close(sender);
    le_voice_reference_close(&reference);
    le_voice_aec_destroy(&aec);
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", status) > 0)
        unlink(tmp);
    unlink(status);
    rmdir(root);
    return result;
}
