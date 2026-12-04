#ifndef LIBREECHO_VOICE_CLIP_STORE_H
#define LIBREECHO_VOICE_CLIP_STORE_H

/*
 * Owner-enabled, bounded store for short voice audio clips kept to train the
 * wake word: near misses ("near"), real wakes ("wake"), and clips the owner
 * has labelled as the wake word ("pos") or not the wake word ("neg").
 *
 * Clips are 16 kHz mono S16_LE WAV files, written under one directory with
 * mode 0600 through a temporary name and rename, so a reader never sees a
 * partial file. Nothing is kept unless the owner has switched capture on: the
 * settings file is absent by default and a missing or unreadable settings
 * file means capture is off.
 *
 * File names are "<kind>-<10-digit unix seconds>-<4-digit sequence>.wav". A
 * fixed-width name sorts chronologically, so the oldest clip is the smallest
 * name and eviction needs no timestamps. Labelling renames a clip to the
 * "pos" or "neg" kind with the same time and sequence. When the store is full,
 * unlabelled clips go first, oldest first; labelled clips are removed only
 * when nothing unlabelled is left.
 *
 * The directory defaults to the device path below. The environment
 * variable LIBREECHO_VOICE_CLIP_DIR overrides it; that is the test hook used
 * to exercise the store against /tmp on a device without a /data write.
 */

#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_CLIP_DEFAULT_DIR "/data/libreecho/voice-clips"
#define LE_VOICE_CLIP_ENV "LIBREECHO_VOICE_CLIP_DIR"
#define LE_VOICE_CLIP_SAMPLE_RATE 16000U
/* Hard per-clip ceiling: 32768 samples is 64 KiB of PCM, which with the WAV
 * header still fits the 128 KiB API response body. */
#define LE_VOICE_CLIP_MAX_SAMPLES 32768U
/* About 250 wake-length clips: enough positives and negatives for a
 * training run, small next to /data. */
#define LE_VOICE_CLIP_MAX_COUNT 256U
#define LE_VOICE_CLIP_MAX_BYTES (16U * 1024U * 1024U)
#define LE_VOICE_CLIP_ID_MAX 40U
#define LE_VOICE_CLIP_KIND_MAX 8U

struct le_voice_clip_settings {
    int near_miss_enabled;
    int wake_enabled;
};

/* Clip kinds. Unlabelled clips are "near" and "wake"; labels are "pos" and
 * "neg". */
#define LE_VOICE_CLIP_KIND_NEAR "near"
#define LE_VOICE_CLIP_KIND_WAKE "wake"
#define LE_VOICE_CLIP_KIND_POSITIVE "pos"
#define LE_VOICE_CLIP_KIND_NEGATIVE "neg"

struct le_voice_clip_entry {
    char id[LE_VOICE_CLIP_ID_MAX];
    char kind[LE_VOICE_CLIP_KIND_MAX];
    long long created;      /* unix seconds from the file name */
    unsigned long sequence; /* per-second sequence from the file name */
    unsigned long bytes;    /* total file size, WAV header included */
};

/* Upper bound on clips a single list or clear pass will examine. The writer
 * keeps the store at LE_VOICE_CLIP_MAX_COUNT, so this is only a guard against
 * stray files in the directory. */
#define LE_VOICE_CLIP_LIST_MAX 512U

/* Directory in use: LIBREECHO_VOICE_CLIP_DIR when set and non-empty, otherwise
 * the device default. Never NULL. */
const char *le_voice_clip_directory(void);

/* Settings. Load returns 0 on success, or on absence/corruption with the safe
 * defaults (capture off). Save writes atomically at mode 0600 and returns 0
 * on success, -1 on failure. */
int le_voice_clip_settings_load(const char *directory,
                                struct le_voice_clip_settings *settings);
int le_voice_clip_settings_save(const char *directory,
                                const struct le_voice_clip_settings *settings);

/* Validate a clip id: 1..LE_VOICE_CLIP_ID_MAX-1 bytes of [a-z0-9-], starting
 * with a letter, in the canonical "<kind>-<seconds>-<seq>" shape. */
int le_voice_clip_id_valid(const char *id);

/* Store one clip, evicting the oldest clips of any kind as needed so that the
 * store stays within LE_VOICE_CLIP_MAX_COUNT and LE_VOICE_CLIP_MAX_BYTES.
 * Returns 1 when stored, -1 on a bad argument, an oversize clip or I/O error.
 * Sample count is clamped to LE_VOICE_CLIP_MAX_SAMPLES by the caller's
 * choice; anything above it is rejected rather than truncated. */
int le_voice_clip_write(const char *directory, const char *kind,
                        const int16_t *samples, size_t count, long long now);
/* As le_voice_clip_write, and copies the new clip's id to stored_id when it
 * is non-NULL and large enough. */
int le_voice_clip_write_id(const char *directory, const char *kind,
                           const int16_t *samples, size_t count, long long now,
                           char *stored_id, size_t stored_id_size);

/* List up to `capacity` clips, oldest first. Returns the number written, or
 * -1 on error. A missing directory lists as empty. */
