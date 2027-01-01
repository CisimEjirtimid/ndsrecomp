#pragma once

// Software drawing for the windows the runner and its start window put up:
// text from a TrueType font, rounded boxes and pictures on a 0xAARRGGBB
// surface. No SDL.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "pad_symbols.h"
#include "stb_truetype.h"

namespace ui {

constexpr uint32_t kPanel = 0xFC171A20u;
constexpr uint32_t kEdge = 0x38ECEAE4u;
constexpr uint32_t kRule = 0xFF262A32u;
constexpr uint32_t kSide = 0xFF101217u;
constexpr uint32_t kText = 0xFFECEAE4u;
constexpr uint32_t kDim = 0xFF9A9CA3u;
constexpr uint32_t kFaint = 0xFF5D6069u;
constexpr uint32_t kAccent = 0xFFE0A458u;
constexpr uint32_t kSelected = 0xFF2A2F3Au;
constexpr uint32_t kHover = 0xFF20242Cu;
constexpr uint32_t kControl = 0xFF343A46u;
constexpr uint32_t kControlOn = 0xFF4A5262u;
constexpr uint32_t kEmpty = 0xFF1D2128u;

int decode_utf8(const char** p);

// A PNG from disk as 0xFFRRGGBB; empty when there is none.
std::vector<uint32_t> read_picture(const std::string& path, int* w, int* h);
// Box-filter `pixels` (0xAARRGGBB, w x h) to `out_w` wide, keeping the shape.
std::vector<uint32_t> thumbnail(const uint32_t* pixels, int w, int h, int out_w, int* out_h);

}  // namespace ui

// A pad's button in a line of text (pad_symbols.h): its height and its width
// with the room around it, for letters `px` high.
inline float ui_symbol_height(float px) { return px * 1.3f; }
inline float ui_symbol_advance(int cp, float px) {
    return ui_symbol_height(px) * nds_pad_symbol_width(cp) + px * 0.1f;
}

struct UiFont {
    std::vector<unsigned char> data;
    stbtt_fontinfo info{};
    struct Glyph {
        int x0 = 0, y0 = 0, w = 0, h = 0;
        std::vector<unsigned char> alpha;
    };
    std::map<std::pair<int, int>, Glyph> glyphs;  // {codepoint, size * 4}

    bool load(const std::string& path) {
        std::FILE* f = path.empty() ? nullptr : std::fopen(path.c_str(), "rb");
        if (!f) return false;
        unsigned char buf[65536];
        size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
            data.insert(data.end(), buf, buf + n);
        std::fclose(f);
        return !data.empty() &&
               stbtt_InitFont(&info, data.data(),
                              stbtt_GetFontOffsetForIndex(data.data(), 0));
    }
    bool has(int cp) const { return stbtt_FindGlyphIndex(&info, cp) != 0; }
    float scale(float px) const { return stbtt_ScaleForPixelHeight(&info, px); }
    float advance(int cp, int next, float s) const {
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&info, cp, &adv, &lsb);
        return (adv + (next ? stbtt_GetCodepointKernAdvance(&info, cp, next) : 0)) * s;
    }
    float measure(const std::string& text, float px) const {
        const float s = scale(px);
        float w = 0;
        const char* p = text.c_str();
        int cp = ui::decode_utf8(&p);
        while (cp) {
            const int next = ui::decode_utf8(&p);
            w += nds_pad_symbol_char(cp) ? ui_symbol_advance(cp, px) : advance(cp, next, s);
            cp = next;
        }
        return w;
    }
    const Glyph& glyph(int cp, float px) {
        const auto key = std::make_pair(cp, static_cast<int>(px * 4));
        auto it = glyphs.find(key);
        if (it != glyphs.end()) return it->second;
        Glyph g;
        const float s = scale(px);
        int x1 = 0, y1 = 0;
        stbtt_GetCodepointBitmapBox(&info, cp, s, s, &g.x0, &g.y0, &x1, &y1);
        g.w = x1 - g.x0;
        g.h = y1 - g.y0;
        if (g.w > 0 && g.h > 0) {
            g.alpha.resize(static_cast<size_t>(g.w) * g.h);
            stbtt_MakeCodepointBitmap(&info, g.alpha.data(), g.w, g.h, g.w, s, s, cp);
        }
        return glyphs.emplace(key, std::move(g)).first->second;
    }
};

struct UiCanvas {
    uint32_t* px;
    int w, h;
    // Everything is drawn between these rows (the cards scroll).
    int clip0 = 0, clip1 = 1 << 30;

