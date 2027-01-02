#pragma once

// The start window's pages, drawn with the runner menu's own look: a list on
// the left over a picture of where the player was. Free of SDL.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "input_actions.h"

struct UiFont;
struct UiCanvas;

namespace start {

struct Item {
    enum Tone { Plain, Good, Bad };
    int id = 0;
    std::string label;
    std::string detail;
    Tone tone = Plain;     // of the detail
    bool enabled = true;
};

// A line of a list beside the page: what is there already and what is not.
struct Check {
    std::string label, detail;
    bool done = false;
};

struct Page {
    std::string title;
    std::string text;      // under the title, wrapped
    std::vector<Item> items;
    std::string note;      // at the bottom
    Item::Tone text_tone = Item::Plain;
    bool gallery = false;  // the picture is the selected item's, shown whole
    // A line to type, above the items. `replace`: typing starts it anew.
    bool entry = false, replace = false;
    bool secret = false;   // shown as dots, any letter taken
    int limit = 32;        // letters
    std::string value;
    int selected = 0;      // the item to begin on
    // Beside the page, in place of the picture.
    std::string checks_title;
    std::vector<Check> checks;
};

enum class Input { Up, Down, PageUp, PageDown, Accept, Back };

class Menu {
public:
    static constexpr int kBack = -1;

    Menu();
    ~Menu();
    bool init(const std::string& font, const std::string& bold_font);
    // `keep` leaves the selection where it is (the same page again).
    void set_page(Page page, bool keep = false);
    void set_picture(std::vector<uint32_t> pixels, int w, int h, std::string caption);

    void input(Input input);
    // On a page with a line to type: letters the font has, up to 32; and
    // the last one taken back.
    void type(const std::string& text);
    void erase();
    const std::string& value() const { return page_.value; }
    void pointer_move(float x, float y);
    void pointer_down();  // at the last move
    void wheel(float notches);
    // Whether a pad is in hand, and whose buttons the hints show.
    void set_pad(bool pad, NdsPadStyle style = NdsPadStyle::Xbox);
    // The item chosen since the last call (kBack: back); 0: none.
    int take_action();

    // The id of the item selected; 0: none.
    int selected() const {
        return page_.items.empty() ? 0 : page_.items[selected_].id;
    }
    bool dirty() const { return dirty_; }
    // The whole window, 0xAARRGGBB.
    const std::vector<uint32_t>& render(int w, int h);

private:
    struct Hit { int index; float x, y, w, h; };
    int hit(float x, float y) const;
    void move(int by);
    void draw_checks(UiCanvas& c, float left, float width, int h, float u);
    std::vector<std::string> wrap(const std::string& text, float size, float width) const;

    std::unique_ptr<UiFont> regular_, bold_;
    Page page_;
    int selected_ = 0, scroll_ = 0, shown_ = 1;
    int action_ = 0;
    bool dirty_ = true, pad_ = false, over_ = false;
    NdsPadStyle pad_style_ = NdsPadStyle::Xbox;
    std::vector<Hit> hits_;
    std::vector<uint32_t> picture_, surface_;
    int picture_w_ = 0, picture_h_ = 0;
    std::string caption_;
};

}  // namespace start
