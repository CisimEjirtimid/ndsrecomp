// Rebindable actions: names, conflicts, what is held, the pad's pointer.
#include "input_actions.h"

#include <cstdio>

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}
std::string name(int code) { return std::string(1, static_cast<char>('A' + code - 4)); }
int from(const std::string& n) {
    return n.size() == 1 && n[0] >= 'A' && n[0] <= 'Z' ? n[0] - 'A' + 4 : 0;
}
}  // namespace

int main() {
    NdsInputActions in;
    in.set_key_names(name, from);
    in.add({NdsInputAction::DsButton, 0, "a", "DS", "A", {}, {}}, "Z||a|");
    in.add({NdsInputAction::DsButton, 1, "b", "DS", "B", {}, {}}, "X||b|");
    in.add({NdsInputAction::Plugin, 3, "plugin.act", "Game", "Act", {}, {}}, "E|Z|a|");
    in.add({NdsInputAction::Host, static_cast<int>(NdsHostAction::PointerClick), "click",
            "Pointer", "Click", {}, {}}, "||a|righttrigger");
    const int a = in.find("a"), b = in.find("b"), act = in.find("plugin.act");
    expect(a == 0 && b == 1 && act == 2 && in.find("none") == -1, "found by id");
    expect(in.format(a) == "Z||a|" && in.format(3) == "||a|righttrigger", "names round trip");
    expect(!in.parse(a, "?||a|", false) && !in.parse(a, "Z||nope|", false) &&
               !in.parse(a, "Z||a||", false) && in.format(a) == "Z||a|",
           "a bad binding changes nothing");
    expect(in.parse(b, "", false) && in.format(b) == "|||" && !in.is_default(b), "unbound");
    in.reset();
    expect(in.format(b) == "X||b|", "reset");

    expect(in.key(from("Z"), true), "a bound key");
    expect(!in.key(from("Q"), true), "an unbound key");
    expect(in.ds_keys(false) == 1 && in.ds_keys(true) == 0 && in.plugin_held() == 8,
           "one key, two sections: both act");
    in.release_keys();
    expect(!in.ds_keys(false) && !in.plugin_held(), "released");

    expect(in.pad(1, true) && in.ds_keys(true) == 1 && in.plugin_held() == 8 &&
               in.host_held(NdsHostAction::PointerClick), "a pad button");
    in.set_pad_pointer(true);
    expect(!in.ds_keys(true) && !in.plugin_held() && in.host_held(NdsHostAction::PointerClick),
           "with the pointer the clicking button only clicks");
    in.pad(1, false);
    in.pad(2, true);
    expect(in.ds_keys(true) == 2, "the others go on");
    in.set_pad_pointer(false);
    in.release_pad();

    expect(in.bind(b, 1, from("Z")) == a, "a key moves within its section");
    expect(in.format(a) == "||a|" && in.format(b) == "X|Z|b|" && in.format(act) == "E|Z|a|",
           "and stays with the others");
    expect(in.bind(b, 0, from("Z")) == -1 && in.format(b) == "Z||b|",
           "no action has a key twice");
    expect(in.bind(b, 0, 0) == -1 && in.format(b) == "||b|", "cleared");

    for (int code = 1; code < NdsInputActions::kPadCodes; ++code) {
        const std::string n = nds_pad_code_name(code);
        if (!n.empty()) expect(nds_pad_code_from_name(n) == code, "pad names round trip");
    }
    expect(nds_pad_code_label(1, NdsPadStyle::PlayStation) == "Cross" &&
               nds_pad_code_label(1, NdsPadStyle::Nintendo) == "B", "labels by pad");
    if (!failures) std::puts("input_actions_test: ok");
    return failures ? 1 : 0;
}
