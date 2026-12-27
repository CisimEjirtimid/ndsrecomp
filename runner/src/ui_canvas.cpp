#define STB_TRUETYPE_IMPLEMENTATION
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
#include "ui_canvas.h"
#include "../vendor/stb/stb_image.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace ui {

int decode_utf8(const char** p) {
    const auto* s = reinterpret_cast<const unsigned char*>(*p);
    if (!*s) return 0;
    int n = *s < 0x80 ? 1 : (*s & 0xE0) == 0xC0 ? 2 : (*s & 0xF0) == 0xE0 ? 3
            : (*s & 0xF8) == 0xF0 ? 4 : 1;
    int cp = n == 1 ? *s : *s & (0xFF >> (n + 1));
    for (int i = 1; i < n; ++i) {
        if ((s[i] & 0xC0) != 0x80) { *p += 1; return '?'; }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *p += n;
    return n == 1 && *s >= 0x80 ? '?' : cp;
}

std::vector<uint32_t> read_picture(const std::string& path, int* w, int* h) {
    *w = *h = 0;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return {};
    std::vector<unsigned char> data;
    unsigned char buf[65536];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) data.insert(data.end(), buf, buf + n);
    std::fclose(f);
    int channels = 0;
    unsigned char* rgb = stbi_load_from_memory(data.data(), static_cast<int>(data.size()), w, h,
                                               &channels, 3);
    if (!rgb) return {};
    std::vector<uint32_t> out(static_cast<size_t>(*w) * *h);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = 0xFF000000u | rgb[i * 3] << 16 | rgb[i * 3 + 1] << 8 | rgb[i * 3 + 2];
    stbi_image_free(rgb);
    return out;
}

std::vector<uint32_t> thumbnail(const uint32_t* pixels, int w, int h, int out_w, int* out_h) {
    *out_h = 0;
    if (!pixels || w < 1 || h < 1 || out_w < 1) return {};
    out_w = std::min(out_w, w);
    const int oh = std::max(1, static_cast<int>(static_cast<int64_t>(h) * out_w / w));
    std::vector<uint32_t> out(static_cast<size_t>(out_w) * oh);
    for (int j = 0; j < oh; ++j) {
        const int y0 = static_cast<int>(static_cast<int64_t>(j) * h / oh);
        const int y1 = std::max(y0 + 1, static_cast<int>(static_cast<int64_t>(j + 1) * h / oh));
        for (int i = 0; i < out_w; ++i) {
            const int x0 = static_cast<int>(static_cast<int64_t>(i) * w / out_w);
            const int x1 = std::max(x0 + 1, static_cast<int>(static_cast<int64_t>(i + 1) * w / out_w));
            uint64_t r = 0, g = 0, b = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const uint32_t p = pixels[static_cast<size_t>(y) * w + x];
                    r += p >> 16 & 0xFF;
                    g += p >> 8 & 0xFF;
                    b += p & 0xFF;
                }
            const uint64_t n = static_cast<uint64_t>(x1 - x0) * (y1 - y0);
            out[static_cast<size_t>(j) * out_w + i] = 0xFF000000u |
                static_cast<uint32_t>(r / n) << 16 | static_cast<uint32_t>(g / n) << 8 |
                static_cast<uint32_t>(b / n);
        }
    }
    *out_h = oh;
    return out;
}

}  // namespace ui
