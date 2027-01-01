#include "host_menu.h"

#include "ui_canvas.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace ui;

namespace {

constexpr int kColumns = 4;

uint32_t with_alpha(uint32_t c, float a) {
    return (c & 0xFFFFFFu) | (static_cast<uint32_t>((c >> 24) * a + 0.5f) << 24);
}

}  // namespace

HostMenu::HostMenu() = default;
HostMenu::~HostMenu() = default;

bool HostMenu::init(const RecompRuntimeUiConfig* config, const std::string& font,
                    const std::string& bold_font) {
    config_ = config;
    regular_ = std::make_unique<Font>();
    bold_ = std::make_unique<Font>();
    if (!config || !regular_->load(font)) return false;
    if (!bold_->load(bold_font)) {
        bold_ = std::make_unique<Font>();
        if (!bold_->load(font)) return false;
    }
    rebuild_entries();
    return true;
}

void HostMenu::enable_states(bool on) {
    states_ = on;
    if (config_) rebuild_entries();
}

void HostMenu::enable_chapters(bool on) {
    chapters_ = on;
    if (config_) rebuild_entries();
}

// The first action leads the list ("Resume game"), the others end it; the
// savestate pages come right after it, then a page per section.
void HostMenu::rebuild_entries() {
    entries_.clear();
    std::vector<Entry> sections, actions;
    for (size_t i = 0; i < config_->item_count; ++i) {
        const RecompRuntimeUiItem& item = config_->items[i];
        if (item.type == RECOMP_RUNTIME_UI_TEXT) continue;
        if (item.type == RECOMP_RUNTIME_UI_ACTION) {
            actions.push_back({Entry::Action, &item, item.label, {}});
            continue;
        }
        if (!enabled(&item)) continue;  // shown once it applies
        auto it = std::find_if(sections.begin(), sections.end(),
                               [&](const Entry& e) { return e.label == item.section; });
        if (it == sections.end())
            it = sections.insert(sections.end(), {Entry::Section, nullptr, item.section, {}});
        it->rows.push_back(&item);
    }
    if (!actions.empty()) entries_.push_back(actions.front());
    if (states_) {
        entries_.push_back({Entry::LoadPage, nullptr, "Load state", {}});
        entries_.push_back({Entry::SavePage, nullptr, "Save state", {}});
        if (chapters_) entries_.push_back({Entry::Chapters, nullptr, "Chapters", {}});
    }
    if (!achievements_.empty())
        entries_.push_back({Entry::Achievements, nullptr, "Achievements", {}});
    if (!account_label_.empty())
        entries_.push_back({Entry::Account, nullptr, account_label_, {}});
    entries_.insert(entries_.end(), sections.begin(), sections.end());
    if (!bindings_.empty()) entries_.push_back({Entry::Controls, nullptr, "Controls", {}});
    if (actions.size() > 1)
        entries_.insert(entries_.end(), actions.begin() + 1, actions.end());
    entry_ = 0;
    row_ = 0;
    dirty_ = true;
}

void HostMenu::refresh_entries() {
    const std::string page = entries_.empty() ? "" : entries_[entry_].label;
    const RecompRuntimeUiItem* item = nullptr;
    if (in_page_ && entries_[entry_].kind == Entry::Section) item = entries_[entry_].rows[row_];
    const int row = row_;
    rebuild_entries();
    for (int i = 0; i < static_cast<int>(entries_.size()); ++i)
        if (entries_[i].label == page) entry_ = i;
    row_ = std::clamp(row, 0, std::max(0, rows_on_page() - 1));
    if (item)
        for (int i = 0; i < rows_on_page(); ++i)
            if (entries_[entry_].rows[i] == item) row_ = i;
}

void HostMenu::set_slots(std::vector<HostMenuSlot> slots) {
    slots_ = std::move(slots);
    row_ = std::clamp(row_, 0, std::max(0, rows_on_page() - 1));
    if (!entries_.empty() && card_page())
        for (const auto list = cards(); row_ > 0 && !list[row_];) --row_;
    dirty_ = true;
}

void HostMenu::set_bindings(std::vector<HostMenuBinding> bindings) {
    const bool pages = bindings.empty() != bindings_.empty();
    // A section's actions together, in whatever order they were given; a
    // request names one by its place in that order.
    bindings_.clear();
    for (size_t i = 0; i < bindings.size(); ++i) {
        bindings[i].index = static_cast<unsigned>(i);
        auto at = bindings_.end();
        while (at != bindings_.begin() && (at - 1)->section != bindings[i].section) --at;
        bindings_.insert(at == bindings_.begin() ? bindings_.end() : at, std::move(bindings[i]));
    }
    if (pages && config_) refresh_entries();
    dirty_ = true;
}

void HostMenu::set_achievements(std::vector<HostMenuAchievement> achievements) {
    const bool pages = achievements.empty() != achievements_.empty();
    achievements_ = std::move(achievements);
    if (pages && config_) refresh_entries();
    dirty_ = true;
}

void HostMenu::set_account(const std::string& label, const std::string& status,
                           std::vector<HostMenuAchievement> achievements) {
    const bool pages = label != account_label_;
    account_label_ = label;
    account_status_ = status;
    account_ = std::move(achievements);
    if (pages && config_) refresh_entries();
    row_ = std::clamp(row_, 0, std::max(0, rows_on_page() - 1));
    dirty_ = true;
}

void HostMenu::set_capturing(bool on) {
    capturing_ = on;
    dirty_ = true;
}

// The line of the Controls page a row is on; the last row resets them all.
int HostMenu::control_line(int row) const {
    int line = 0;
    for (int i = 0; i <= row && i < static_cast<int>(bindings_.size()); ++i) {
        if (i == 0 || bindings_[i].section != bindings_[i - 1].section) ++line;
        if (i < row) ++line;
    }
    return line;
}