int le_voice_clip_list(const char *directory, struct le_voice_clip_entry *entries,
                       unsigned capacity, unsigned *total_bytes);

/* Resolve an id to its full path in `path`. Returns 0, or -1 for an invalid id
 * or a missing file. */
int le_voice_clip_path(const char *directory, const char *id,
                       char *path, size_t size);

/* 1 when the kind is an owner label ("pos" or "neg"). */
int le_voice_clip_kind_labelled(const char *kind);

/* Label one clip by renaming it to the "pos" or "neg" kind, keeping its time
 * and sequence; the new id is written to new_id. Relabelling is allowed and
 * labelling with the clip's current kind is a no-op. Returns 1 when done, 0
 * when the clip is absent, -1 on a bad id or label, or an I/O error. */
int le_voice_clip_label(const char *directory, const char *id,
                        const char *label, char *new_id, size_t new_id_size);

/* Delete one clip. 1 when removed, 0 when absent, -1 on error or bad id. */
int le_voice_clip_delete(const char *directory, const char *id);

/* Delete every clip. Returns the number removed, or -1 on error. */
int le_voice_clip_clear(const char *directory);

/*
 * Upload to an owner-chosen server. Off until the owner saves a URL. Each new
 * clip, each relabelled clip and an explicit "send all" are POSTed one at a
 * time as a raw audio/wav body, with X-LibreEcho-Clip (the id),
 * X-LibreEcho-Kind, X-LibreEcho-Device, and the X-Original-Name,
 * X-Source-Device, X-Event-Type and X-Audio-Format headers a microWakeWord
 * trainer such as Tater's reads. A URL with no path is a trainer: the clip
 * goes to /api/upload_captured_audio_raw on it. curl runs in a detached
 * process, so the caller never waits on the network. The token is kept in a separate mode 0600 file in curl
 * config syntax and passed with --config, so it never appears in argv and is
 * never reported back by the API. Results land in an "upload-status" file.
 *
 * LIBREECHO_VOICE_CLIP_CURL overrides the curl binary (/usr/bin/curl) and
 * LIBREECHO_VOICE_CLIP_CA the CA bundle used for https.
 */
#define LE_VOICE_CLIP_UPLOAD_URL_MAX 256U
#define LE_VOICE_CLIP_UPLOAD_TOKEN_MAX 128U
#define LE_VOICE_CLIP_DEVICE_MAX 33U

struct le_voice_clip_upload {
    char url[LE_VOICE_CLIP_UPLOAD_URL_MAX]; /* empty: uploads are off */
    char device[LE_VOICE_CLIP_DEVICE_MAX];  /* empty: the hostname */
    int delete_after;                       /* delete a clip once sent */
    int token_set;                          /* reported only, never the token */
};

struct le_voice_clip_upload_status {
    long long last_success; /* unix seconds of the last clip accepted, 0 = never */
    long long last_attempt; /* unix seconds the last batch finished, 0 = never */
    int last_error;         /* curl exit code of the last failure in that batch, 0 = none */
    unsigned sent;          /* clips accepted in the last batch */
    unsigned failed;        /* clips refused or unreachable in the last batch */
    unsigned pending;       /* clips queued until the server takes them */
};

/* http:// or https:// with a host, printable ASCII without spaces or quotes. */
int le_voice_clip_upload_url_valid(const char *url);
/* 1..127 bytes of [A-Za-z0-9._~+/=-]. */
int le_voice_clip_upload_token_valid(const char *token);
/* 1..32 bytes of [A-Za-z0-9._-]. */
int le_voice_clip_upload_device_valid(const char *device);

/* Load returns 0 with uploads off when nothing is saved. Save writes url,
 * device and delete_after atomically at mode 0600 (token_set is ignored). */
int le_voice_clip_upload_load(const char *directory, struct le_voice_clip_upload *upload);
int le_voice_clip_upload_save(const char *directory, const struct le_voice_clip_upload *upload);
/* Store the token (mode 0600), or remove it when token is empty. */
int le_voice_clip_upload_token_save(const char *directory, const char *token);
int le_voice_clip_upload_status_load(const char *directory,
                                     struct le_voice_clip_upload_status *status);

/* Send the named clips, and every clip still queued, in a detached process.
 * A clip the server does not take (unreachable or refused) stays queued and is
 * sent with the next batch; switching uploads off forgets the queue. Returns 1
 * when started, 0 when uploads are off or there is nothing to send, -1 on
 * error. count 0 (ids may be NULL) retries only the queue. */
int le_voice_clip_upload_send(const char *directory, const char *const *ids,
                              unsigned count);
/* How many clips are queued for the server. */
unsigned le_voice_clip_upload_pending(const char *directory);
/* How often waked retries a non-empty queue. */
#define LE_VOICE_CLIP_UPLOAD_RETRY_MS 300000U

/* Serialize a 44-byte RIFF/WAVE header for `count` mono S16 samples. */
void le_voice_clip_wav_header(unsigned char header[44], size_t count);

#endif
