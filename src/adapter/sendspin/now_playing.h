// SPDX-License-Identifier: MIT
//
// What Music Assistant says is playing, as sendspind reports it on its control
// socket: the Sendspin metadata role's track fields and the artwork role's
// current album cover, written to a file the Web daemon (and the light ring)
// can read. Pure logic and plain file I/O; no SDK, so it is unit tested on its
// own (tests/test_sendspin_now_playing.cpp).
#ifndef LIBREECHO_SENDSPIN_NOW_PLAYING_H
#define LIBREECHO_SENDSPIN_NOW_PLAYING_H

#include "control_server.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace libreecho::sendspin {

// Each text field is cut to this many bytes, so the whole status reply stays
// well inside the control socket's 4 KiB message even when every character
// needs a JSON escape.
constexpr std::size_t kNowPlayingFieldMax = 192;  // the Web daemon's LE_MEDIA_TEXT

struct NowPlaying {
    bool known = false;  // a metadata state has arrived since the last clear
    std::string title;
    std::string artist;
    std::string album_artist;
    std::string album;
    uint32_t duration_ms = 0;  // 0: unknown, or a live stream
    uint32_t progress_ms = 0;
};

// Control characters become spaces (a title is one line), then the text is cut
// to at most `max` bytes without splitting a UTF-8 sequence.
inline std::string clean_field(const std::string& text, std::size_t max = kNowPlayingFieldMax) {
    std::string out;
    out.reserve(text.size() < max ? text.size() : max);
    for (const unsigned char c : text)
        out += (c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c);
    if (out.size() > max) {
        std::size_t cut = max;
        // Step back over continuation bytes to the start of the cut character.
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

inline std::string optional_field_json(const std::string& text) {
    const std::string cleaned = clean_field(text);
    return cleaned.empty() ? "null" : json_string(cleaned);
}

// The status reply's "now_playing" value: null until the server has sent track
// metadata. `artwork` is a counter that changes with every new cover (0: none),
// so a reader can tell when to fetch the image again.
inline std::string now_playing_json(const NowPlaying& np, uint32_t artwork) {
    if (!np.known) return "null";
    std::string out = "{\"title\":" + optional_field_json(np.title);
    out += ",\"artist\":" + optional_field_json(np.artist.empty() ? np.album_artist : np.artist);
    out += ",\"album\":" + optional_field_json(np.album);
    out += ",\"duration_ms\":" + std::to_string(np.duration_ms);
    out += ",\"progress_ms\":" + std::to_string(
        np.duration_ms && np.progress_ms > np.duration_ms ? np.duration_ms : np.progress_ms);
    out += ",\"artwork\":";
    out += artwork ? std::to_string(artwork) : "null";
    return out + "}";
}

// The server's palette for the current track (Sendspin color role), for the
// light ring. Only the colours the server sent are set.
struct Rgb {
    uint8_t r = 0, g = 0, b = 0;
    bool operator==(const Rgb&) const = default;
};
struct Palette {
    bool has_primary = false, has_accent = false;
    Rgb primary, accent;
    // More colours read from the album cover on the Echo (cover_palette.h),
    // most prominent first. Music Assistant's colour role sends only the
    // primary and accent; these let the ring show more of the art.
    std::vector<Rgb> cover;
    bool empty() const { return !has_primary && !has_accent && cover.empty(); }
};

inline std::string rgb_json(const Rgb& c) {
    return "[" + std::to_string(c.r) + "," + std::to_string(c.g) + "," + std::to_string(c.b) + "]";
}

// The status reply's "color" value: null when the server sent no palette.
inline std::string palette_json(const Palette& p) {
    if (!p.has_primary && !p.has_accent) return "null";
    std::string out = "{";
    if (p.has_primary) out += "\"primary\":" + rgb_json(p.primary);
    if (p.has_accent) out += std::string(p.has_primary ? "," : "") + "\"accent\":" + rgb_json(p.accent);
    return out + "}";
}

// The palette as ledd's set_music_palette "colours" argument: "rrggbb"
// values, primary first, then accent, then the cover's own colours, comma
// separated; "" when there are none, which puts the ring back on its default
// colours.
inline std::string palette_led_colours(const Palette& p) {
    static const char hex[] = "0123456789abcdef";
    std::string out;
    auto add = [&](const Rgb& c) {
        if (!out.empty()) out += ",";
        for (uint8_t v : {c.r, c.g, c.b}) {
            out += hex[v >> 4];
            out += hex[v & 15];
        }
    };
    if (p.has_primary) add(p.primary);
    if (p.has_accent) add(p.accent);
    // ledd takes up to eight and merges near-duplicate hues itself.
    std::size_t room = 8U - (p.has_primary ? 1U : 0U) - (p.has_accent ? 1U : 0U);
    for (std::size_t i = 0; i < p.cover.size() && i < room; i++) add(p.cover[i]);
    return out;
}

// One ledd request line carrying the palette.
inline std::string palette_led_request(const Palette& p) {
    return "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\",\"args\":{\"colours\":\"" +
           palette_led_colours(p) + "\"}}\n";
}

// Replaces `path` with `data` in one step (temporary file, then rename), so a
// reader never sees half an image. World-readable: it is album art, and the
// Web daemon may run as another user.
inline bool write_file_atomic(const std::string& path, const uint8_t* data, std::size_t length) {
    if (path.empty() || (!data && length)) return false;
    const std::string temp = path + ".tmp";
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    std::size_t done = 0;
    while (done < length) {
        const ssize_t n = ::write(fd, data + done, length - done);
        if (n <= 0) {
            ::close(fd);
            ::unlink(temp.c_str());
            return false;
        }
        done += static_cast<std::size_t>(n);
    }
    const bool mode_ok = ::fchmod(fd, 0644) == 0;  // whatever the umask
    if (::close(fd) != 0 || !mode_ok) {
        ::unlink(temp.c_str());
        return false;
    }
    if (std::rename(temp.c_str(), path.c_str()) != 0) {
        ::unlink(temp.c_str());
        return false;
    }
    return true;
}

}  // namespace libreecho::sendspin

#endif
