/* Write each voice earcon (src/adapter/earcon.h) as a WAV file, to listen to
 * them without a device:  cc -O2 -o render-earcons tools/render_earcons.c -lm
 *                         ./render-earcons <output-directory>             */
#include "../src/adapter/earcon.h"

#include <stdio.h>

static void put32(FILE *f, uint32_t v) { fputc(v & 255, f); fputc(v >> 8 & 255, f); fputc(v >> 16 & 255, f); fputc(v >> 24, f); }
static void put16(FILE *f, unsigned v) { fputc(v & 255, f); fputc(v >> 8 & 255, f); }

int main(int argc, char **argv)
{
    static int16_t pcm[LE_EARCON_MAX_FRAMES];
    int id;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <output-directory>\n", argv[0]);
        return 2;
    }
    for (id = 0; id < LE_EARCON_COUNT; ++id) {
        char path[4096];
        size_t frames = le_earcon_render(id, pcm, LE_EARCON_MAX_FRAMES), i;
        FILE *f;

        snprintf(path, sizeof path, "%s/%s.wav", argv[1], le_earcons[id].name);
        f = fopen(path, "wb");
        if (!f || !frames) {
            perror(path);
            return 1;
        }
        fwrite("RIFF", 1, 4, f); put32(f, 36 + (uint32_t)frames * 2);
        fwrite("WAVEfmt ", 1, 8, f); put32(f, 16); put16(f, 1); put16(f, 1);
        put32(f, LE_EARCON_RATE); put32(f, LE_EARCON_RATE * 2); put16(f, 2); put16(f, 16);
        fwrite("data", 1, 4, f); put32(f, (uint32_t)frames * 2);
        for (i = 0; i < frames; ++i)
            put16(f, (uint16_t)pcm[i]);
        fclose(f);
        printf("%s %zu frames\n", path, frames);
    }
    return 0;
}
