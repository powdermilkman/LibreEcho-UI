#ifndef LE_KNOCK_DETECTOR_H
#define LE_KNOCK_DETECTOR_H

#include <stddef.h>
#include <stdint.h>

/*
 * Knock detector for the waked mono stream (16 kHz, S16_LE, 10 ms frames).
 *
 * Off by default; while off, process() does nothing and costs nothing. While
 * on, every frame pays one energy pass, and only frames that pass the onset
 * test pay for the spectral check.
 *
 * A knock -- a knuckle on the table the Echo stands on, or a tap on its top --
 * reaches the microphones mostly through the body of the device, so it is:
 *   - a sudden jump in energy well above a slowly tracked noise floor,
 *   - impulsive (peak / rms above a crest floor),
 *   - low: most of its energy sits under ~600 Hz, measured as the power in
 *     four low Goertzel bands over four high ones. A clap is broadband and
 *     speech and music carry far more above 1 kHz, so this is what tells a
 *     knock from the clap detector's events,
 *   - and short: the energy falls back by a clear margin within a few frames.
 *
 * Knocks are counted in a sequence. Each knock must follow the previous one by
 * LE_KNOCK_GAP_MIN_MS..LE_KNOCK_GAP_MAX_MS; once no knock arrives within the
 * maximum gap the sequence ends and, when it held two or more knocks, one
 * event is reported with the count (capped at LE_KNOCK_MAX_COUNT). A single
 * knock is never reported: a dropped object, a door or a footstep is one
 * thump, and two evenly spaced ones are far rarer.
 *
 * Every threshold is in the tuning struct so they can be set on a real device
 * without a rebuild; le_knock_detector_init() loads the defaults below. They
 * are bench guesses until measured on hardware.
 */

#define LE_KNOCK_RATE 16000U
#define LE_KNOCK_FRAME_SAMPLES 160U
#define LE_KNOCK_LOW_BANDS 4U
#define LE_KNOCK_HIGH_BANDS 4U
#define LE_KNOCK_MAX_COUNT 3U

struct le_knock_tuning {
    float onset_ratio;      /* frame energy over noise floor */
    float min_energy;       /* absolute frame energy floor (mean square) */
    float crest_min;        /* peak / rms of the onset frame */
    float low_ratio_min;    /* low band power over high band power */
    float decay_ratio;      /* energy must fall to this share of the peak */
    unsigned int watch_frames;   /* frames allowed for that fall */
    unsigned int gap_min_ms;     /* shortest gap between knocks */
    unsigned int gap_max_ms;     /* longest gap; also ends a sequence */
};

struct le_knock_event {
    uint64_t detection_sample;  /* first knock of the sequence */
    unsigned int knocks;        /* 2 or 3 (3 means three or more) */
};

struct le_knock_detector {
    int enabled;
    struct le_knock_tuning tuning;
    uint64_t frames;
    float noise_energy;
    int watching;
    float watch_peak_energy;
    uint64_t watch_peak_frame;
    uint64_t watch_start_frame;
    unsigned int count;
    uint64_t first_frame;
    uint64_t last_frame;
    uint64_t accepted_count;
};

void le_knock_tuning_defaults(struct le_knock_tuning *tuning);

/* Off, with default tuning. */
void le_knock_detector_init(struct le_knock_detector *detector);

/*
 * Turn detection on or off. Either way any knock or sequence in progress is
 * dropped, so a toggle never reports an old knock. Tuning is kept.
 */
void le_knock_detector_set_enabled(struct le_knock_detector *detector,
                                   int enabled);

/*
 * Replace the tuning after checking every value is in range. Returns 0, or -1
 * and leaves the tuning alone when a value is out of range.
 */
int le_knock_detector_set_tuning(struct le_knock_detector *detector,
                                 const struct le_knock_tuning *tuning);

/*
 * Screen one 10 ms frame of LE_KNOCK_FRAME_SAMPLES samples. Returns 1 and
 * fills event when a knock sequence ends with this frame, 0 otherwise.
 */
int le_knock_detector_process(struct le_knock_detector *detector,
                              const int16_t *samples,
                              struct le_knock_event *event);

#endif /* LE_KNOCK_DETECTOR_H */
