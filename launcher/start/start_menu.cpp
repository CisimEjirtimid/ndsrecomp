#include "start_menu.h"

#include <algorithm>
#include <tuple>

#include "ui_canvas.h"

namespace start {
namespace {

constexpr uint32_t kGood = 0xFF8FBF7Fu, kBad = 0xFFE07B6Au;

uint32_t tone_color(Item::Tone tone) {
    return tone == Item::Good ? kGood : tone == Item::Bad ? kBad : ui::kDim;
}

}  // namespace

Menu::Menu() = default;
Menu::~Menu() = default;

bool Menu::init(const std::string& font, const std::string& bold_font) {
    regular_ = std::make_unique<UiFont>();
    bold_ = std::make_unique<UiFont>();
    return regular_->load(font) && bold_->load(bold_font);
}

void Menu::set_page(Page page, bool keep) {
    page_ = std::move(page);
    dirty_ = true;
    if (!keep) {
        selected_ = page_.selected;
        scroll_ = std::max(0, selected_ - 2);
    }
    selected_ = std::clamp(selected_, 0, std::max(0, static_cast<int>(page_.items.size()) - 1));
    if (!page_.items.empty() && !page_.items[selected_].enabled) move(1);
}

void Menu::set_picture(std::vector<uint32_t> pixels, int w, int h, std::string caption) {
    picture_ = std::move(pixels);
    picture_w_ = w;
    picture_h_ = h;
    caption_ = std::move(caption);
    dirty_ = true;
}

void Menu::move(int by) {
    const int n = static_cast<int>(page_.items.size());
    for (int i = 0, at = selected_; i < n; ++i) {
        at = (at + by + n) % n;
        if (!page_.items[at].enabled) continue;
        selected_ = at;
        break;
    }
    if (selected_ < scroll_) scroll_ = selected_;
    if (selected_ >= scroll_ + shown_) scroll_ = selected_ - shown_ + 1;
    dirty_ = true;
}

void Menu::input(Input in) {
    if (in == Input::Up) move(-1);
    if (in == Input::Down) move(1);
    if (in == Input::PageUp || in == Input::PageDown) {
        // To the list's ends, not around them.
        const int n = static_cast<int>(page_.items.size()), from = selected_;
        const int by = in == Input::PageUp ? -1 : 1;
        for (int i = 0; i < shown_ && selected_ + by >= 0 && selected_ + by < n; ++i) move(by);
        if ((selected_ - from) * by < 0) selected_ = from;
    }
    if (in == Input::Back) action_ = kBack;
    if (in == Input::Accept && selected_ < static_cast<int>(page_.items.size()) &&
        page_.items[selected_].enabled)
        action_ = page_.items[selected_].id;
}

void Menu::type(const std::string& text) {
    if (!page_.entry) return;
    std::string v = page_.replace ? std::string() : page_.value;
    auto length = [&] {
        return std::count_if(v.begin(), v.end(), [](char ch) { return (ch & 0xC0) != 0x80; });
    };
    bool typed = false;
    const char* p = text.c_str();
    for (const char* from = p; const int cp = ui::decode_utf8(&p); from = p) {
        if (cp < 0x20 || (cp == ' ' && v.empty()) || (!page_.secret && !regular_->has(cp)) ||
            length() >= page_.limit)
            continue;
        v.append(from, p);
        typed = true;
    }
    if (!typed) return;
    page_.value = std::move(v);
    page_.replace = false;
    dirty_ = true;
}

void Menu::erase() {
    if (!page_.entry) return;
    std::string& v = page_.value;
    if (page_.replace) v.clear();
    while (!v.empty() && (v.back() & 0xC0) == 0x80) v.pop_back();
    if (!v.empty()) v.pop_back();
    page_.replace = false;
    dirty_ = true;
}

int Menu::hit(float x, float y) const {
    for (const Hit& h : hits_)
        if (x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h) return h.index;
    return -1;
}

void Menu::pointer_move(float x, float y) {
    const int at = hit(x, y);
    over_ = at >= 0 && page_.items[at].enabled;
    if (at < 0 || at == selected_ || !page_.items[at].enabled) return;
    selected_ = at;
    dirty_ = true;
}

void Menu::pointer_down() {
    if (over_) input(Input::Accept);
    over_ = false;
}

void Menu::wheel(float notches) {
    const int last = std::max(0, static_cast<int>(page_.items.size()) - shown_);
    const int to = std::clamp(scroll_ + (notches > 0 ? -1 : 1), 0, last);
    if (to == scroll_) return;
    scroll_ = to;
    dirty_ = true;
}

void Menu::set_pad(bool pad, NdsPadStyle style) {
    if (pad == pad_ && (!pad || style == pad_style_)) return;
    pad_ = pad;
    pad_style_ = style;
    dirty_ = true;
}

int Menu::take_action() {
    const int a = action_;
    action_ = 0;
    return a;
}

std::vector<std::string> Menu::wrap(const std::string& text, float size, float width) const {
    std::vector<std::string> lines;
    std::string line;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find(' ', at);
        if (end == std::string::npos) end = text.size();
        const std::string word = text.substr(at, end - at);
        at = end + 1;
        const std::string longer = line.empty() ? word : line + " " + word;
        if (!line.empty() && regular_->measure(longer, size) > width) {
            lines.push_back(line);
            line = word;
        } else {
            line = longer;
        }
    }
    if (!line.empty()) lines.push_back(line);
    return lines;
}

