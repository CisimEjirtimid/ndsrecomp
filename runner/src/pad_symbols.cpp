#include "pad_symbols.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>

namespace {

constexpr int kFirstChar = 0xE000, kPerStyle = 0x80, kStyles = 3;
constexpr float kPi = 3.14159265f;

constexpr uint32_t kFace = 0xFF22252Cu, kRing = 0xFFB9BCC4u, kInk = 0xFFF4F2ECu;

struct P {
    float x, y;
};
using Line = std::vector<P>;
using Lines = std::vector<Line>;

void arc(Line* line, float cx, float cy, float r, float from, float to) {
    const int n = std::max(2, static_cast<int>(std::abs(to - from) / 15));
    for (int i = 0; i <= n; ++i) {
        const float a = (from + (to - from) * i / n) * kPi / 180;
        line->push_back({cx + r * std::cos(a), cy + r * std::sin(a)});
    }
}

// A letter in lines, 1 high; its width in `w`.
Lines letter(char c, float* w) {
    *w = 0.66f;
    switch (c) {
    case 'A': *w = 0.84f; return {{{0, 1}, {0.42f, 0}, {0.84f, 1}}, {{0.15f, 0.66f}, {0.69f, 0.66f}}};
    case 'B': {
        Line top{{0, 0}, {0.36f, 0}}, low{{0, 0.48f}, {0.4f, 0.48f}};
        arc(&top, 0.36f, 0.24f, 0.24f, -90, 90);
        arc(&low, 0.4f, 0.74f, 0.26f, -90, 90);
        low.push_back({0, 1});
        return {{{0, 0}, {0, 1}}, top, low};
    }
    case 'X': *w = 0.78f; return {{{0, 0}, {0.78f, 1}}, {{0.78f, 0}, {0, 1}}};
    case 'Y': *w = 0.8f; return {{{0, 0}, {0.4f, 0.5f}, {0.8f, 0}}, {{0.4f, 0.5f}, {0.4f, 1}}};
    case 'L': *w = 0.56f; return {{{0, 0}, {0, 1}, {0.56f, 1}}};
    case 'R': {
        Line top{{0, 1}, {0, 0}, {0.37f, 0}};
        arc(&top, 0.37f, 0.27f, 0.27f, -90, 90);
        top.push_back({0, 0.54f});
        return {top, {{0.35f, 0.54f}, {0.66f, 1}}};
    }
    case 'S': {
        Line s;
        arc(&s, 0.33f, 0.255f, 0.255f, -25, -270);
        arc(&s, 0.33f, 0.745f, 0.255f, -90, 155);
        return {s};
    }
    case 'T': *w = 0.7f; return {{{0, 0}, {0.7f, 0}}, {{0.35f, 0}, {0.35f, 1}}};
    case 'Z': return {{{0, 0}, {0.66f, 0}, {0, 1}, {0.66f, 1}}};
    case '1': *w = 0.3f; return {{{0, 0.2f}, {0.28f, 0}, {0.28f, 1}}};
    case '2': {
        Line two;
        arc(&two, 0.3f, 0.29f, 0.29f, -180, 35);
        two.push_back({0, 1});
        two.push_back({0.6f, 1});
        *w = 0.6f;
        return {two};
    }
    case '3': {
        Line three;
        arc(&three, 0.29f, 0.245f, 0.245f, -150, 90);
        Line low;
        arc(&low, 0.29f, 0.745f, 0.255f, -90, 150);
        *w = 0.56f;
        return {three, low};
    }
    default: return {};
    }
}

class Picture {
public:
    Picture(float width, int height)
        : scale_(static_cast<float>(height)) {
        out_.h = height;
        out_.w = std::max(1, static_cast<int>(std::ceil(width * height)));
        out_.pixels.assign(static_cast<size_t>(out_.w) * out_.h, 0u);
    }
    NdsPadSymbol take() { return std::move(out_); }