void HostMenu::run_cell() {
    dirty_ = true;
    if (row_ == static_cast<int>(bindings_.size())) {
        if (confirm("reset")) request_ = {HostMenuRequest::ResetBindings, 0, 0};
        return;
    }
    request_ = {HostMenuRequest::Bind, bindings_[row_].index, column_};
}

void HostMenu::open() {
    rebuild_entries();
    open_ = true;
    in_page_ = capturing_ = false;
    entry_ = row_ = scroll_ = column_ = 0;
    confirm_.clear();
    dragging_ = -1;
    dirty_ = true;
}

void HostMenu::close() {
    open_ = capturing_ = false;
    dragging_ = -1;
    confirm_.clear();
}

bool HostMenu::card_page() const {
    const auto kind = entries_[entry_].kind;
    return kind == Entry::LoadPage || kind == Entry::SavePage || kind == Entry::Chapters;
}

std::vector<const HostMenuSlot*> HostMenu::cards() const {
    std::vector<const HostMenuSlot*> out;
    if (entries_[entry_].kind == Entry::Chapters) {
        for (const HostMenuSlot& s : slots_)
            if (s.chapter && s.own_line && s.exists) out.push_back(&s);
        while (out.size() % kColumns) out.push_back(nullptr);
        for (const HostMenuSlot& s : slots_)
            if (s.chapter && !s.own_line && s.exists) out.push_back(&s);
        return out;
    }
    const bool save = entries_[entry_].kind == Entry::SavePage;
    // The runner's own states (autosave, before the last load) fill a line of
    // their own, so the numbered ones keep their places; null is a gap.
    if (!save) {
        for (const HostMenuSlot& s : slots_)
            if (!s.save_target && !s.chapter && s.exists) out.push_back(&s);
        while (out.size() % kColumns) out.push_back(nullptr);
    }
    for (const HostMenuSlot& s : slots_)
        if (s.save_target && !s.chapter) out.push_back(&s);
    return out;
}

int HostMenu::rows_on_page() const {
    if (entries_.empty()) return 0;
    const Entry& e = entries_[entry_];
    if (e.kind == Entry::Section) return static_cast<int>(e.rows.size());
    if (e.kind == Entry::Action) return 0;
    if (e.kind == Entry::Controls) return static_cast<int>(bindings_.size()) + 1;
    if (reading(e)) return static_cast<int>(achievements_of(e).size());
    return static_cast<int>(cards().size());
}

bool HostMenu::enabled(const RecompRuntimeUiItem* item) const {
    return !config_->callbacks.is_enabled ||
           config_->callbacks.is_enabled(config_->callbacks.context, item);
}

int HostMenu::value(const RecompRuntimeUiItem* item) const {
    int v = item->minimum;
    if (config_->callbacks.get_value)
        config_->callbacks.get_value(config_->callbacks.context, item, &v);
    return v;
}

void HostMenu::set_value(const RecompRuntimeUiItem* item, int v) {
    dirty_ = true;
    if (!enabled(item) || !config_->callbacks.set_value || v == value(item)) return;
    if (config_->callbacks.set_value(config_->callbacks.context, item, v) &&
        config_->callbacks.save)
        config_->callbacks.save(config_->callbacks.context);
    refresh_entries();
}

void HostMenu::step(const RecompRuntimeUiItem* item, int direction, bool wrap) {
    if (item->type == RECOMP_RUNTIME_UI_BOOL) {
        set_value(item, value(item) ? 0 : 1);
        return;
    }
    if (item->type == RECOMP_RUNTIME_UI_CHOICE) {
        const int n = static_cast<int>(item->choice_count);
        int at = value(item) - item->minimum;
        if (item->choice_values) {
            at = 0;
            for (int i = 0; i < n; ++i)
                if (item->choice_values[i] == value(item)) at = i;
        }
        at += direction;
        if (wrap) at = (at + n) % n;
        if (at < 0 || at >= n) return;
        set_value(item, item->choice_values ? item->choice_values[at] : item->minimum + at);
        return;
    }
    set_value(item, std::clamp(value(item) + direction * std::max(1, item->step),
                               item->minimum, item->maximum));
}

std::string HostMenu::value_text(const RecompRuntimeUiItem* item) const {
    const int v = value(item);
    if (item->type == RECOMP_RUNTIME_UI_BOOL) return v ? "On" : "Off";
    if (item->type == RECOMP_RUNTIME_UI_CHOICE) {
        for (size_t i = 0; i < item->choice_count; ++i)
            if ((item->choice_values ? item->choice_values[i]
                                     : item->minimum + static_cast<int>(i)) == v)
                return item->choices[i];
        return std::to_string(v);
    }
    return std::to_string(v);
}

// True on the second press of the same thing.
bool HostMenu::confirm(const std::string& key) {
    dirty_ = true;
    if (confirm_ == key) {
        confirm_.clear();
        return true;
    }
    confirm_ = key;
    return false;
}

void HostMenu::select_entry(int index) {
    index = std::clamp(index, 0, static_cast<int>(entries_.size()) - 1);
    if (index == entry_) return;
    entry_ = index;
    row_ = scroll_ = 0;
    confirm_.clear();
    dirty_ = true;
}

void HostMenu::activate_entry() {
    Entry& e = entries_[entry_];
    if (e.kind != Entry::Action) {
        if (rows_on_page() > 0) in_page_ = true;
        confirm_.clear();
        dirty_ = true;
        return;
    }
    // Leaving the game asks twice; the first entry only returns to it.
    if (entry_ != 0 && !confirm(e.label)) return;
    if (config_->callbacks.run_action)
        config_->callbacks.run_action(config_->callbacks.context, e.item);
}