    void over(int x, int y, uint32_t c, unsigned coverage) {
        if (x < 0 || x >= w || y < std::max(0, clip0) || y >= std::min(h, clip1)) return;
        const unsigned a = ((c >> 24) * coverage + 127) / 255;
        if (!a) return;
        uint32_t& d = px[static_cast<size_t>(y) * w + x];
        if (a == 255) { d = c | 0xFF000000u; return; }
        const unsigned da = d >> 24;
        const unsigned keep = da * (255 - a) / 255;
        const unsigned oa = a + keep;
        auto mix = [&](int shift) {
            return (((c >> shift) & 0xFF) * a + ((d >> shift) & 0xFF) * keep) / oa;
        };
        d = oa << 24 | mix(16) << 16 | mix(8) << 8 | mix(0);
    }
    void rect(float x, float y, float rw, float rh, uint32_t c, float r = 0) {
        const int x0 = static_cast<int>(std::lround(x)), y0 = static_cast<int>(std::lround(y));
        const int x1 = static_cast<int>(std::lround(x + rw)), y1 = static_cast<int>(std::lround(y + rh));
        r = std::min(r, std::min(rw, rh) / 2);
        for (int j = std::max(y0, 0); j < std::min(y1, h); ++j)
            for (int i = std::max(x0, 0); i < std::min(x1, w); ++i) {
                unsigned coverage = 255;
                if (r > 0) {
                    const float dx = std::max({x0 + r - (i + 0.5f), (i + 0.5f) - (x1 - r), 0.0f});
                    const float dy = std::max({y0 + r - (j + 0.5f), (j + 0.5f) - (y1 - r), 0.0f});
                    if (dx > 0 && dy > 0)
                        coverage = static_cast<unsigned>(
                            255 * std::clamp(r - std::sqrt(dx * dx + dy * dy) + 0.5f, 0.0f, 1.0f));
                }
                over(i, j, c, coverage);
            }
    }
    void frame(float x, float y, float rw, float rh, float t, uint32_t c) {
        rect(x, y, rw, t, c);
        rect(x, y + rh - t, rw, t, c);
        rect(x, y + t, t, rh - 2 * t, c);
        rect(x + rw - t, y + t, t, rh - 2 * t, c);
    }
    // A key of the keyboard: its name on a cap, its middle at `cy`. Its width.
    float key_cap(UiFont& f, const std::string& name, float x, float cy, float size) {
        const float kh = ui_symbol_height(size), tw = f.measure(name, size * 0.86f);
        const float kw = std::max(kh, tw + size * 0.8f), r = kh * 0.24f;
        const float line = std::max(1.0f, kh * 0.06f);
        rect(x, cy - kh / 2, kw, kh, 0xFF8A8D94u, r);
        rect(x + line, cy - kh / 2 + line, kw - 2 * line, kh - 2 * line, 0xFF262B34u, r - line);
        text(f, name, x + (kw - tw) / 2, cy, size * 0.86f, ui::kText);
        return kw;
    }
    // One line, its middle at `cy`; cut with an ellipsis past `max_w`.
    float text(UiFont& f, const std::string& s, float x, float cy, float size,
               uint32_t c, float max_w = 1e9f) {
        std::string shown = s;
        if (f.measure(shown, size) > max_w) {
            while (!shown.empty() && f.measure(shown + "\xE2\x80\xA6", size) > max_w) {
                do shown.pop_back();
                while (!shown.empty() && (shown.back() & 0xC0) == 0x80);
            }
            shown += "\xE2\x80\xA6";
        }
        const float scale = f.scale(size);
        // Centred by its capitals, which is what the eye goes by.
        int x0 = 0, y0 = 0, x1 = 0, cap = 0;
        stbtt_GetCodepointBox(&f.info, 'H', &x0, &y0, &x1, &cap);
        const int base = static_cast<int>(std::lround(cy + cap * scale / 2));
        const char* p = shown.c_str();
        int cp = ui::decode_utf8(&p);
        while (cp) {
            const int next = ui::decode_utf8(&p);
            if (nds_pad_symbol_char(cp)) {
                const NdsPadSymbol& s = nds_pad_symbol_of_char(
                    cp, static_cast<int>(std::lround(ui_symbol_height(size))));
                const int sx = static_cast<int>(std::lround(x + size * 0.05f));
                const int sy = static_cast<int>(std::lround(cy - s.h / 2.0f));
                for (int j = 0; j < s.h; ++j)
                    for (int i = 0; i < s.w; ++i)
                        over(sx + i, sy + j, s.pixels[static_cast<size_t>(j) * s.w + i], 255);
                x += ui_symbol_advance(cp, size);
                cp = next;
                continue;
            }
            const UiFont::Glyph& g = f.glyph(cp, size);
            const int gx = static_cast<int>(std::lround(x)) + g.x0;
            for (int j = 0; j < g.h; ++j)
                for (int i = 0; i < g.w; ++i)
                    if (const unsigned a = g.alpha[static_cast<size_t>(j) * g.w + i])
                        over(gx + i, base + g.y0 + j, c, a);
            x += f.advance(cp, next, scale);
            cp = next;
        }
        return x;
    }
    void picture(const std::vector<uint32_t>& src, int sw, int sh, float x,
                 float y, float dw, float dh, float shade) {
        const int x0 = static_cast<int>(std::lround(x)), y0 = static_cast<int>(std::lround(y));
        const int iw = static_cast<int>(std::lround(dw)), ih = static_cast<int>(std::lround(dh));
        if (sw < 2 || sh < 2 || iw < 1 || ih < 1) return;
        // Fill the frame, cropping the longer side.
        const float k = std::min(static_cast<float>(sw) / iw, static_cast<float>(sh) / ih);
        const float ox = (sw - iw * k) / 2, oy = (sh - ih * k) / 2;
        for (int j = 0; j < ih; ++j)
            for (int i = 0; i < iw; ++i) {
                const float u = std::clamp(ox + (i + 0.5f) * k - 0.5f, 0.0f, sw - 1.001f);
                const float v = std::clamp(oy + (j + 0.5f) * k - 0.5f, 0.0f, sh - 1.001f);
                const int a = static_cast<int>(u), b = static_cast<int>(v);
                const float fu = u - a, fv = v - b;
                const uint32_t* s = &src[static_cast<size_t>(b) * sw + a];
                uint32_t out = 0xFF000000u;
                for (int shift = 0; shift < 24; shift += 8) {
                    auto ch = [&](uint32_t q) { return static_cast<float>((q >> shift) & 0xFF); };
                    const float top = ch(s[0]) + (ch(s[1]) - ch(s[0])) * fu;
                    const float low = ch(s[sw]) + (ch(s[sw + 1]) - ch(s[sw])) * fu;
                    out |= static_cast<uint32_t>((top + (low - top) * fv) * shade + 0.5f) << shift;
                }
                over(x0 + i, y0 + j, out, 255);
            }
    }
};