    // `distance(x, y)`: below 0 inside, in units of the picture's height.
    template <typename F>
    void fill(F distance, uint32_t colour) {
        for (int j = 0; j < out_.h; ++j)
            for (int i = 0; i < out_.w; ++i) {
                const float d = distance((i + 0.5f) / scale_, (j + 0.5f) / scale_) * scale_;
                const float a = std::clamp(0.5f - d, 0.0f, 1.0f);
                if (a > 0) over(out_.pixels[static_cast<size_t>(j) * out_.w + i], colour, a);
            }
    }
    void disc(float cx, float cy, float r, uint32_t colour) {
        fill([=](float x, float y) { return std::hypot(x - cx, y - cy) - r; }, colour);
    }
    // Corner radii: `top` above the middle, `low` below it.
    void box(float x0, float y0, float x1, float y1, float top, float low, uint32_t colour) {
        fill([=](float x, float y) {
            const float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, r = y < cy ? top : low;
            const float qx = std::abs(x - cx) - (x1 - x0) / 2 + r;
            const float qy = std::abs(y - cy) - (y1 - y0) / 2 + r;
            return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) +
                   std::min(std::max(qx, qy), 0.0f) - r;
        }, colour);
    }
    void stroke(const Lines& lines, float width, uint32_t colour, bool closed = false) {
        fill([&](float x, float y) {
            float best = 1e9f;
            for (const Line& l : lines)
                for (size_t i = 0; i + (closed ? 0 : 1) < l.size(); ++i) {
                    const P a = l[i], b = l[(i + 1) % l.size()];
                    const float dx = b.x - a.x, dy = b.y - a.y, n = dx * dx + dy * dy;
                    const float t = n > 0 ? std::clamp(((x - a.x) * dx + (y - a.y) * dy) / n,
                                                       0.0f, 1.0f) : 0.0f;
                    best = std::min(best, std::hypot(x - a.x - t * dx, y - a.y - t * dy));
                }
            return best - width / 2;
        }, colour);
    }
    void shape(const Line& points, uint32_t colour) {  // filled, convex or not
        fill([&](float x, float y) {
            float best = 1e9f;
            bool in = false;
            for (size_t i = 0, j = points.size() - 1; i < points.size(); j = i++) {
                const P a = points[j], b = points[i];
                const float dx = b.x - a.x, dy = b.y - a.y;
                const float t = std::clamp(((x - a.x) * dx + (y - a.y) * dy) /
                                               std::max(1e-9f, dx * dx + dy * dy), 0.0f, 1.0f);
                best = std::min(best, std::hypot(x - a.x - t * dx, y - a.y - t * dy));
                if ((a.y > y) != (b.y > y) && x < dx * (y - a.y) / dy + a.x) in = !in;
            }
            return in ? -best : best;
        }, colour);
    }
    // Letters centred at (cx, cy), `h` high.
    void letters(const char* text, float cx, float cy, float h, float width, uint32_t colour) {
        constexpr float kGap = 0.3f;
        float total = -kGap;
        for (const char* p = text; *p; ++p) {
            float w = 0;
            letter(*p, &w);
            total += w + kGap;
        }
        float x = cx - total * h / 2;
        Lines all;
        for (const char* p = text; *p; ++p) {
            float w = 0;
            for (Line l : letter(*p, &w)) {
                for (P& q : l) q = {x + q.x * h, cy - h / 2 + q.y * h};
                all.push_back(std::move(l));
            }
            x += (w + kGap) * h;
        }
        stroke(all, width, colour);
    }

private:
    static void over(uint32_t& dst, uint32_t colour, float a) {
        const float da = (dst >> 24) / 255.0f, oa = a + da * (1 - a);
        uint32_t out = static_cast<uint32_t>(oa * 255 + 0.5f) << 24;
        for (int shift = 0; shift < 24; shift += 8) {
            const float s = static_cast<float>((colour >> shift) & 0xFF);
            const float d = static_cast<float>((dst >> shift) & 0xFF);
            out |= static_cast<uint32_t>((s * a + d * da * (1 - a)) / oa + 0.5f) << shift;
        }
        dst = out;
    }
    float scale_;
    NdsPadSymbol out_;
};

enum class Form { None, Face, Stick, StickWay, Cross, Shoulder, Trigger, Small };

Form form_of(int code) {
    if (code >= 1 && code <= 4) return Form::Face;
    if (code == 5 || code == 7) return Form::Small;
    if (code == 8 || code == 9) return Form::Stick;
    if (code == 10 || code == 11) return Form::Shoulder;
    if (code >= 12 && code <= 15) return Form::Cross;
    if (code >= 100 && code <= 107) return Form::StickWay;
    if (code == 109 || code == 111) return Form::Trigger;
    return Form::None;
}