void HostMenu::activate_row() {
    const Entry& e = entries_[entry_];
    if (e.kind == Entry::Section) step(e.rows[row_], 1, true);
    else if (e.kind == Entry::Controls) run_cell();
    else if (!reading(e)) run_card();
}

void HostMenu::run_card() {
    const auto list = cards();
    if (row_ < 0 || row_ >= static_cast<int>(list.size())) return;
    if (!list[row_]) return;
    const HostMenuSlot& s = *list[row_];
    dirty_ = true;
    if (entries_[entry_].kind != Entry::SavePage) {
        if (s.exists) request_ = {HostMenuRequest::Load, s.slot, 0};
        confirm_.clear();
        return;
    }
    if (s.exists && !confirm("save" + std::to_string(s.slot))) return;
    request_ = {HostMenuRequest::Save, s.slot, 0};
}

void HostMenu::remove() {
    if (!in_page_ || entries_[entry_].kind == Entry::Section ||
        reading(entries_[entry_]))
        return;
    if (entries_[entry_].kind == Entry::Controls) {
        if (row_ < static_cast<int>(bindings_.size()))
            request_ = {HostMenuRequest::Unbind, bindings_[row_].index, column_};
        return;
    }
    const auto list = cards();
    if (row_ >= static_cast<int>(list.size()) || !list[row_] || !list[row_]->exists) return;
    if (confirm("delete" + std::to_string(list[row_]->slot)))
        request_ = {HostMenuRequest::Delete, list[row_]->slot, 0};
}

HostMenuRequest HostMenu::take_request() {
    const HostMenuRequest r = request_;
    request_ = {};
    return r;
}

void HostMenu::set_pad(bool pad) {
    if (pad != pad_) dirty_ = true;
    pad_ = pad;
}

void HostMenu::set_pad_style(NdsPadStyle style) {
    if (style != pad_style_) dirty_ = true;
    pad_style_ = style;
}

void HostMenu::page(int direction) {
    const int n = static_cast<int>(entries_.size());
    int at = entry_;
    // Skip the actions: they have no page.
    do at = (at + direction + n) % n;
    while (entries_[at].kind == Entry::Action && at != entry_);
    select_entry(at);
    in_page_ = rows_on_page() > 0;
}

void HostMenu::keep_selection_visible() {
    if (entries_[entry_].kind == Entry::Controls) {
        const int line = control_line(row_);
        // With its section's heading.
        const bool first = row_ == 0 || (row_ < static_cast<int>(bindings_.size()) &&
                                         bindings_[row_].section != bindings_[row_ - 1].section);
        if (line - (first ? 1 : 0) < scroll_) scroll_ = line - (first ? 1 : 0);
        if (line >= scroll_ + lines_shown_) scroll_ = line - lines_shown_ + 1;
        return;
    }
    if (reading(entries_[entry_])) {
        scroll_ = std::clamp(scroll_, row_ - lines_shown_ + 1, row_);
        return;
    }
    const int line = row_ / kColumns;
    if (line < scroll_) scroll_ = line;
    if (line >= scroll_ + card_rows_shown_) scroll_ = line - card_rows_shown_ + 1;
}

bool HostMenu::input(RecompRuntimeUiInput in, bool pressed, bool repeat) {
    if (!open_) {
        if (in != RECOMP_RUNTIME_UI_INPUT_TOGGLE) return false;
        if (pressed && !repeat) open();
        return pressed;
    }
    if (!pressed) return true;
    dirty_ = true;
    const bool grid = card_page();
    const bool controls = entries_[entry_].kind == Entry::Controls;
    const bool list = reading(entries_[entry_]);
    const int count = rows_on_page();
    const int entries = static_cast<int>(entries_.size()) - 1;  // the last one
    auto move = [&](int to) {
        if (to < 0 || to >= count) return;
        if (grid) {
            // Places without a card: the last one of that line.
            const auto places = cards();
            const int line = to / kColumns;
            while (to >= 0 && !places[to]) --to;
            if (to < 0 || to / kColumns != line) return;
        }
        row_ = to;
        confirm_.clear();
        if (grid || controls || list) keep_selection_visible();
    };
    switch (in) {
    case RECOMP_RUNTIME_UI_INPUT_TOGGLE:
        if (!repeat) close();
        break;
    case RECOMP_RUNTIME_UI_INPUT_BACK:
        if (repeat) break;
        if (!confirm_.empty()) confirm_.clear();
        else if (in_page_) in_page_ = false;
        else close();
        break;
    case RECOMP_RUNTIME_UI_INPUT_UP:
        if (!in_page_) select_entry(entry_ == 0 && !repeat ? entries : entry_ - 1);
        else move(row_ - (grid ? kColumns : 1));
        break;
    case RECOMP_RUNTIME_UI_INPUT_DOWN:
        if (!in_page_) select_entry(entry_ == entries && !repeat ? 0 : entry_ + 1);
        else if (grid && row_ + kColumns >= count && row_ / kColumns < (count - 1) / kColumns)
            move(count - 1);
        else move(row_ + (grid ? kColumns : 1));
        break;
    case RECOMP_RUNTIME_UI_INPUT_LEFT:
        if (!in_page_) break;
        if (controls) {
            if (column_ == 0) in_page_ = false;
            else --column_;
        } else if (list) in_page_ = false;
        else if (!grid) step(entries_[entry_].rows[row_], -1, false);
        else if (row_ % kColumns == 0) in_page_ = false;
        else move(row_ - 1);
        break;
    case RECOMP_RUNTIME_UI_INPUT_RIGHT:
        if (!in_page_) {
            if (count > 0) in_page_ = true;
        } else if (controls) {
            column_ = std::min(column_ + 1, 3);
        } else if (list) break;
        else if (!grid) step(entries_[entry_].rows[row_], 1, false);
        else if (row_ % kColumns < kColumns - 1) move(row_ + 1);
        break;
    case RECOMP_RUNTIME_UI_INPUT_ACCEPT:
        if (repeat) break;
        if (in_page_) activate_row();
        else activate_entry();
        break;
    }
    return true;
}

