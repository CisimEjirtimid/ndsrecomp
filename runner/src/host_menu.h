#pragma once

// The settings menu drawn at the window's own resolution, over whatever the
// window shows: the same item table and callbacks as the shared runtime menu
// (recomp_runtime_ui.h), plus pages for the savestate slots with pictures.
// Used where the frontend owns one SDL window; the other presentations keep
// the shared menu. Host only and free of SDL, so it is tested on its own.

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "input_actions.h"
#include "recomp_runtime_ui.h"

struct UiFont;
struct UiCanvas;

// One savestate card. `title` is what the title plugin called the moment
// (empty: "State N"), `detail` when it was saved.
struct HostMenuSlot {
    unsigned slot = 0;
    bool exists = false;
    bool save_target = true;  // offered on the Save page (not Auto / Undo)
    bool chapter = false;     // on the Chapters page alone
    bool own_line = false;    // there: before the chapters (the way back)
    std::string name;         // "Slot 3", "Autosave"
    std::string title;
    std::string detail;
    std::vector<uint32_t> picture;  // 0xFFRRGGBB
    int picture_w = 0, picture_h = 0;
};

// One line of the Controls page: an action and what does it (two keys, two
// pad buttons; empty for none).
struct HostMenuBinding {
    std::string section;
    std::string label;
    std::array<std::string, 4> cells;
    unsigned index = 0;  // where it was in the list given (set_bindings)
};

// One line of the Achievements page.
struct HostMenuAchievement {
    std::string title;
    std::string detail;
    bool earned = false;
    std::string when;        // the day it was earned
    int have = 0, need = 0;  // progress, shown when need > 1
};

struct HostMenuRequest {
    enum Kind { None, Load, Save, Delete, Bind, Unbind, ResetBindings } kind = None;
    unsigned slot = 0;  // the state's, or the line of the Controls page
    int column = 0;     // its cell
};

class HostMenu {
public:
    HostMenu();
    ~HostMenu();
    HostMenu(const HostMenu&) = delete;
    HostMenu& operator=(const HostMenu&) = delete;

    // False when no usable font is found (the shared menu is used then).
    // `config` and everything it points at must outlive the menu.
    bool init(const RecompRuntimeUiConfig* config, const std::string& font,
              const std::string& bold_font);
    // Whether the savestate pages are offered.
    void enable_states(bool on);
    // Whether there is a page for the title's chapters.
    void enable_chapters(bool on);
    void set_slots(std::vector<HostMenuSlot> slots);
    // The Controls page; empty: none. Same lines in the same order each time.
    void set_bindings(std::vector<HostMenuBinding> bindings);
    // The Achievements page, in the order given; empty: none.
    void set_achievements(std::vector<HostMenuAchievement> achievements);
    // A page like it for an account elsewhere, `label` its name, with how it
    // stands under it; an empty label: none.
    void set_account(const std::string& label, const std::string& status,
                     std::vector<HostMenuAchievement> achievements);
    // Waiting for the key or button of the selected cell: it then has the
    // input, and the caller says when it is over.
    void set_capturing(bool on);
    bool capturing() const { return open_ && capturing_; }

    bool is_open() const { return open_; }
    void open();
    void close();

    // Keyboard and pad. Returns true when the menu took the input.
    bool input(RecompRuntimeUiInput input, bool pressed, bool repeat);
    void page(int direction);   // previous / next page
    void remove();              // delete the selected state
    void set_pad(bool pad);     // which device the hints name
    void set_pad_style(NdsPadStyle style);  // and what that pad prints
    // Mouse, in window pixels.
    void pointer_move(float x, float y);
    void pointer_button(bool down);
    void wheel(float notches);

    HostMenuRequest take_request();

    // The panel for a window of w x h: where it goes and its pixels
    // (0xAARRGGBB, straight alpha), redrawn only when `changed`.
    struct Surface {
        int x = 0, y = 0, w = 0, h = 0;
        const uint32_t* pixels = nullptr;
        bool changed = false;
    };
    Surface render(int window_w, int window_h);