float width_of(int code) {
    const Form f = form_of(code);
    return f == Form::Shoulder ? 1.5f : f == Form::Trigger ? 1.3f : 1.0f;
}

void button(Picture& p) {
    p.disc(0.5f, 0.5f, 0.48f, kRing);
    p.disc(0.5f, 0.5f, 0.425f, kFace);
}

NdsPadSymbol draw(int code, NdsPadStyle style, int height) {
    const float width = width_of(code);
    Picture p(width, height);
    const std::string label = nds_pad_code_label(code, style);
    switch (form_of(code)) {
    case Form::Face: {
        button(p);
        if (style == NdsPadStyle::PlayStation) {
            constexpr float kLine = 0.085f;
            if (code == 1)
                p.stroke({{{0.31f, 0.31f}, {0.69f, 0.69f}}, {{0.69f, 0.31f}, {0.31f, 0.69f}}},
                         kLine, 0xFF8FB2EAu);
            else if (code == 2) {
                Line ring;
                arc(&ring, 0.5f, 0.5f, 0.215f, 0, 360);
                p.stroke({ring}, kLine, 0xFFEE6A70u);
            } else if (code == 3)
                p.stroke({{{0.315f, 0.315f}, {0.685f, 0.315f}, {0.685f, 0.685f}, {0.315f, 0.685f}}},
                         kLine, 0xFFE39BCDu, true);
            else
                p.stroke({{{0.5f, 0.255f}, {0.725f, 0.635f}, {0.275f, 0.635f}}}, kLine,
                         0xFF57CBA9u, true);
            break;
        }
        static constexpr uint32_t kXbox[4] = {0xFF86CE4Au, 0xFFF0604Eu, 0xFF5E9DF2u, 0xFFF4C83Cu};
        p.letters(label.c_str(), 0.5f, 0.5f, 0.43f, 0.1f,
                  style == NdsPadStyle::Xbox ? kXbox[code - 1] : kInk);
        break;
    }
    case Form::Small:
        button(p);
        if (style == NdsPadStyle::Nintendo) {
            p.stroke({{{0.29f, 0.5f}, {0.71f, 0.5f}}}, 0.1f, kInk);
            if (code == 7) p.stroke({{{0.5f, 0.29f}, {0.5f, 0.71f}}}, 0.1f, kInk);
        } else if (code == 7) {
            for (const float y : {0.36f, 0.5f, 0.64f})
                p.stroke({{{0.31f, y}, {0.69f, y}}}, 0.07f, kInk);
        } else if (style == NdsPadStyle::Xbox) {  // two windows
            p.stroke({{{0.29f, 0.29f}, {0.57f, 0.29f}, {0.57f, 0.53f}, {0.29f, 0.53f}}}, 0.06f,
                     kInk, true);
            p.box(0.38f, 0.42f, 0.75f, 0.76f, 0.03f, 0.03f, kFace);
            p.stroke({{{0.44f, 0.47f}, {0.71f, 0.47f}, {0.71f, 0.71f}, {0.44f, 0.71f}}}, 0.06f,
                     kInk, true);
        } else {  // three rays
            p.stroke({{{0.5f, 0.27f}, {0.5f, 0.47f}}, {{0.28f, 0.36f}, {0.38f, 0.53f}},
                      {{0.72f, 0.36f}, {0.62f, 0.53f}}}, 0.07f, kInk);
            p.stroke({{{0.33f, 0.68f}, {0.67f, 0.68f}}}, 0.07f, kInk);
        }
        break;
    case Form::Stick:
        button(p);
        p.disc(0.5f, 0.5f, 0.36f, kRing);
        p.disc(0.5f, 0.5f, 0.33f, kFace);
        p.letters(label.c_str(), 0.5f, 0.5f, 0.27f, 0.07f, kInk);
        break;
    case Form::StickWay: {
        button(p);
        const int way = (code - 100) % 4;  // left, right, up, down
        static constexpr float kTurn[4] = {180, 0, 270, 90};
        const float a = kTurn[way] * kPi / 180, c = std::cos(a), s = std::sin(a);
        auto at = [&](float along, float across) {
            return P{0.5f + along * c - across * s, 0.5f + along * s + across * c};
        };
        p.shape({at(0.385f, 0), at(0.23f, -0.15f), at(0.23f, 0.15f)}, kInk);
        const P mid = at(-0.07f, 0);
        p.letters(code < 104 ? "L" : "R", mid.x, mid.y, 0.3f, 0.075f, kInk);
        break;
    }
    case Form::Cross: {
        constexpr float kArm = 0.165f, kEnd = 0.45f;
        auto cross = [&](float arm, float end, uint32_t colour) {
            p.fill([=](float x, float y) {
                const float ax = std::abs(x - 0.5f), ay = std::abs(y - 0.5f);
                return std::min(std::max(ax - arm, ay - end), std::max(ay - arm, ax - end));
            }, colour);
        };
        cross(kArm + 0.045f, kEnd + 0.045f, kRing);
        cross(kArm, kEnd, kFace);
        const float e = kEnd - 0.03f, w = kArm - 0.03f;
        switch (code) {
        case 12: p.box(0.5f - w, 0.5f - e, 0.5f + w, 0.5f - w, 0.02f, 0.02f, kInk); break;
        case 13: p.box(0.5f - w, 0.5f + w, 0.5f + w, 0.5f + e, 0.02f, 0.02f, kInk); break;
        case 14: p.box(0.5f - e, 0.5f - w, 0.5f - w, 0.5f + w, 0.02f, 0.02f, kInk); break;
        default: p.box(0.5f + w, 0.5f - w, 0.5f + e, 0.5f + w, 0.02f, 0.02f, kInk); break;
        }
        break;
    }
    case Form::Shoulder:
        p.box(0.02f, 0.14f, width - 0.02f, 0.86f, 0.24f, 0.24f, kRing);
        p.box(0.075f, 0.195f, width - 0.075f, 0.805f, 0.19f, 0.19f, kFace);
        p.letters(label.c_str(), width / 2, 0.5f, 0.35f, 0.085f, kInk);
        break;
    case Form::Trigger:
        p.box(0.02f, 0.04f, width - 0.02f, 0.94f, 0.42f, 0.12f, kRing);
        p.box(0.075f, 0.095f, width - 0.075f, 0.885f, 0.37f, 0.07f, kFace);
        p.letters(label.c_str(), width / 2, 0.54f, 0.35f, 0.085f, kInk);
        break;
    case Form::None: break;
    }
    return p.take();
}

}  // namespace