const HostMenu::Hit* HostMenu::hit(float x, float y) const {
    // The controls of a row are listed after the row.
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it)
        if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h) return &*it;
    return nullptr;
}

void HostMenu::slide(const Hit& slider, float x) {
    const RecompRuntimeUiItem* item = entries_[entry_].rows[slider.index];
    const float t = std::clamp((x - slider.x) / slider.w, 0.0f, 1.0f);
    const int unit = std::max(1, item->step);
    const int steps = static_cast<int>(
        std::lround(t * static_cast<float>(item->maximum - item->minimum) / unit));
    set_value(item, std::min(item->maximum, item->minimum + steps * unit));
}

void HostMenu::pointer_move(float x, float y) {
    if (!open_) return;
    set_pad(false);
    const float px = x - panel_x_, py = y - panel_y_;
    const Hit* before = hit(mouse_x_, mouse_y_);
    mouse_x_ = px;
    mouse_y_ = py;
    if (dragging_ >= 0) {
        for (const Hit& h : hits_)
            if (h.kind == Hit::Slider && h.index == dragging_) {
                slide(Hit(h), px);
                break;
            }
        return;
    }
    if (hit(px, py) != before) dirty_ = true;
}

void HostMenu::pointer_button(bool down) {
    if (!open_) return;
    if (!down) {
        dragging_ = -1;
        return;
    }
    const Hit* found = hit(mouse_x_, mouse_y_);
    dirty_ = true;
    if (!found) {
        confirm_.clear();
        // Beside the panel: back to the game.
        if (mouse_x_ < 0 || mouse_y_ < 0 || mouse_x_ >= panel_w_ || mouse_y_ >= panel_h_) close();
        return;
    }
    const Hit h = *found;
    if (h.kind == Hit::SideEntry) {
        select_entry(h.index);
        in_page_ = false;
        activate_entry();
        return;
    }
    in_page_ = true;
    if (row_ != h.index) confirm_.clear();
    row_ = h.index;
    switch (h.kind) {
    case Hit::Less: step(entries_[entry_].rows[row_], -1, true); break;
    case Hit::More: step(entries_[entry_].rows[row_], 1, true); break;
    case Hit::Slider: dragging_ = h.index; slide(h, mouse_x_); break;
    case Hit::Card: activate_row(); break;
    case Hit::Cell:
        column_ = h.column;
        run_cell();
        break;
    case Hit::Row:
        if (entries_[entry_].kind == Entry::Section &&
            entries_[entry_].rows[row_]->type == RECOMP_RUNTIME_UI_BOOL) activate_row();
        break;
    default: break;
    }
}

void HostMenu::wheel(float notches) {
    if (!open_) return;
    const Entry::Kind kind = entries_[entry_].kind;
    if (kind == Entry::Controls) {
        const int lines = control_line(static_cast<int>(bindings_.size())) + 1;
        scroll_ = std::clamp(scroll_ + (notches < 0 ? 3 : -3), 0,
                             std::max(0, lines - lines_shown_));
        dirty_ = true;
        return;
    }
    if (kind == Entry::Achievements || kind == Entry::Account) {
        scroll_ = std::clamp(scroll_ + (notches < 0 ? 2 : -2), 0,
                             std::max(0, rows_on_page() - lines_shown_));
        dirty_ = true;
        return;
    }
    if (!card_page()) return;
    const int lines = (rows_on_page() + kColumns - 1) / kColumns;
    scroll_ = std::clamp(scroll_ + (notches < 0 ? 1 : -1), 0,
                         std::max(0, lines - card_rows_shown_));
    dirty_ = true;
}

HostMenu::Surface HostMenu::render(int window_w, int window_h) {
    if (!open_ || window_w < 64 || window_h < 64) return {};
    if (window_w != window_w_ || window_h != window_h_) {
        window_w_ = window_w;
        window_h_ = window_h;
        panel_h_ = static_cast<int>(window_h * 0.86f);
        panel_w_ = static_cast<int>(std::min(window_w * 0.92f, panel_h_ * 1.5f));
        panel_x_ = (window_w - panel_w_) / 2;
        panel_y_ = (window_h - panel_h_) / 2;
        dirty_ = true;
    }
    const bool changed = dirty_;
    if (dirty_) {
        surface_.assign(static_cast<size_t>(panel_w_) * panel_h_, 0u);
        Canvas c{surface_.data(), panel_w_, panel_h_};
        draw(c);
        dirty_ = false;
    }
    return {panel_x_, panel_y_, panel_w_, panel_h_, surface_.data(), changed};
}