void Menu::draw_checks(UiCanvas& c, float left, float width, int h, float u) {
    const float x = left + 48 * u, room = width - 96 * u, line = 62 * u, mark = 22 * u;
    float y = (h - line * page_.checks.size() - 50 * u) / 2;
    c.text(*bold_, page_.checks_title, x, y, 23 * u, ui::kText, room);
    y += 54 * u;
    for (const Check& check : page_.checks) {
        // A ring, filled and ticked once it is there.
        const float cy = y + 2 * u, t = 2 * u;
        c.rect(x, cy - mark / 2, mark, mark, check.done ? kGood : ui::kFaint, mark / 2);
        if (!check.done) {
            c.rect(x + t, cy - mark / 2 + t, mark - 2 * t, mark - 2 * t, ui::kSide, mark / 2);
        } else {
            const float dot = 2.6f * u;
            const auto stroke = [&](float x0, float y0, float x1, float y1) {
                for (int i = 0; i <= 24; ++i)
                    c.rect(x + (x0 + (x1 - x0) * i / 24) * mark - dot / 2,
                           cy + (y0 + (y1 - y0) * i / 24 - 0.5f) * mark - dot / 2, dot, dot,
                           ui::kSide, dot / 2);
            };
            stroke(0.28f, 0.53f, 0.44f, 0.68f);
            stroke(0.44f, 0.68f, 0.73f, 0.35f);
        }
        const float tx = x + mark + 16 * u, tr = room - mark - 16 * u;
        c.text(*bold_, check.label, tx, y - 9 * u, 20 * u, ui::kText, tr);
        c.text(*regular_, check.detail, tx, y + 14 * u, 17 * u,
               check.done ? kGood : ui::kDim, tr);
        y += line;
    }
}

