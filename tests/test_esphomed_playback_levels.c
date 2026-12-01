/* Speech level tap for the ring.
 *
 * The playback slot writes a reply about 200 ms ahead of real time, so the
 * loudness it measures has to be held back until that audio reaches the
 * speaker. Play one second each of silence, a loud tone and the same tone
 * 20 dB quieter at esphomed's loop cadence, and require every level released
 * by esp_playback_level() to match the part of the reply that is playing at
 * that moment: zero in silence, near full scale for the loud part, and low but
 * not zero for the quiet part (levels are relative to the voice's own peak). */
#include "../src/adapter/esphome_playback.c"
#include <assert.h>
#include <sys/stat.h>

static struct esp_playback p;

static void put32(unsigned char *b, uint32_t n)
{
    for (unsigned i = 0; i < 4; i++)
        b[i] = (unsigned char)(n >> (i * 8));
}

static size_t make_wav(unsigned char *b, unsigned rate)
{
    size_t frames = (size_t)rate * 3, n = 44 + frames * 2;

    memset(b, 0, n);
    memcpy(b, "RIFF", 4); put32(b + 4, (uint32_t)(n - 8));
    memcpy(b + 8, "WAVEfmt ", 8); put32(b + 16, 16); b[20] = 1; b[22] = 1;
    put32(b + 24, rate); put32(b + 28, rate * 2); b[32] = 2; b[34] = 16;
    memcpy(b + 36, "data", 4); put32(b + 40, (uint32_t)(frames * 2));
    for (size_t i = 0; i < frames; i++) {
        /* A 200 Hz square wave: its RMS is its amplitude. */
        int amplitude = i < rate ? 0 : i < 2 * (size_t)rate ? 12000 : 1200;
        short v = (short)((i * 400 / rate) % 2 ? amplitude : -amplitude);
        b[44 + 2 * i] = (unsigned char)v; b[45 + 2 * i] = (unsigned char)((unsigned short)v >> 8);
    }
    return n;
}

static void run(unsigned rate, unsigned tick_ms)
{
    char dir[] = "/tmp/esp-levels-XXXXXX", fifo[64];
    static unsigned char wav[44 + 48000 * 2 * 3], sink[1 << 16];
    static const char head[] = "HTTP/1.1 200 OK\r\n\r\n";
    size_t n = make_wav(wav, rate), sent = 0;
    uint64_t now = 1000;
    unsigned level = 0, silent = 0, loud = 0, quiet = 0, total = 0;
    int reader, rc = 0, ticks = 0, f[2];

    assert(mkdtemp(dir));
    snprintf(fifo, sizeof fifo, "%s/bus", dir);
    assert(mkfifo(fifo, 0600) == 0);
    reader = open(fifo, O_RDONLY | O_NONBLOCK);
    assert(reader >= 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, f) == 0);
    assert(send(f[1], head, sizeof head - 1, MSG_NOSIGNAL) == (ssize_t)(sizeof head - 1));
    esp_playback_init(&p);
    assert(!esp_playback_level(&p, now, &level));   /* nothing before playback */
    p.fd = f[0]; p.state = 5; p.expected = SIZE_MAX; p.buffering = 1;
    p.deadline = now + TOTAL_MS; p.idle_deadline = now + IDLE_MS;
    snprintf(p.bus, sizeof p.bus, "%s", fifo);

    while (!rc && ticks < 10000) {
        while (sent < n) {
            ssize_t w = send(f[1], wav + sent, n - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (w <= 0)
                break;
            sent += (size_t)w;
        }
        if (sent == n && f[1] >= 0) {
            close(f[1]);
            f[1] = -1;
        }
        while (read(reader, sink, sizeof sink) > 0) {}
        rc = esp_playback_tick(&p, now);
        if (!rc && esp_playback_level(&p, now, &level)) {
            /* Position in the reply that is at the speaker now. Nothing but
               reply audio was written, so frames and audio are the same clock. */
            uint64_t at = now - p.origin - ESP_PLAY_LEVEL_DELAY_MS;

            assert(p.frames == p.audio_frames && !p.underruns);
            assert(level <= 255 && p.lv_n <= ESP_PLAY_LEVELS);
            total++;
            if (at >= 100 && at <= 900) { assert(level == 0); silent++; }
            if (at >= 1150 && at <= 1900) { assert(level >= 230); loud++; }
            if (at >= 2150 && at <= 2850) { assert(level >= 5 && level <= 80); quiet++; }
        }
        now += tick_ms; ticks++;
    }
    while (read(reader, sink, sizeof sink) > 0) {}
    assert(rc == 1);
    /* A level at least every other tick through each second of the reply. */
    assert(silent >= 800 / tick_ms / 2 && loud >= 750 / tick_ms / 2 && quiet >= 700 / tick_ms / 2);
    printf("levels rate=%u tick=%ums: %u levels (silent %u, loud %u, quiet %u): OK\n",
           rate, tick_ms, total, silent, loud, quiet);
    if (f[1] >= 0)
        close(f[1]);
    esp_playback_close(&p);
    close(reader); unlink(fifo); rmdir(dir);
}

int main(void)
{
    run(22050, 20);
    run(48000, 20);
    run(16000, 30);
    return 0;
}