void HostMenu::draw(Canvas& c) {
    hits_.clear();
    // One unit is a pixel of a panel 1230 x 820.
    const float u = std::min(panel_h_ / 820.0f, panel_w_ / 1230.0f);
    const float w = static_cast<float>(panel_w_), h = static_cast<float>(panel_h_);
    const float side = 270 * u, radius = 14 * u;
    const float edge = std::max(1.0f, std::round(u));
    c.rect(0, 0, w, h, kEdge, radius);
    c.rect(edge, edge, w - 2 * edge, h - 2 * edge, kPanel, radius - edge);
    c.rect(edge, edge, side, h - 2 * edge, kSide, radius - edge);
    c.rect(side - radius, edge, radius + edge, h - 2 * edge, kSide);

    // A long name takes two lines, broken after a colon or else at a space.
    std::string name = config_->title ? config_->title : "", rest;
    const float room = side - 44 * u;
    if (bold_->measure(name, 27 * u) > room) {
        size_t cut = name.rfind(' ');
        if (const size_t colon = name.find(": "); colon != std::string::npos) cut = colon + 1;
        while (cut != std::string::npos && cut > 0 &&
               bold_->measure(name.substr(0, cut), 27 * u) > room)
            cut = name.rfind(' ', cut - 1);
        if (cut != std::string::npos && cut > 0) {
            rest = name.substr(cut + 1);
            name.resize(cut);
        }
    }
    c.text(*bold_, name, 30 * u, 46 * u, 27 * u, kText, room);
    float y = 92 * u;
    if (!rest.empty()) {
        c.text(*bold_, rest, 30 * u, 78 * u, 27 * u, kText, room);
        y += 28 * u;
    }
    const float line = 50 * u;
    for (int i = 0; i < static_cast<int>(entries_.size()); ++i) {
        const Entry& e = entries_[i];
        // Leaving the game sits apart, at the bottom.
        const bool last = i > 0 && e.kind == Entry::Action;
        const float ey = last ? h - 24 * u - line * (entries_.size() - i) : y;
        const bool selected = i == entry_;
        hits_.push_back({Hit::SideEntry, i, 14 * u, ey, side - 28 * u, line - 4 * u});
        const Hit& r = hits_.back();
        const bool hover = mouse_x_ >= r.x && mouse_x_ < r.x + r.w && mouse_y_ >= r.y &&
                           mouse_y_ < r.y + r.h;
        if (selected || hover)
            c.rect(r.x, r.y, r.w, r.h, selected ? kSelected : kHover, 8 * u);
        if (selected && !in_page_) c.rect(r.x, r.y + 10 * u, 4 * u, r.h - 20 * u, kAccent, 2 * u);
        const bool ask = e.kind == Entry::Action && !confirm_.empty() && confirm_ == e.label;
        c.text(*regular_, ask ? "Press again to leave" : e.label, r.x + 16 * u, r.y + r.h / 2,
               21 * u, ask ? kAccent : selected ? kText : kDim, r.w - 24 * u);
        if (!last) y += line;
    }

    const Entry& e = entries_[entry_];
    const float px = side + 40 * u, pw = w - side - 80 * u;
    const float footer = 58 * u;
    c.text(*bold_, e.label, px + 6 * u, 46 * u, 27 * u, kText, pw);
    if (e.kind == Entry::Section) draw_rows(c, e, px, 92 * u, pw, h - 92 * u - footer);
    else if (e.kind == Entry::Controls) draw_controls(c, px, 84 * u, pw, h - 84 * u - footer);
    else if (reading(e)) draw_achievements(c, e, px, 84 * u, pw, h - 84 * u - footer);
    else if (e.kind != Entry::Action) draw_cards(c, e, px + 6 * u, 84 * u, pw - 12 * u, h - 84 * u - footer);
    else c.text(*regular_, e.item->description ? e.item->description : "",
                px + 6 * u, 92 * u, 20 * u, kDim, pw - 12 * u);

    auto button = [&](const char* name) {
        return nds_pad_symbol_text(nds_pad_code_from_name(name), pad_style_);
    };
    // What the buttons or keys do here, each after its picture.
    struct Help {
        std::vector<std::string> keys;
        const char* what;
    };
    std::vector<Help> help;
    const auto add = [&](const char* pad, const char* key, const char* what) {
        help.push_back({{pad_ ? button(pad) : std::string(key)}, what});
    };
    const bool controls = in_page_ && e.kind == Entry::Controls;
    if (controls && capturing_) {
        help.push_back({{}, column_ < 2 ? "Press the new key" : "Press the new button"});
        help.push_back({{"Esc"}, "cancel"});
    } else {
        add("a", "Enter", "select");
        add("b", "Backspace", "back");
        if (pad_) help.push_back({{button("leftshoulder"), button("rightshoulder")}, "page"});
        else help.push_back({{"Esc"}, "close"});
        if (in_page_ && card_page()) add("x", "Del", "delete");
        if (controls) add("x", "Del", "clear");
    }
    c.rect(px + 6 * u, h - footer, pw - 12 * u, edge, kRule);
    float hx = px + 6 * u;
    const float hy = h - footer / 2;
    for (const Help& item : help) {
        for (const std::string& key : item.keys) {
            if (pad_ && !(controls && capturing_)) hx = c.text(*regular_, key, hx, hy, 18 * u, kText);
            else hx += c.key_cap(*bold_, key, hx, hy, 17 * u);
            hx += 7 * u;
        }
        hx = c.text(*regular_, item.what, hx, hy, 17 * u, kDim) + 24 * u;
    }
}

