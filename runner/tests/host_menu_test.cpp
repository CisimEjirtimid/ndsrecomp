// The window menu: pages, settings, savestate cards and what a press of each
// asks for, by keyboard and by mouse. No window, no SDL.
#include "host_menu.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}

struct Settings {
    int toggle = 0, choice = 0, slider = 50, saves = 0;
    bool hide_choice = false;
    std::string action;
} g;

const char* const kNames[] = {"One", "Two", "Three"};
const RecompRuntimeUiItem kItems[] = {
    {"resume", "", "Resume", nullptr, RECOMP_RUNTIME_UI_ACTION, 0, 0, 0, nullptr, 0, nullptr},
    {"toggle", "Page", "Toggle", "", RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
    {"choice", "Page", "Choice", "", RECOMP_RUNTIME_UI_CHOICE, 0, 2, 1, kNames, 3, nullptr},
    {"slider", "Page", "Slider", "", RECOMP_RUNTIME_UI_INT, 0, 100, 5, nullptr, 0, nullptr},
    {"quit", "", "Quit", nullptr, RECOMP_RUNTIME_UI_ACTION, 0, 0, 0, nullptr, 0, nullptr},
};

int* field(const RecompRuntimeUiItem* item) {
    const std::string key = item->key;
    return key == "toggle" ? &g.toggle : key == "choice" ? &g.choice
         : key == "slider" ? &g.slider : nullptr;
}
int get(void*, const RecompRuntimeUiItem* item, int* out) {
    const int* v = field(item);
    if (!v) return 0;
    *out = *v;
    return 1;
}
int set(void*, const RecompRuntimeUiItem* item, int value) {
    int* v = field(item);
    if (!v) return 0;
    *v = value;
    return 1;
}
int act(void*, const RecompRuntimeUiItem* item) {
    g.action = item->key;
    return 1;
}
int enabled(void*, const RecompRuntimeUiItem* item) {
    return !(g.hide_choice && std::string(item->key) == "choice");
}
void save(void*) { ++g.saves; }

void press(HostMenu& m, RecompRuntimeUiInput in) {
    m.input(in, true, false);
    m.input(in, false, false);
}
HostMenuSlot slot(unsigned n, bool exists, bool target) {
    HostMenuSlot s;
    s.slot = n;
    s.exists = exists;
    s.save_target = target;
    s.name = "Slot";
    return s;
}
constexpr auto Up = RECOMP_RUNTIME_UI_INPUT_UP, Down = RECOMP_RUNTIME_UI_INPUT_DOWN,
               Left = RECOMP_RUNTIME_UI_INPUT_LEFT, Right = RECOMP_RUNTIME_UI_INPUT_RIGHT,
               Accept = RECOMP_RUNTIME_UI_INPUT_ACCEPT, Back = RECOMP_RUNTIME_UI_INPUT_BACK,
               Toggle = RECOMP_RUNTIME_UI_INPUT_TOGGLE;
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    RecompRuntimeUiConfig config{};
    config.title = "A title long enough for two lines";
    config.items = kItems;
    config.item_count = sizeof(kItems) / sizeof(kItems[0]);
    config.callbacks.get_value = get;
    config.callbacks.set_value = set;
    config.callbacks.run_action = act;
    config.callbacks.is_enabled = enabled;
    config.callbacks.save = save;

    HostMenu none;
    expect(!none.init(&config, "no-such-font.ttf", "no-such-font.ttf"),
           "no font: not usable");
    HostMenu m;
    expect(m.init(&config, argv[1], argv[1]), "font loads");
    expect(!m.render(1600, 900).pixels, "closed: nothing drawn");
    expect(!m.input(Accept, true, false), "closed: the game keeps its keys");

    // Without savestates: Resume, Page, Quit.
    press(m, Toggle);
    expect(m.is_open(), "toggle opens");
    press(m, Down);
    press(m, Accept);
    press(m, Accept);
    expect(g.toggle == 1 && g.saves == 1, "accept flips a toggle and saves");
    press(m, Down);
    press(m, Right);
    expect(g.choice == 1, "right steps a choice");
    press(m, Right);
    press(m, Right);
    expect(g.choice == 2, "arrows stop at the last choice");
    press(m, Accept);
    expect(g.choice == 0, "accept wraps a choice");
    press(m, Down);
    press(m, Left);
    expect(g.slider == 45, "left lowers a slider by its step");

    // A setting that stops applying leaves the page.
    g.hide_choice = true;
    press(m, Up);
    press(m, Up);
    press(m, Accept);
    press(m, Down);
    press(m, Right);
    expect(g.slider == 50, "the row below a hidden one takes its place");
    g.hide_choice = false;

    // Leaving asks twice.
    press(m, Back);
    press(m, Down);
    press(m, Accept);
    expect(g.action.empty(), "quit asks first");
    press(m, Accept);
    expect(g.action == "quit", "second press quits");
    m.close();

    // Savestates: Resume, Load, Save, Page, Quit.
    m.enable_states(true);
    m.set_slots({slot(101, false, false), slot(102, true, false), slot(1, true, true),
                 slot(2, false, true)});
    press(m, Toggle);
    press(m, Down);
    press(m, Accept);
    press(m, Right);  // gap beside the only state of the runner's own
    press(m, Accept);
    HostMenuRequest r = m.take_request();
    expect(r.kind == HostMenuRequest::Load && r.slot == 102, "own states first, gaps skipped");
    press(m, Down);
    press(m, Accept);
    r = m.take_request();
    expect(r.kind == HostMenuRequest::Load && r.slot == 1, "numbered states on the next line");
    press(m, Right);
    press(m, Accept);
    expect(m.take_request().kind == HostMenuRequest::None, "an empty slot does not load");
    press(m, Left);
    m.remove();
    expect(m.take_request().kind == HostMenuRequest::None, "delete asks first");
    m.remove();
    r = m.take_request();
    expect(r.kind == HostMenuRequest::Delete && r.slot == 1, "second press deletes");

    m.page(1);
    press(m, Accept);
    expect(m.take_request().kind == HostMenuRequest::None, "overwriting asks first");
    press(m, Right);
    press(m, Left);
    press(m, Accept);
    expect(m.take_request().kind == HostMenuRequest::None, "moving away forgets the question");
    press(m, Accept);
    r = m.take_request();
    expect(r.kind == HostMenuRequest::Save && r.slot == 1, "second press overwrites");
    press(m, Right);
    press(m, Accept);
    r = m.take_request();
    expect(r.kind == HostMenuRequest::Save && r.slot == 2, "an empty slot saves at once");

    // Controls: a cell asks for its key; the last row resets, asked twice.
    std::vector<HostMenuBinding> lines(30);
    for (size_t i = 0; i < lines.size(); ++i)
        lines[i] = {i < 12 ? "DS" : "More", "Action", {"A", "", "LB", ""}};
    m.set_bindings(lines);
    m.page(1);
    m.page(1);
    press(m, Down);
    press(m, Right);
    press(m, Accept);
    r = m.take_request();
    expect(r.kind == HostMenuRequest::Bind && r.slot == 1 && r.column == 1, "a cell to bind");
    m.set_capturing(true);
    expect(m.capturing() && m.render(1600, 900).pixels, "waits for a key");
    m.set_capturing(false);
    m.remove();
    r = m.take_request();
    expect(r.kind == HostMenuRequest::Unbind && r.slot == 1 && r.column == 1, "and to clear");
    // Sections given in turns are shown as one each; a request still names the
    // action by its place in the list given.
    std::vector<HostMenuBinding> turns = lines;
    for (size_t i = 0; i < turns.size(); ++i) turns[i].section = i % 2 ? "Talk" : "Walk";
    m.set_bindings(turns);
    press(m, Accept);
    expect(m.take_request().slot == 2, "the second row is the section's second action");
    m.remove();
    expect(m.take_request().slot == 2, "and the one cleared");
    m.set_bindings(lines);
    for (int i = 0; i < 40; ++i) press(m, Down);
    expect(m.render(1600, 900).pixels, "scrolls to the end");
    press(m, Accept);
    expect(m.take_request().kind == HostMenuRequest::None, "reset asks first");
    press(m, Accept);
    expect(m.take_request().kind == HostMenuRequest::ResetBindings, "second press resets");

    // Achievements: a page to read, after the savestates.
    std::vector<HostMenuAchievement> list(25);
    for (HostMenuAchievement& a : list) a = {"Title", "Detail", true, "Dec 26, 2026", 1, 1};
    list[3] = {"Hidden", "", false, "", 3, 10};
    m.set_achievements(list);
    m.close();
    press(m, Toggle);
    for (int i = 0; i < 3; ++i) press(m, Down);
    press(m, Accept);
    expect(m.render(1600, 900).pixels, "the achievements draw");
    for (int i = 0; i < 40; ++i) press(m, Down);
    press(m, Right);
    press(m, Accept);
    m.remove();
    m.wheel(1);
    expect(m.render(1600, 900).pixels && m.take_request().kind == HostMenuRequest::None,
           "nothing to do there but read");
    const int before = g.toggle;
    press(m, Left);
    press(m, Down);
    press(m, Accept);
    press(m, Accept);
    expect(g.toggle != before, "left goes back to the list of pages");
    m.set_achievements({});
    expect(m.render(1600, 900).pixels, "the page goes with the last of them");

    // An account's page is there with nothing earned yet, and goes by its label.
    m.set_account("Account", "Connecting", {});
    m.close();
    press(m, Toggle);
    for (int i = 0; i < 3; ++i) press(m, Down);
    press(m, Accept);
    expect(m.render(1600, 900).pixels, "an account without achievements draws");
    m.set_account("Account", "1 of 4 earned", {{"Title", "Detail", true, "Dec 29, 2026", 0, 0}});
    expect(m.render(1600, 900).changed, "and follows its news");
    m.set_account("", "", {});
    expect(m.render(1600, 900).pixels, "the account's page goes with its label");

    // Mouse: beside the panel closes; every size draws.
    for (const auto& size : {std::pair{640, 360}, {1600, 900}, {3840, 2160}, {900, 1600}}) {
        const HostMenu::Surface s = m.render(size.first, size.second);
        expect(s.pixels && s.changed && s.x >= 0 && s.y >= 0 && s.x + s.w <= size.first &&
                   s.y + s.h <= size.second, "panel fits the window");
        expect(!m.render(size.first, size.second).changed, "redrawn only when needed");
    }
    const HostMenu::Surface s = m.render(1600, 900);
    m.pointer_move(static_cast<float>(s.x + s.w / 2), static_cast<float>(s.y + 4));
    m.pointer_button(true);
    m.pointer_button(false);
    expect(m.is_open(), "a click on nothing inside keeps it open");
    m.pointer_move(1, 1);
    m.pointer_button(true);
    m.pointer_button(false);
    expect(!m.is_open(), "a click beside the panel closes it");

    m.set_toast("Saved");
    expect(m.render_toast(1600, 900).pixels, "a notice shows with the menu closed");
    const int one = m.render_toast(1600, 900).h;
    m.set_toast("Earned", "What for");
    expect(m.render_toast(1600, 900).h > one, "a second line makes it taller");
    m.set_toast("");
    expect(!m.render_toast(1600, 900).pixels, "and goes");

    if (!failures) std::puts("host_menu_test: ok");
    // The chapters have a page of their own: the way back on a line above.
    HostMenu story;
    expect(story.init(&config, argv[1], argv[1]), "font loads again");
    story.enable_states(true);
    story.enable_chapters(true);
    HostMenuSlot place = slot(104, true, false), first = slot(201, true, false),
                 second = slot(202, true, false);
    place.chapter = place.own_line = first.chapter = second.chapter = true;
    press(story, Toggle);
    for (int i = 0; i < 3; ++i) press(story, Down);
    expect(story.render(1600, 900).pixels, "an empty Chapters page draws");
    press(story, Accept);
    press(story, Accept);
    expect(story.take_request().kind == HostMenuRequest::None, "nothing kept, nothing to open");
    story.set_slots({slot(1, true, true), place, first, second});
    press(story, Accept);
    press(story, Accept);
    expect(story.take_request().slot == 104, "the way back comes first");
    press(story, Down);
    press(story, Right);
    press(story, Accept);
    const HostMenuRequest chapter = story.take_request();
    expect(chapter.kind == HostMenuRequest::Load && chapter.slot == 202, "a chapter opens");
    for (int i = 0; i < 3; ++i) press(story, Left);
    press(story, Up);
    press(story, Up);
    press(story, Accept);
    press(story, Accept);
    expect(story.take_request().slot == 1, "the other pages leave them out");

    return failures ? 1 : 0;
}
