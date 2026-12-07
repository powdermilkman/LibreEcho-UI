// Now playing: the metadata, palette and album-cover pieces sendspind reports
// on its control socket. Pure logic and file I/O; no SDK.
#include "now_playing.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

using namespace libreecho::sendspin;

static int g_failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++g_failures; } } while (0)

static std::string read_all(const std::string& path) {
    std::string out;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        char buf[256];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        std::fclose(f);
    }
    return out;
}

int main() {
    // Nothing known yet.
    NowPlaying np;
    CHECK(now_playing_json(np, 0) == "null", "unknown metadata is null");

    np.known = true;
    np.title = "Wonderwall";
    np.artist = "Oasis";
    np.album = "(What's the Story) Morning Glory?";
    np.duration_ms = 258000;
    np.progress_ms = 1000;
    CHECK(now_playing_json(np, 3) ==
              "{\"title\":\"Wonderwall\",\"artist\":\"Oasis\",\"album\":\"(What's the Story) "
              "Morning Glory?\",\"duration_ms\":258000,\"progress_ms\":1000,\"artwork\":3}",
          "full track");

    // Missing fields are null, album artist stands in for artist, no cover is null.
    NowPlaying sparse;
    sparse.known = true;
    sparse.album_artist = "Various Artists";
    CHECK(now_playing_json(sparse, 0) ==
              "{\"title\":null,\"artist\":\"Various Artists\",\"album\":null,\"duration_ms\":0,"
              "\"progress_ms\":0,\"artwork\":null}",
          "sparse track");

    // Progress never runs past the end of a known track.
    np.progress_ms = 300000;
    CHECK(now_playing_json(np, 1).find("\"progress_ms\":258000") != std::string::npos,
          "progress clamped to duration");

    // Quotes are escaped, control characters become spaces.
    CHECK(clean_field("a\"b") == "a\"b", "clean keeps quotes");
    CHECK(optional_field_json("a\"b\\c") == "\"a\\\"b\\\\c\"", "quotes and backslashes escaped");
    CHECK(clean_field("one\ntwo\t") == "one two", "control characters become spaces, trailing trimmed");
    CHECK(optional_field_json("\n\t") == "null", "only control characters is empty");

    // Long text is cut on a UTF-8 boundary.
    std::string long_text(kNowPlayingFieldMax - 1, 'a');
    long_text += "\xc3\xa9\xc3\xa9";  // "éé" straddles the limit
    const std::string cut = clean_field(long_text);
    CHECK(cut.size() == kNowPlayingFieldMax - 1, "cut before a split character");
    CHECK(clean_field(std::string(1000, 'x')).size() == kNowPlayingFieldMax, "cut to the limit");

    // Worst case stays well inside the 4 KiB control message.
    NowPlaying worst;
    worst.known = true;
    worst.title = worst.artist = worst.album = std::string(1000, '"');
    CHECK(now_playing_json(worst, 4294967295u).size() < 1400, "worst case is bounded");

    // Palette.
    Palette p;
    CHECK(palette_json(p) == "null", "no palette is null");
    p.has_primary = true;
    p.primary = {200, 10, 0};
    CHECK(palette_json(p) == "{\"primary\":[200,10,0]}", "primary only");
    p.has_accent = true;
    p.accent = {1, 2, 255};
    CHECK(palette_json(p) == "{\"primary\":[200,10,0],\"accent\":[1,2,255]}", "primary and accent");
    p.has_primary = false;
    CHECK(palette_json(p) == "{\"accent\":[1,2,255]}", "accent only");

    // The same palette for the light ring (ledd set_music_palette).
    CHECK(palette_led_colours(p) == "0102ff", "ring: accent only");
    p.has_primary = true;
    CHECK(palette_led_colours(p) == "c80a00,0102ff", "ring: primary first, then accent");
    CHECK(palette_led_request(p) ==
              "{\"v\":1,\"id\":1,\"cmd\":\"set_music_palette\",\"args\":{\"colours\":\"c80a00,0102ff\"}}\n",
          "ring: one request line");
    CHECK(palette_led_colours(Palette{}).empty(), "ring: no palette clears to default");

    // The cover file is replaced whole and readable by others.
    const char* tmp = std::getenv("TMPDIR");
    const std::string base = std::string(tmp && *tmp ? tmp : "/tmp") + "/le-np-XXXXXX";
    std::string made = base;
    if (!mkdtemp(made.data())) {
        std::fprintf(stderr, "FAIL: mkdtemp\n");
        return 1;
    }
    const std::string path = made + "/art.jpg";
    const uint8_t one[] = {0xff, 0xd8, 0x01};
    const uint8_t two[] = {0xff, 0xd8, 0x02, 0x03};
    CHECK(write_file_atomic(path, one, sizeof one), "first write");
    CHECK(read_all(path) == std::string(reinterpret_cast<const char*>(one), sizeof one), "first content");
    CHECK(write_file_atomic(path, two, sizeof two), "replace");
    CHECK(read_all(path) == std::string(reinterpret_cast<const char*>(two), sizeof two), "replaced content");
    struct stat st{};
    CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0644, "mode 0644");
    CHECK(::stat((path + ".tmp").c_str(), &st) != 0, "no temporary left behind");
    CHECK(!write_file_atomic(made + "/missing/art.jpg", one, sizeof one), "unwritable path fails");
    CHECK(!write_file_atomic("", one, sizeof one), "empty path fails");
    ::unlink(path.c_str());
    ::rmdir(made.c_str());

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::puts("sendspin now playing: ok");
    return 0;
}
