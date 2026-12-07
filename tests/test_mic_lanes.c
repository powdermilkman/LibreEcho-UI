/* Per-microphone lanes stage (mic_lanes.h) without AEC3: the lanes are
 * beamformed toward a source, the beam report names the beams for micd, and
 * a wake lock holds the selected beam. */
#include "mic_lanes.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mic_array_geometry.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static struct le_mic_lanes lanes;

int main(void)
{
    int16_t input[LE_MIC_LANES_FRAME * 4], output[LE_MIC_LANES_FRAME];
    char report[1024];
    unsigned int frame, i, k, reports = 0;
    double phase = 0.0, energy = 0.0;

    CHECK(le_mic_lanes_init(&lanes, 1U, 4) < 0);
    CHECK(le_mic_lanes_init(&lanes, 0x1bU, 4) == 0);
    CHECK(lanes.count == 4);
    CHECK(lanes.lane[0] == 0 && lanes.lane[1] == 1 && lanes.lane[2] == 3 &&
          lanes.lane[3] == 4);
    CHECK(lanes.aec3 == NULL);
    /* The same 500 Hz tone on every lane: a source straight above. */
    for (frame = 0; frame < 200; ++frame) {
        for (i = 0; i < LE_MIC_LANES_FRAME; ++i) {
            int16_t v = (int16_t)(8000.0 * sin(phase));

            phase += 2.0 * 3.14159265358979 * 500.0 / 16000.0;
            for (k = 0; k < lanes.count; ++k)
                input[i * lanes.count + k] = v;
        }
        reports += (unsigned int)le_mic_lanes_process(
            &lanes, input, NULL, 0, 1000U + frame * 10U, output);
        if (frame >= 100)
            for (i = 0; i < LE_MIC_LANES_FRAME; ++i)
                energy += (double)output[i] * output[i];
    }
    /* 200 frames are 250 hops of 8 ms: a report every 12 hops. */
    CHECK(reports >= 19 && reports <= 21);
    CHECK(energy / (100.0 * LE_MIC_LANES_FRAME) > 1e6);
    CHECK(le_mic_lanes_report(&lanes, report, sizeof(report)) > 0);
    CHECK(strstr(report, "\"selected_deg\":") != NULL);
    CHECK(strstr(report, "\"locked\":false") != NULL);
    CHECK(strstr(report, "\"power\":[") != NULL);
    CHECK(strstr(report, "\"floor\":[") != NULL);
    le_mic_lanes_lock(&lanes, 5000U);
    for (frame = 0; frame < 10; ++frame)
        (void)le_mic_lanes_process(&lanes, input, NULL, 1, 3000U, output);
    CHECK(le_mic_lanes_report(&lanes, report, sizeof(report)) > 0);
    CHECK(strstr(report, "\"locked\":true") != NULL);
    CHECK(strstr(report, "\"hold\":true") != NULL);
    for (frame = 0; frame < 10; ++frame)
        (void)le_mic_lanes_process(&lanes, input, NULL, 0, 6000U, output);
    CHECK(le_mic_lanes_report(&lanes, report, sizeof(report)) > 0);
    CHECK(strstr(report, "\"locked\":false") != NULL);
    le_mic_lanes_close(&lanes);
    puts("mic lanes: lanes are beamformed, reported for micd and held after a wake");
    return 0;
}