void HostMenu::draw_rows(Canvas& c, const Entry& e, float x, float y, float w, float h) {
    const float u = std::min(panel_h_ / 820.0f, panel_w_ / 1230.0f);
    const int n = static_cast<int>(e.rows.size());
    const float line = std::min(76 * u, h / std::max(1, n));
    for (int i = 0; i < n; ++i) {
        const RecompRuntimeUiItem* item = e.rows[i];
        const float ry = y + i * line;
        const bool selected = in_page_ && i == row_;
        hits_.push_back({Hit::Row, i, x - 14 * u, ry, w + 28 * u, line - 6 * u});
        const Hit r = hits_.back();
        const bool hover = mouse_x_ >= r.x && mouse_x_ < r.x + r.w && mouse_y_ >= r.y &&
                           mouse_y_ < r.y + r.h;
        if (selected || hover)
            c.rect(r.x, r.y, r.w, r.h, selected ? kSelected : kHover, 8 * u);
        else if (i + 1 < n && !(in_page_ && i + 1 == row_))
            c.rect(x + 6 * u, ry + line - 4 * u, w - 12 * u, std::max(1.0f, std::round(u)), kRule);
        if (selected) c.rect(r.x, r.y + 12 * u, 4 * u, r.h - 24 * u, kAccent, 2 * u);
        const float control = 330 * u, cx = x + w - control, mid = r.y + r.h / 2;
        const bool two = item->description && *item->description;
        c.text(*regular_, item->label, x + 6 * u, two ? mid - 12 * u : mid, 21 * u, kText,
               w - control - 24 * u);
        c.text(*regular_, two ? item->description : "", x + 6 * u, mid + 14 * u,
               16 * u, kDim, w - control - 24 * u);
        const std::string shown = value_text(item);
        if (item->type == RECOMP_RUNTIME_UI_BOOL) {
            const bool set = value(item) != 0;
            const float tw = 58 * u, th = 30 * u, tx = x + w - tw - 10 * u;
            c.rect(tx, mid - th / 2, tw, th, set ? kAccent : kControl, th / 2);
            c.rect(set ? tx + tw - th + 4 * u : tx + 4 * u, mid - th / 2 + 4 * u, th - 8 * u,
                   th - 8 * u, kText, th / 2);
            c.text(*regular_, shown, tx - 48 * u, mid, 19 * u, kDim);
        } else if (item->type == RECOMP_RUNTIME_UI_CHOICE) {
            const float b = 38 * u;
            for (int k = 0; k < 2; ++k) {
                const float bx = k ? x + w - b - 6 * u : cx;
                hits_.push_back({k ? Hit::More : Hit::Less, i, bx, mid - b / 2, b, b});
                const bool over_it = mouse_x_ >= bx && mouse_x_ < bx + b &&
                                     mouse_y_ >= mid - b / 2 && mouse_y_ < mid + b / 2;
                c.rect(bx, mid - b / 2, b, b, over_it ? kAccent : selected ? kControlOn : kControl, 8 * u);
                const char* arrow = k ? "\xE2\x80\xBA" : "\xE2\x80\xB9";
                c.text(*bold_, arrow, bx + (b - bold_->measure(arrow, 28 * u)) / 2, mid - 1 * u,
                       28 * u, kText);
            }
            const float room = control - 2 * b - 26 * u;
            const float tw = std::min(room, regular_->measure(shown, 20 * u));
            c.text(*regular_, shown, cx + b + 10 * u + (room - tw) / 2, mid, 20 * u, kText, room);
        } else {
            const float sw = control - 76 * u, sh = 8 * u;
            const float span = static_cast<float>(std::max(1, item->maximum - item->minimum));
            const float t = std::clamp((value(item) - item->minimum) / span, 0.0f, 1.0f);
            hits_.push_back({Hit::Slider, i, cx, mid - 20 * u, sw, 40 * u});
            c.rect(cx, mid - sh / 2, sw, sh, kControl, sh / 2);
            c.rect(cx, mid - sh / 2, sw * t, sh, kAccent, sh / 2);
            c.rect(cx + sw * t - 10 * u, mid - 10 * u, 20 * u, 20 * u, kText, 10 * u);
            c.text(*regular_, shown, cx + sw + 22 * u, mid, 20 * u, kText);
        }
    }
}

void HostMenu::draw_controls(Canvas& c, float x, float y, float w, float h) {
    const float u = std::min(panel_h_ / 820.0f, panel_w_ / 1230.0f);
    const float line = 42 * u, gap = 8 * u;
    const float cw = 128 * u, cells = 4 * cw + 3 * gap, cx = x + w - cells - 14 * u;
    // Headings over the columns, then as many lines as fit.
    static constexpr const char* kHead[4] = {"Key", "Key 2", "Pad", "Pad 2"};
    for (int k = 0; k < 4; ++k)
        c.text(*regular_, kHead[k],
               cx + k * (cw + gap) + (cw - regular_->measure(kHead[k], 17 * u)) / 2, y + 8 * u,
               17 * u, kDim, cw);
    y += 28 * u;
    h -= 28 * u;
    const int n = static_cast<int>(bindings_.size());
    lines_shown_ = std::max(1, static_cast<int>(h / line));
    const int lines = control_line(n) + 1;
    scroll_ = std::clamp(scroll_, 0, std::max(0, lines - lines_shown_));
    auto shown = [&](int at) { return at >= scroll_ && at < scroll_ + lines_shown_; };
    for (int i = 0; i <= n; ++i) {
        const int at = control_line(i);
        if (i < n && (i == 0 || bindings_[i].section != bindings_[i - 1].section) &&
            shown(at - 1))
            c.text(*bold_, bindings_[i].section, x + 6 * u, y + (at - 1 - scroll_) * line + line * 0.6f,
                   18 * u, kAccent, w);
        if (!shown(at)) continue;
        const float ry = y + (at - scroll_) * line, mid = ry + (line - 4 * u) / 2;
        const bool selected = in_page_ && i == row_;
        if (i == n) {
            const float bw = 300 * u;
            hits_.push_back({Hit::Cell, i, x + 6 * u, ry, bw, line - 4 * u, 0});
            c.rect(x + 6 * u, ry, bw, line - 4 * u, selected ? kControlOn : kControl, 8 * u);
            const bool ask = confirm_ == "reset";
            c.text(*regular_, ask ? "Press again to reset" : "Reset all controls", x + 22 * u, mid,
                   19 * u, ask ? kAccent : kText, bw - 24 * u);
            continue;
        }
        if (selected)
            c.rect(x - 14 * u, ry, w + 28 * u, line - 4 * u, kSelected, 8 * u);
        c.text(*regular_, bindings_[i].label, x + 6 * u, mid, 19 * u, kText, cx - x - 16 * u);
        for (int k = 0; k < 4; ++k) {
            const float bx = cx + k * (cw + gap), bh = line - 10 * u, by = ry + 3 * u;
            hits_.push_back({Hit::Cell, i, bx, by, cw, bh, k});
            const bool over = mouse_x_ >= bx && mouse_x_ < bx + cw && mouse_y_ >= by &&
                              mouse_y_ < by + bh;
            const bool here = selected && k == column_, wait = here && capturing_;
            c.rect(bx, by, cw, bh, wait ? kAccent : here || over ? kControlOn : kEmpty, 6 * u);
            if (here && !wait) c.frame(bx, by, cw, bh, std::max(1.0f, 2 * u), kAccent);
            const std::string text = wait ? "Press..." : bindings_[i].cells[k].empty()
                                                ? "-" : bindings_[i].cells[k];
            const float room = cw - 12 * u;
            const float tw = std::min(room, regular_->measure(text, 17 * u));
            c.text(*regular_, text, bx + (cw - tw) / 2, mid - 0.5f * u, 17 * u,
                   wait ? kSide : text == "-" ? kFaint : kText, room);
        }
    }
    if (lines > lines_shown_) {
        const float full = lines_shown_ * line, bar = full * lines_shown_ / lines;
        c.rect(x + w + 20 * u, y + (full - bar) * scroll_ / (lines - lines_shown_), 5 * u, bar,
               kControl, 2 * u);
    }
}

