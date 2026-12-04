#ifndef LIBREECHO_VOICE_REFERENCE_H
#define LIBREECHO_VOICE_REFERENCE_H

#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_REFERENCE_MAGIC 0x5241454cU
#define LE_VOICE_REFERENCE_VERSION 1U
#define LE_VOICE_REFERENCE_INPUT_RATE 48000U
#define LE_VOICE_REFERENCE_OUTPUT_RATE 16000U
#define LE_VOICE_REFERENCE_MAX_PACKET_FRAMES 2048U
/* One second at 16 kHz: room for the speaker-to-microphone delay (~0.1 s)
 * plus a late packet, with the read position held behind the newest sample.
 * A power of two, so absolute sample numbers index it with a mask. */
#define LE_VOICE_REFERENCE_RING_SAMPLES 16384U
/* Where a playback session starts reading before the delay is known: this
 * many ms of reference behind what the engine has published by now.  Kept
 * short of the real delay on purpose: a reference that leads the echo can
 * still be cancelled, one that trails it cannot.  A real Echo playing music
 * with 60 ms here showed the echo 184.5 ms into the filter (so ~235 ms in
 * all) and ran out of reference in most frames, so 200 ms puts the echo
 * ~45 ms in, inside the tail with room either way, and the delay tracker
 * (voice_aec_guard.h) takes it the rest of the way. */
#define LE_VOICE_REFERENCE_DEFAULT_HOLDBACK_MS 200U

struct le_voice_reference_header {
    uint32_t magic;
    uint16_t version;
    uint16_t header_bytes;
    uint32_t sequence;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t frames;
    uint32_t activity_mask;
    uint64_t render_sample;
    uint64_t monotonic_ns;
};

/*
 * The playback reference for the echo canceller.
 *
 * Samples are kept by absolute number (written counts every 16 kHz sample
 * since open), and the canceller reads them at a cursor that advances one
 * microphone frame at a time.  The cursor is not tied to what has arrived:
 * a late packet gives zeros for the samples it has not delivered yet but does
 * not shift the alignment, and le_voice_reference_shift moves it on purpose
 * when the canceller's filter shows the echo arriving earlier or later than
 * it should (see voice_aec_guard.c).
 *
 * head and count keep their old meaning (oldest unread sample and how many
 * are unread) for callers that only read in order.
 */
struct le_voice_reference {
    int fd;
    void *resampler;
    char socket_path[108];
    int16_t ring[LE_VOICE_REFERENCE_RING_SAMPLES];
    size_t head;
    size_t count;
    uint32_t expected_sequence;
    uint64_t last_packet_ns;
    unsigned int activity_mask;
    unsigned int packets;
    unsigned int malformed_packets;
    unsigned int discontinuities;
    unsigned int underflows;
    unsigned int overruns;
    int have_sequence;
    /* Absolute sample numbers: next to be written, next to be read. */
    uint64_t written;
    int64_t cursor;
    /* Sample number that the newest packet ended on, and its send time. */
    uint64_t anchor_sample;
    uint64_t anchor_ns;
    /* How far behind the engine's publish clock the cursor is placed at a
     * session start, in samples; learned from the canceller's filter. */
    int64_t holdback_samples;
    unsigned int anchors;
    unsigned int shifts;
};

int le_voice_reference_open(struct le_voice_reference *reference,
                            const char *socket_path);
int le_voice_reference_fd(const struct le_voice_reference *reference);
int le_voice_reference_drain(struct le_voice_reference *reference);
/* Reads samples at the cursor and advances it by exactly that many. */
void le_voice_reference_read(struct le_voice_reference *reference,
                             int16_t *output,
                             size_t samples);
int le_voice_reference_active(const struct le_voice_reference *reference,
                              uint64_t now_ns,
                              uint64_t timeout_ns);
/* Drops buffered samples and resampler history (not the counters): the
 * cursor moves to the newest sample. */
void le_voice_reference_clear(struct le_voice_reference *reference);
/*
 * Place the cursor for a microphone frame captured at frame_ns: the sample
 * the engine published holdback_samples before then, by the newest packet's
 * timestamp.  The cursor never lands past the newest sample here, so a bad
 * clock reading cannot leave it waiting for audio that is not coming.
 */
void le_voice_reference_anchor(struct le_voice_reference *reference,
                               uint64_t frame_ns);
/* Move the cursor by delta samples (positive: read newer audio, the echo
 * appears sooner in the filter) and remember the new holdback. */
void le_voice_reference_shift(struct le_voice_reference *reference,
                              int64_t delta);
void le_voice_reference_close(struct le_voice_reference *reference);

#endif
