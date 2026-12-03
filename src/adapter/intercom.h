#ifndef LE_INTERCOM_H
#define LE_INTERCOM_H

/* Echo intercom: a live two-way call between two LibreEcho devices.
 *
 * Home Assistant sets a call up (the ha-libreecho integration's
 * "call the kitchen"): it calls the ESPHome action intercom_start on both
 * Echos with the other one's address, a random 32-hex-digit session token
 * and the role. From then on the audio goes straight between the two Echos
 * over UDP; Home Assistant is not in the audio path.
 *
 * Audio is the same echo-cancelled 16 kHz mono speech the satellite sends to
 * Home Assistant, in 20 ms frames of 320 S16 samples, one frame per packet
 * (about 260 kbit/s each way, fine on a home LAN). The receiver plays the
 * peer's frames through the normal playback bus, which is also the echo
 * canceller's reference, so each Echo cancels the other side's voice out of
 * its own microphones.
 *
 * Packet (little endian):
 *   0  "LEIC"            magic
 *   4  u8  version (1)
 *   5  u8  kind          1 audio, 2 bye
 *   6  u16 sequence      audio frame number, wraps
 *   8  16 bytes token    the session token both sides were given
 *   24 320 x s16         audio (kind 1 only)
 *
 * Security follows the wake arbiter's LAN-trust model: Echos on the home
 * network trust each other. Packets are accepted only from the peer's
 * address with the session's token, so a stray or stale packet is dropped.
 *
 * Fixed-size state only; no allocation, no threads. The caller owns the
 * clock (monotonic milliseconds) and polls the socket. */

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

#define LE_INTERCOM_PORT 6055
#define LE_INTERCOM_FRAME 320U                 /* 20 ms at 16 kHz */
#define LE_INTERCOM_TOKEN_BYTES 16U
#define LE_INTERCOM_HEADER 24U
#define LE_INTERCOM_PACKET (LE_INTERCOM_HEADER + 2U * LE_INTERCOM_FRAME)
/* Received audio waits this long before it plays, to ride out Wi-Fi jitter. */
#define LE_INTERCOM_PREBUFFER_FRAMES 3U        /* 60 ms */
#define LE_INTERCOM_JITTER_FRAMES 16U          /* 320 ms ring */
/* Ends: no packet from the peer, nobody talking on either side, hard cap. */
#define LE_INTERCOM_PEER_LOST_MS 5000U
#define LE_INTERCOM_SILENCE_MS 60000U
#define LE_INTERCOM_MAX_MS (15U * 60U * 1000U)
/* A frame counts as someone talking above this RMS (about -40 dBFS). */
#define LE_INTERCOM_VOICE_RMS 330

enum le_intercom_state {
    LE_INTERCOM_IDLE = 0,
    LE_INTERCOM_ACTIVE = 1,
};

enum le_intercom_end {
    LE_INTERCOM_RUNNING = 0,
    LE_INTERCOM_END_PEER_LOST,
    LE_INTERCOM_END_SILENCE,
    LE_INTERCOM_END_TOO_LONG,
    LE_INTERCOM_END_PEER_HUNG_UP,
};

struct le_intercom {
    int fd;
    enum le_intercom_state state;
    int caller;
    struct sockaddr_in peer;
    uint8_t token[LE_INTERCOM_TOKEN_BYTES];
    uint16_t send_seq;
    uint64_t started_ms, last_rx_ms, last_voice_ms;
    int peer_hung_up;
    /* Jitter ring indexed by sequence number. */
    int16_t ring[LE_INTERCOM_JITTER_FRAMES][LE_INTERCOM_FRAME];
    uint8_t have[LE_INTERCOM_JITTER_FRAMES];
    uint16_t play_seq;
    int playing;     /* 0 until the prebuffer filled */
    int seq_known;
    unsigned frames_received, frames_late, frames_missing;
};

/* Parse 32 hex digits into a token. Returns 0 on success. */
int le_intercom_parse_token(const char *hex, uint8_t token[LE_INTERCOM_TOKEN_BYTES]);

/* Whether a call may go to this dotted IPv4 address: only a private, link-local
 * or loopback unicast address, so a call can never carry room audio off the
 * local network. Returns 1 when allowed. */
int le_intercom_peer_allowed(const char *peer_ip);

void le_intercom_init(struct le_intercom *ic);

/* Open the UDP socket on local_port (LE_INTERCOM_PORT normally; tests use
 * others) and start a call with peer_ip:peer_port. Returns 0 on success. */
int le_intercom_start(struct le_intercom *ic, const char *peer_ip,
                      unsigned peer_port, unsigned local_port,
                      const char *token_hex, int caller, uint64_t now_ms);

/* Send one 20 ms frame of local speech. Counts it toward "someone is
 * talking" when it is loud enough. Returns 0, or -1 when not active. */
int le_intercom_send(struct le_intercom *ic, const int16_t *frame,
                     uint64_t now_ms);

/* Read every waiting packet (nonblocking). Returns how many audio frames
 * were accepted. */
int le_intercom_receive(struct le_intercom *ic, uint64_t now_ms);

/* The next 20 ms of the peer's audio to play: 1 with audio (a missing frame
 * is filled with silence), 0 while still prebuffering. */
int le_intercom_pull(struct le_intercom *ic, int16_t *frame);

/* Whether the call should end now, and why. */
enum le_intercom_end le_intercom_check(const struct le_intercom *ic,
                                       uint64_t now_ms);

/* Hang up: tell the peer (when send_bye) and close the socket. */
void le_intercom_stop(struct le_intercom *ic, int send_bye);

const char *le_intercom_end_name(enum le_intercom_end end);

/* Call tones, 16 kHz mono like the call audio, so they go out the same path.
 * Both Echos always play them, whatever the voice sound settings say: a
 * drop-in call must never open a microphone without a sound in the room.
 *   LE_INTERCOM_TONE_START  two rising notes: a call just connected
 *   LE_INTERCOM_TONE_END    two falling notes: the call ended */
enum le_intercom_tone {
    LE_INTERCOM_TONE_START = 0,
    LE_INTERCOM_TONE_END = 1,
};
#define LE_INTERCOM_TONE_MAX 8000U             /* 500 ms */

/* Render a tone into out (at most max samples). Returns the sample count. */
size_t le_intercom_tone(enum le_intercom_tone tone, int16_t *out, size_t max);

#endif