void HostMenu::draw_achievements(Canvas& c, const Entry& e, float x, float y, float w, float h) {
    const float u = std::min(panel_h_ / 820.0f, panel_w_ / 1230.0f);
    const float line = 66 * u;
    const std::vector<HostMenuAchievement>& achievements = achievements_of(e);
    const int n = static_cast<int>(achievements.size());
    int earned = 0;
    for (const HostMenuAchievement& a : achievements) earned += a.earned;
    // How many of them, beside the page's name.
    const std::string total = e.kind == Entry::Account
                                  ? account_status_
                                  : std::to_string(earned) + " of " + std::to_string(n);
    if (e.kind == Entry::Account) {
        c.text(*regular_, "Those you have earned. The others stay hidden, as they can give away the story.",
               x + 6 * u, y + 8 * u, 17 * u, kDim, w - 12 * u);
        y += 34 * u;
        h -= 34 * u;
    }
    c.text(*regular_, total, x + w - 6 * u - regular_->measure(total, 20 * u), 46 * u, 20 * u, kDim);
    lines_shown_ = std::max(1, static_cast<int>(h / line));
    scroll_ = std::clamp(scroll_, 0, std::max(0, n - lines_shown_));
    for (int i = scroll_; i < std::min(n, scroll_ + lines_shown_); ++i) {
        const HostMenuAchievement& a = achievements[i];
        const float ry = y + (i - scroll_) * line, rh = line - 6 * u, mid = ry + rh / 2;
        const bool selected = in_page_ && i == row_;
        hits_.push_back({Hit::Row, i, x - 14 * u, ry, w + 28 * u, rh});
        if (selected) {
            c.rect(x - 14 * u, ry, w + 28 * u, rh, kSelected, 8 * u);
            c.rect(x - 14 * u, ry + 12 * u, 4 * u, rh - 24 * u, kAccent, 2 * u);
        }
        // Earned: a full disc; else a ring.
        const float d = 26 * u, dx = x + 6 * u;
        c.rect(dx, mid - d / 2, d, d, a.earned ? kAccent : kControl, d / 2);
        const float in = (a.earned ? 9 : 4) * u;
        c.rect(dx + in, mid - d / 2 + in, d - 2 * in, d - 2 * in,
               a.earned ? kText : kPanel, d / 2 - in);
        const float right = 210 * u, tx = dx + d + 18 * u, room = w - right - (tx - x) - 12 * u;
        c.text(*regular_, a.title, tx, mid - 12 * u, 20 * u, a.earned ? kText : kDim, room);
        c.text(*regular_, a.detail, tx, mid + 13 * u, 16 * u, a.earned ? kDim : kFaint, room);
        if (a.earned) {
            c.text(*regular_, a.when, x + w - 6 * u - regular_->measure(a.when, 17 * u), mid,
                   17 * u, kDim);
        } else if (a.need > 1) {
            const std::string text = std::to_string(a.have) + " / " + std::to_string(a.need);
            const float tw = regular_->measure(text, 17 * u), bw = 100 * u, bh = 6 * u;
            c.text(*regular_, text, x + w - 6 * u - tw, mid, 17 * u, kDim);
            const float bx = x + w - right, t = std::clamp(a.have / float(a.need), 0.0f, 1.0f);
            c.rect(bx, mid - bh / 2, bw, bh, kControl, bh / 2);
            if (t > 0) c.rect(bx, mid - bh / 2, std::max(bh, bw * t), bh, kAccent, bh / 2);
        }
    }
    if (n > lines_shown_) {
        const float full = lines_shown_ * line, bar = full * lines_shown_ / n;
        c.rect(x + w + 20 * u, y + (full - bar) * scroll_ / (n - lines_shown_), 5 * u, bar,
               kControl, 2 * u);
    }
}