    // A short notice over the game, menu open or not; empty clears it. With
    // `detail` it has a second line and stands out (something earned).
    void set_toast(const std::string& text, const std::string& detail = "");
    Surface render_toast(int window_w, int window_h);

private:
    struct Entry {
        enum Kind { Action, LoadPage, SavePage, Chapters, Section, Controls, Achievements, Account } kind = Section;
        const RecompRuntimeUiItem* item = nullptr;
        std::string label;
        std::vector<const RecompRuntimeUiItem*> rows;
    };
    struct Hit {
        enum Kind { SideEntry, Row, Less, More, Slider, Card, Cell } kind;
        int index;
        float x, y, w, h;
        int column = 0;
    };
    using Font = UiFont;
    using Canvas = UiCanvas;

    void rebuild_entries();
    void refresh_entries();   // settings came or went: keep the place
    std::vector<const HostMenuSlot*> cards() const;
    bool card_page() const;
    int rows_on_page() const;
    bool enabled(const RecompRuntimeUiItem* item) const;
    int value(const RecompRuntimeUiItem* item) const;
    void set_value(const RecompRuntimeUiItem* item, int value);
    void step(const RecompRuntimeUiItem* item, int direction, bool wrap);
    std::string value_text(const RecompRuntimeUiItem* item) const;
    void activate_entry();
    void activate_row();
    void run_card();
    bool confirm(const std::string& key);
    void select_entry(int index);
    void keep_selection_visible();
    int control_line(int row) const;  // counting the section headings
    void run_cell();
    const Hit* hit(float x, float y) const;
    void slide(const Hit& slider, float x);
    void draw(Canvas& c);
    void draw_rows(Canvas& c, const Entry& e, float x, float y, float w, float h);
    void draw_controls(Canvas& c, float x, float y, float w, float h);
    void draw_achievements(Canvas& c, const Entry& e, float x, float y, float w, float h);
    static bool reading(const Entry& e) {
        return e.kind == Entry::Achievements || e.kind == Entry::Account;
    }
    const std::vector<HostMenuAchievement>& achievements_of(const Entry& e) const {
        return e.kind == Entry::Account ? account_ : achievements_;
    }
    void draw_cards(Canvas& c, const Entry& e, float x, float y, float w, float h);

    const RecompRuntimeUiConfig* config_ = nullptr;
    std::unique_ptr<Font> regular_, bold_;
    bool states_ = false;
    bool chapters_ = false;
    bool open_ = false;
    bool pad_ = false;
    NdsPadStyle pad_style_ = NdsPadStyle::Xbox;
    bool dirty_ = true;
    bool in_page_ = false;
    bool capturing_ = false;
    int entry_ = 0, row_ = 0;
    int column_ = 0;          // the cell on the Controls page
    int scroll_ = 0;          // first card row, or line of a list, shown
    int lines_shown_ = 1;     // of the Controls or Achievements page
    int card_rows_shown_ = 3;
    std::string confirm_;     // what a second press would do
    std::vector<Entry> entries_;
    std::vector<HostMenuSlot> slots_;
    std::vector<HostMenuBinding> bindings_;
    std::vector<HostMenuAchievement> achievements_, account_;
    std::string account_label_, account_status_;
    std::vector<Hit> hits_;
    int dragging_ = -1;       // the slider row held with the mouse
    float mouse_x_ = -1, mouse_y_ = -1;
    HostMenuRequest request_;
    std::vector<uint32_t> surface_, toast_surface_;
    int window_w_ = 0, window_h_ = 0;
    int panel_x_ = 0, panel_y_ = 0, panel_w_ = 0, panel_h_ = 0;
    std::string toast_, toast_detail_;
    bool toast_dirty_ = false;
    int toast_w_ = 0, toast_h_ = 0, toast_window_w_ = 0, toast_window_h_ = 0;
};