bool nds_pad_symbol_known(int code, NdsPadStyle) { return form_of(code) != Form::None; }

int nds_pad_code_from_label(const std::string& label, NdsPadStyle style) {
    if (label.empty()) return 0;
    for (int code = 1; code < NdsInputActions::kPadCodes; ++code)
        if (!nds_pad_code_name(code).empty() && nds_pad_code_label(code, style) == label)
            return code;
    return 0;
}

std::string nds_pad_symbol_text(int code, NdsPadStyle style) {
    if (!nds_pad_symbol_known(code, style)) return nds_pad_code_label(code, style);
    const int c = kFirstChar + static_cast<int>(style) * kPerStyle + code;
    return {static_cast<char>(0xE0 | c >> 12), static_cast<char>(0x80 | (c >> 6 & 63)),
            static_cast<char>(0x80 | (c & 63))};
}

bool nds_pad_symbol_char(int c) {
    return c >= kFirstChar && c < kFirstChar + kStyles * kPerStyle &&
           form_of((c - kFirstChar) % kPerStyle) != Form::None;
}

const NdsPadSymbol& nds_pad_symbol(int code, NdsPadStyle style, int height) {
    static std::map<std::tuple<int, int, int>, NdsPadSymbol> made;
    height = std::clamp(height, 4, 512);
    if (made.size() > 256) made.clear();
    NdsPadSymbol& s = made[{code, static_cast<int>(style), height}];
    if (s.pixels.empty() && nds_pad_symbol_known(code, style)) s = draw(code, style, height);
    return s;
}

const NdsPadSymbol& nds_pad_symbol_of_char(int c, int height) {
    return nds_pad_symbol((c - kFirstChar) % kPerStyle,
                          static_cast<NdsPadStyle>((c - kFirstChar) / kPerStyle), height);
}

float nds_pad_symbol_width(int c) { return width_of((c - kFirstChar) % kPerStyle); }