void HostMenu::draw_cards(Canvas& c, const Entry& e, float x, float y, float w, float h) {
    const float u = std::min(panel_h_ / 820.0f, panel_w_ / 1230.0f);
    const auto list = cards();
    if (e.kind == Entry::Chapters) {
        const std::string note = "Where you are is kept while you replay one";
        if (!list.empty())
            c.text(*regular_, note, x + w - regular_->measure(note, 17 * u), 46 * u, 17 * u, kDim);
        else
            c.text(*regular_, "The start of each chapter you reach is kept here, to play it again.",
                   x, y + 16 * u, 20 * u, kDim, w);
    }
    const float gap = 16 * u;
    const float cw = (w - gap * (kColumns - 1)) / kColumns;
    const float ph = cw * 9 / 16, ch = ph + 58 * u;
    card_rows_shown_ = std::max(1, static_cast<int>((h + gap) / (ch + gap)));
    const int lines = (static_cast<int>(list.size()) + kColumns - 1) / kColumns;
    scroll_ = std::clamp(scroll_, 0, std::max(0, lines - card_rows_shown_));
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const int line = i / kColumns - scroll_;
        if (line < 0 || line >= card_rows_shown_ || !list[i]) continue;
        const HostMenuSlot& s = *list[i];
        const float cx = x + (i % kColumns) * (cw + gap), cy = y + line * (ch + gap);
        const bool selected = in_page_ && i == row_;
        hits_.push_back({Hit::Card, i, cx, cy, cw, ch});
        const bool hover = mouse_x_ >= cx && mouse_x_ < cx + cw && mouse_y_ >= cy &&
                           mouse_y_ < cy + ch;
        c.rect(cx, cy, cw, ch, selected ? kSelected : hover ? kHover : kEmpty);
        if (s.exists && !s.picture.empty())
            c.picture(s.picture, s.picture_w, s.picture_h, cx, cy, cw, ph, 1.0f);
        else
            c.text(*regular_, s.exists ? "No picture" : "Empty",
                   cx + (cw - regular_->measure(s.exists ? "No picture" : "Empty", 19 * u)) / 2,
                   cy + ph / 2, 19 * u, kFaint);
        const std::string id = std::to_string(s.slot);
        const bool over = confirm_ == "save" + id, gone = confirm_ == "delete" + id;
        const std::string title = over ? "Press again to overwrite"
                                  : gone ? "Press again to delete"
                                  : s.title.empty() ? s.name : s.title;
        const std::string detail = !s.exists ? "" : s.title.empty() ? s.detail
                                                                    : s.name + "  \xC2\xB7  " + s.detail;
        c.text(*regular_, title, cx + 10 * u, cy + ph + 19 * u, 18 * u,
               over || gone ? kAccent : s.exists ? kText : kDim, cw - 20 * u);
        c.text(*regular_, detail, cx + 10 * u, cy + ph + 41 * u, 15 * u, kDim, cw - 20 * u);
        if (selected || hover) c.frame(cx, cy, cw, ch, std::max(1.0f, 3 * u),
                                       selected ? kAccent : with_alpha(kAccent, 0.45f));
    }
    if (lines > card_rows_shown_) {
        const float bar = h * card_rows_shown_ / lines;
        c.rect(x + w + 14 * u, y + (h - bar) * scroll_ / (lines - card_rows_shown_), 5 * u, bar,
               kControl, 2 * u);
    }
}

void HostMenu::set_toast(const std::string& text, const std::string& detail) {
    if (text == toast_ && detail == toast_detail_) return;
    toast_ = text;
    toast_detail_ = detail;
    toast_dirty_ = true;
}

HostMenu::Surface HostMenu::render_toast(int window_w, int window_h) {
    if (toast_.empty() || !regular_ || window_w < 64 || window_h < 64) return {};
    const float u = std::min(window_h / 1080.0f, window_w / 1600.0f);
    const bool changed = toast_dirty_ || window_w != toast_window_w_ || window_h != toast_window_h_;
    if (changed) {
        toast_window_w_ = window_w;
        toast_window_h_ = window_h;
        toast_dirty_ = false;
        const float size = 24 * u;
        const bool two = !toast_detail_.empty();
        const float wide = std::max(two ? bold_->measure(toast_, size) : regular_->measure(toast_, size),
                                    two ? regular_->measure(toast_detail_, 19 * u) : 0.0f);
        toast_w_ = static_cast<int>(std::min(window_w * 0.9f, wide + 50 * u));
        toast_h_ = static_cast<int>((two ? 84 : 52) * u);
        toast_surface_.assign(static_cast<size_t>(toast_w_) * toast_h_, 0u);
        Canvas c{toast_surface_.data(), toast_w_, toast_h_};
        const float edge = std::max(1.0f, std::round(u)), tw = static_cast<float>(toast_w_),
                    th = static_cast<float>(toast_h_);
        c.rect(0, 0, tw, th, kEdge, 12 * u);
        c.rect(edge, edge, tw - 2 * edge, th - 2 * edge, 0xF4171A20u, 12 * u - edge);
        if (two) {
            c.text(*bold_, toast_, 24 * u, 30 * u, size, kAccent, toast_w_ - 48 * u);
            c.text(*regular_, toast_detail_, 24 * u, 57 * u, 19 * u, kText, toast_w_ - 48 * u);
        } else {
            c.text(*regular_, toast_, 24 * u, toast_h_ / 2.0f, size, kText, toast_w_ - 40 * u);
        }
    }
    return {(window_w - toast_w_) / 2, static_cast<int>(28 * u), toast_w_, toast_h_,
            toast_surface_.data(), changed};
}
