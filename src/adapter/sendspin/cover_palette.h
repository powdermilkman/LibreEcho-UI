// SPDX-License-Identifier: MIT
//
// Album-cover palette for the light ring.
//
// Music Assistant's Sendspin colour role sends only a primary and an accent
// colour. sendspind already receives the album cover itself (a JPEG of about
// 300x300 from the artwork role), so it reads a few more colours from it here
// and hands them to ledd after the server's two.
//
// The picker favours vivid colours: each sampled pixel votes for its hue
// (one of PALETTE_HUE_BINS bins) with weight saturation x value, so a small
// bright red logo counts for more than a large grey sky. Near-grey and dark
// pixels are skipped. The strongest bins win, at least PALETTE_MIN_HUE_GAP
// bins apart, each shown as the weighted average colour of its pixels.
//
// Include this header in exactly one translation unit of a program: it
// carries stb_image's JPEG decoder as static functions.
#ifndef LIBREECHO_SENDSPIN_COVER_PALETTE_H
#define LIBREECHO_SENDSPIN_COVER_PALETTE_H

#include "now_playing.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wunused-value"
#endif
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_FAILURE_STRINGS
// Covers are requested at 300x300; refuse anything absurd before allocating.
#define STBI_MAX_DIMENSIONS 2048
#include "third_party/stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace libreecho::sendspin {

constexpr int PALETTE_HUE_BINS = 24;      // 15 degrees each
constexpr int PALETTE_MIN_HUE_GAP = 2;    // picked hues at least 30 degrees apart
constexpr std::size_t PALETTE_MAX_COLOURS = 6;
constexpr int PALETTE_MAX_SAMPLES = 4096;
// A hue must hold this share of all the colourful weight to be picked.
constexpr double PALETTE_MIN_SHARE = 0.03;

// Pick up to max_colours colours from 8-bit RGB pixels (3 bytes each, rows
// packed). Most prominent first; empty when the image has no colour.
inline std::vector<Rgb> palette_from_rgb(const uint8_t* rgb, int width, int height,
                                         std::size_t max_colours = PALETTE_MAX_COLOURS) {
    struct Bin {
        double weight = 0.0, r = 0.0, g = 0.0, b = 0.0;
    };
    std::vector<Rgb> out;
    if (!rgb || width <= 0 || height <= 0 || max_colours == 0) return out;
    Bin bins[PALETTE_HUE_BINS];
    const long total = static_cast<long>(width) * height;
    long step = total / PALETTE_MAX_SAMPLES;
    if (step < 1) step = 1;
    double all = 0.0;
    for (long i = 0; i < total; i += step) {
        const double r = rgb[i * 3], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
        const double hi = std::max(r, std::max(g, b)), lo = std::min(r, std::min(g, b));
        const double v = hi / 255.0, s = hi > 0.0 ? (hi - lo) / hi : 0.0;
        if (v < 0.15 || s < 0.20) continue;  // dark or near grey
        double h;                            // 0..6
        const double c = hi - lo;
        if (hi == r)
            h = (g - b) / c;
        else if (hi == g)
            h = (b - r) / c + 2.0;
        else
            h = (r - g) / c + 4.0;
        if (h < 0.0) h += 6.0;
        int bin = static_cast<int>(h / 6.0 * PALETTE_HUE_BINS);
        if (bin >= PALETTE_HUE_BINS) bin = PALETTE_HUE_BINS - 1;
        const double w = s * v;
        bins[bin].weight += w;
        bins[bin].r += r * w;
        bins[bin].g += g * w;
        bins[bin].b += b * w;
        all += w;
    }
    if (all <= 0.0) return out;
    bool taken[PALETTE_HUE_BINS] = {};
    while (out.size() < max_colours) {
        int best = -1;
        for (int i = 0; i < PALETTE_HUE_BINS; i++) {
            if (taken[i] || bins[i].weight < all * PALETTE_MIN_SHARE) continue;
            bool near = false;
            for (int j = 0; j < PALETTE_HUE_BINS && !near; j++) {
                if (!taken[j]) continue;
                int d = i > j ? i - j : j - i;
                if (d > PALETTE_HUE_BINS / 2) d = PALETTE_HUE_BINS - d;
                near = d < PALETTE_MIN_HUE_GAP;
            }
            if (near) continue;
            if (best < 0 || bins[i].weight > bins[best].weight) best = i;
        }
        if (best < 0) break;
        taken[best] = true;
        const Bin& b = bins[best];
        out.push_back(Rgb{static_cast<uint8_t>(b.r / b.weight + 0.5),
                          static_cast<uint8_t>(b.g / b.weight + 0.5),
                          static_cast<uint8_t>(b.b / b.weight + 0.5)});
    }
    return out;
}

// Decode a JPEG cover and pick its palette; empty when it cannot be read.
inline std::vector<Rgb> palette_from_jpeg(const uint8_t* data, std::size_t length,
                                          std::size_t max_colours = PALETTE_MAX_COLOURS) {
    std::vector<Rgb> out;
    if (!data || length == 0 || length > 4U * 1024U * 1024U) return out;
    int width = 0, height = 0, channels = 0;
    unsigned char* pixels = stbi_load_from_memory(data, static_cast<int>(length), &width,
                                                  &height, &channels, 3);
    if (!pixels) return out;
    out = palette_from_rgb(pixels, width, height, max_colours);
    stbi_image_free(pixels);
    return out;
}

}  // namespace libreecho::sendspin

#endif
