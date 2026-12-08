// Album-cover palette (cover_palette.h): sendspind reads a few vivid colours
// from the cover it already receives, to give the light ring more than Music
// Assistant's primary and accent. Pure logic and a fixture JPEG; no SDK.
#include "cover_palette.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace libreecho::sendspin;

static int g_failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++g_failures; } } while (0)

static std::vector<uint8_t> read_all(const char* path) {
    std::vector<uint8_t> out;
    if (FILE* f = std::fopen(path, "rb")) {
        uint8_t buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
        std::fclose(f);
    }
    return out;
}

static bool near(const Rgb& c, int r, int g, int b, int tol) {
    return std::abs(c.r - r) <= tol && std::abs(c.g - g) <= tol && std::abs(c.b - b) <= tol;
}

static bool has(const std::vector<Rgb>& p, int r, int g, int b) {
    for (const Rgb& c : p)
        if (near(c, r, g, b, 24)) return true;
    return false;
}

int main(int argc, char** argv) {
    const char* fixture = argc > 1 ? argv[1] : "tests/fixtures/sendspin/cover-palette.jpg";

    // A cover with a grey sky, a dark border, a large teal field, red, orange
    // and purple blocks, and a yellow speck far under 3%.
    const std::vector<uint8_t> jpeg = read_all(fixture);
    CHECK(!jpeg.empty(), "fixture cover readable");
    const std::vector<Rgb> p = palette_from_jpeg(jpeg.data(), jpeg.size());
    CHECK(p.size() == 4, "four colourful hues found; grey, dark and the speck skipped");
    CHECK(!p.empty() && near(p[0], 20, 150, 160, 24), "the largest colourful area comes first");
    CHECK(has(p, 200, 30, 40), "red found");
    CHECK(has(p, 230, 120, 20), "orange found");
    CHECK(has(p, 110, 40, 170), "purple found");
    CHECK(!has(p, 250, 230, 30), "a speck under the share floor is ignored");
    CHECK(!has(p, 128, 128, 128) && !has(p, 40, 40, 44), "grey and dark are never picked");

    // The cap holds.
    CHECK(palette_from_jpeg(jpeg.data(), jpeg.size(), 2).size() == 2, "at most max_colours");

    // Close hues are one colour, not two.
    {
        std::vector<uint8_t> px;
        for (int i = 0; i < 64 * 64; i++) {
            const bool left = (i % 64) < 32;
            px.push_back(left ? 220 : 230);
            px.push_back(left ? 40 : 50);
            px.push_back(40);
        }
        CHECK(palette_from_rgb(px.data(), 64, 64).size() == 1, "near-identical reds merge");
    }

    // A grey or black image has no palette, and garbage is refused safely.
    {
        std::vector<uint8_t> grey(32 * 32 * 3, 90);
        CHECK(palette_from_rgb(grey.data(), 32, 32).empty(), "a grey image has no colours");
        const uint8_t junk[] = {0xff, 0xd8, 0xff, 0x00, 0x01, 0x02, 0x03};
        CHECK(palette_from_jpeg(junk, sizeof junk).empty(), "a broken JPEG gives nothing");
        CHECK(palette_from_jpeg(nullptr, 0).empty(), "no data gives nothing");
        // A truncated real cover must not crash either.
        CHECK(palette_from_jpeg(jpeg.data(), jpeg.size() / 3).size() <= PALETTE_MAX_COLOURS,
              "a truncated cover is handled");
    }

    // The cover's colours follow the server's two in ledd's request, at most
    // eight in all.
    {
        Palette pal;
        pal.has_primary = true;
        pal.primary = {1, 2, 3};
        pal.has_accent = true;
        pal.accent = {4, 5, 6};
        for (int i = 0; i < 8; i++) pal.cover.push_back(Rgb{static_cast<uint8_t>(16 + i), 0, 0});
        const std::string colours = palette_led_colours(pal);
        CHECK(colours.rfind("010203,040506,100000,", 0) == 0, "primary, accent, then cover colours");
        CHECK(std::count(colours.begin(), colours.end(), ',') == 7, "eight colours at most");
        Palette only_cover;
        only_cover.cover.push_back({255, 0, 0});
        CHECK(!only_cover.empty() && palette_led_colours(only_cover) == "ff0000",
              "a cover alone still gives the ring colours");
        CHECK(Palette{}.empty() && palette_led_colours(Palette{}).empty(), "nothing gives the default");
    }

    if (g_failures) {
        std::fprintf(stderr, "sendspin cover palette: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("sendspin cover palette: ok\n");
    return 0;
}