const std::vector<uint32_t>& Menu::render(int w, int h) {
    dirty_ = false;
    surface_.assign(static_cast<size_t>(w) * h, 0xFF101217u);
    UiCanvas c{surface_.data(), w, h};
    // One unit is a pixel of a window 1100 x 700.
    const float u = std::min(w / 1100.0f, h / 700.0f);
    const float panel = std::max(w * 0.5f, 560 * u);
    const float beside = w - panel, margin = 28 * u;
    const bool checks = !page_.checks.empty();
    // With nothing to show beside it the page is in the middle.
    const bool alone = !checks && !page_.gallery && picture_.empty();
    const float left = alone ? beside / 2 : 0;
    // Whole, over itself large and dark; else it fills the space.
    const float pw = beside - 2 * margin,
                ph = picture_.empty() ? pw * 9 / 16
                                      : std::min(pw * picture_h_ / picture_w_, h - 160 * u),
                py = (h - ph) / 2;
    if (!picture_.empty() && !checks)
        c.picture(picture_, picture_w_, picture_h_, panel, 0, beside, static_cast<float>(h),
                  page_.gallery ? 0.18f : 0.8f);
    if (page_.gallery) {
        if (picture_.empty()) {
            c.rect(panel + margin, py, pw, ph, ui::kEmpty, 6 * u);
            const std::string none = "No picture until it is played once";
            c.text(*regular_, none, panel + (beside - regular_->measure(none, 18 * u)) / 2,
                   h / 2.0f, 18 * u, ui::kDim);
        } else {
            c.picture(picture_, picture_w_, picture_h_, panel + margin, py, pw, ph, 1.0f);
        }
        c.text(*bold_, caption_, panel + (beside - std::min(bold_->measure(caption_, 21 * u), pw)) / 2,
               py + ph + 30 * u, 21 * u, ui::kText, pw);
    }
    c.rect(0, 0, alone ? static_cast<float>(w) : panel, static_cast<float>(h), 0xFF171A20u);
    if (checks) draw_checks(c, panel, beside, h, u);

    const float x = left + 44 * u, room = panel - 88 * u;
    float y = 62 * u;
    c.text(*bold_, page_.title, x, y, 34 * u, ui::kText, room);
    y += 42 * u;
    for (const std::string& line : wrap(page_.text, 20 * u, room)) {
        c.text(*regular_, line, x, y, 20 * u, page_.text_tone == Item::Plain
                                                  ? ui::kDim : tone_color(page_.text_tone), room);
        y += 27 * u;
    }
    y += 16 * u;
    if (page_.entry) {
        const float bh = 50 * u, cy = y + bh / 2, size = 24 * u;
        c.rect(x - 16 * u, y, room + 32 * u, bh, ui::kEmpty, 8 * u);
        c.rect(x - 16 * u, y + bh - 2 * u, room + 32 * u, 2 * u, ui::kAccent);
        std::string shown = page_.value;
        if (page_.secret) {
            shown.clear();
            for (const char ch : page_.value)
                if ((ch & 0xC0) != 0x80) shown += "\xE2\x80\xA2";
        }
        const float tw = std::min(regular_->measure(shown, size), room);
        if (page_.replace) c.rect(x - 3 * u, cy - 15 * u, tw + 6 * u, 30 * u, ui::kControlOn, 3 * u);
        c.text(*regular_, shown, x, cy, size, ui::kText, room);
        if (!page_.replace) c.rect(x + tw + 2 * u, cy - 14 * u, 2 * u, 28 * u, ui::kAccent);
        y += bh + 16 * u;
    }

    const std::vector<std::string> note = wrap(page_.note, 17 * u, room);
    const float foot = 52 * u;
    const float end = h - foot - (note.empty() ? 0 : 22 * u * note.size() + 14 * u);
    hits_.clear();
    const int n = static_cast<int>(page_.items.size());
    const bool details = std::any_of(page_.items.begin(), page_.items.end(),
                                     [](const Item& i) { return !i.detail.empty(); });
    // A little closer when that shows them all; else room to say how many more.
    float line = (details ? 70 : 54) * u;
    if (n * line > end - y) {
        const float fits = (end - y) / n;
        line = fits >= (details ? 54 : 48) * u ? fits : (details ? 60 : 48) * u;
    }
    const bool all = n * line <= end - y + 1;
    shown_ = all ? std::max(n, 1) : std::max(1, static_cast<int>((end - y - 16 * u) / line));
    scroll_ = std::clamp(scroll_, 0, std::max(0, n - shown_));
    for (int i = scroll_; i < std::min(n, scroll_ + shown_); ++i) {
        const Item& item = page_.items[i];
        const bool on = i == selected_ && item.enabled;
        const float bh = line - 8 * u, bx = x - 16 * u, bw = room + 32 * u;
        hits_.push_back({i, bx, y, bw, bh});
        if (on) {
            c.rect(bx, y, bw, bh, ui::kSelected, 8 * u);
            c.rect(bx, y + 12 * u, 4 * u, bh - 24 * u, ui::kAccent, 2 * u);
        }
        const bool two = !item.detail.empty();
        c.text(*bold_, item.label, x, y + (two ? bh * 0.33f : bh / 2), 23 * u,
               item.enabled ? ui::kText : ui::kFaint, room);
        if (two)
            c.text(*regular_, item.detail, x, y + bh * 0.72f, 17 * u, tone_color(item.tone), room);
        y += line;
    }
    if (scroll_ + shown_ < n)
        c.text(*regular_, "\xE2\x80\xA6 " + std::to_string(n - scroll_ - shown_) + " more", x,
               y + 6 * u, 17 * u, ui::kFaint, room);

    float ny = h - foot - 22 * u * note.size() + 4 * u;
    for (const std::string& l : note) {
        c.text(*regular_, l, x, ny, 17 * u, ui::kDim, room);
        ny += 22 * u;
    }
    // What the buttons or keys do, as in the runner's menu.
    float hx = x;
    for (const auto& [button, key, what] :
         {std::tuple{1, "Enter", "select"}, std::tuple{2, "Esc", "back"}}) {
        const float hy = h - 28 * u;
        if (pad_) hx = c.text(*regular_, nds_pad_symbol_text(button, pad_style_), hx, hy, 18 * u, ui::kText);
        else hx += c.key_cap(*bold_, key, hx, hy, 16 * u);
        hx = c.text(*regular_, what, hx + 7 * u, hy, 16 * u, ui::kDim) + 24 * u;
    }
    if (!page_.gallery && !checks && !picture_.empty() && !caption_.empty()) {
        const float tw = regular_->measure(caption_, 18 * u);
        c.rect(panel + 20 * u, h - 56 * u, tw + 28 * u, 36 * u, 0xC0101217u, 6 * u);
        c.text(*regular_, caption_, panel + 34 * u, h - 38 * u, 18 * u, ui::kText);
    }
    return surface_;
}

}  // namespace start
