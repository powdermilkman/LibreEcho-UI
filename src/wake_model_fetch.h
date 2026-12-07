#ifndef LIBREECHO_WAKE_MODEL_FETCH_H
#define LIBREECHO_WAKE_MODEL_FETCH_H

#include <stddef.h>

#include "wake_model_store.h"

/*
 * Installs a wake model that a trainer publishes, for Home Assistant's
 * install_wake_model action: the manifest arrives as text (already naming
 * <name>.tflite), the model is downloaded with curl from an http(s) URL and
 * must match its SHA-256. Both go through the same staging and commit checks
 * as an upload from the control centre. Blocks until curl finishes, so
 * esphomed runs it in a child process.
 *
 * Returns LE_WAKE_MODEL_STORE_OK, LE_WAKE_MODEL_STORE_CONFLICT when a model
 * with that name is already installed (nothing is changed), or another
 * LE_WAKE_MODEL_STORE_* error with reason set.
 */
#define LE_WAKE_MODEL_FETCH_URL_MAX 400U
#define LE_WAKE_MODEL_FETCH_CURL_DEFAULT "/usr/bin/curl"

int le_wake_model_fetch_url_valid(const char *url);
int le_wake_model_fetch_sha256_valid(const char *hex);
int le_wake_model_fetch_install(const struct le_wake_model_paths *paths, const char *name,
                                const char *manifest, const char *model_url,
                                const char *sha256_hex, const char *curl,
                                char *reason, size_t reason_size);

#endif
