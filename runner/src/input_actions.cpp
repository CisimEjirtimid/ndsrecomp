#include "input_actions.h"

#include <algorithm>

namespace {

struct PadName {
    int code;
    const char* name;
    const char* label[3];  // Xbox, PlayStation, Nintendo
};
// Buttons by place: "a" is the lower one whatever is printed on it.
constexpr PadName kPadNames[] = {
    {1, "a", {"A", "Cross", "B"}},
    {2, "b", {"B", "Circle", "A"}},
    {3, "x", {"X", "Square", "Y"}},
    {4, "y", {"Y", "Triangle", "X"}},
    {5, "back", {"View", "Share", "-"}},
    {6, "guide", {"Guide", "PS", "Home"}},
    {7, "start", {"Menu", "Options", "+"}},
    {8, "leftstick", {"LS", "L3", "LS"}},
    {9, "rightstick", {"RS", "R3", "RS"}},
    {10, "leftshoulder", {"LB", "L1", "L"}},
    {11, "rightshoulder", {"RB", "R1", "R"}},
    {12, "dpup", {"D-pad up", "D-pad up", "D-pad up"}},
    {13, "dpdown", {"D-pad down", "D-pad down", "D-pad down"}},
    {14, "dpleft", {"D-pad left", "D-pad left", "D-pad left"}},
    {15, "dpright", {"D-pad right", "D-pad right", "D-pad right"}},
    {16, "misc1", {"Share", "Mic", "Capture"}},
    {17, "paddle1", {"P1", "P1", "P1"}},
    {18, "paddle2", {"P2", "P2", "P2"}},
    {19, "paddle3", {"P3", "P3", "P3"}},
    {20, "paddle4", {"P4", "P4", "P4"}},
    {21, "touchpad", {"Touchpad", "Touchpad", "Touchpad"}},
    {100, "leftx-", {"Left stick left", "Left stick left", "Left stick left"}},
    {101, "leftx+", {"Left stick right", "Left stick right", "Left stick right"}},
    {102, "lefty-", {"Left stick up", "Left stick up", "Left stick up"}},
    {103, "lefty+", {"Left stick down", "Left stick down", "Left stick down"}},
    {104, "rightx-", {"Right stick left", "Right stick left", "Right stick left"}},
    {105, "rightx+", {"Right stick right", "Right stick right", "Right stick right"}},
    {106, "righty-", {"Right stick up", "Right stick up", "Right stick up"}},
    {107, "righty+", {"Right stick down", "Right stick down", "Right stick down"}},
    {109, "lefttrigger", {"LT", "L2", "ZL"}},
    {111, "righttrigger", {"RT", "R2", "ZR"}},
};

const PadName* pad_name(int code) {
    for (const PadName& p : kPadNames)
        if (p.code == code) return &p;
    return nullptr;
}

}  // namespace

std::string nds_pad_code_name(int code) {
    if (const PadName* p = pad_name(code)) return p->name;
    return code > 0 && code < 100 ? "button" + std::to_string(code) : "";
}

int nds_pad_code_from_name(const std::string& name) {
    for (const PadName& p : kPadNames)
        if (name == p.name) return p.code;
    if (name.rfind("button", 0) == 0 && name.size() > 6 && name.size() < 9 &&
        std::all_of(name.begin() + 6, name.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::stoi(name.substr(6));
    return 0;
}

std::string nds_pad_code_label(int code, NdsPadStyle style) {
    if (const PadName* p = pad_name(code)) return p->label[static_cast<int>(style)];
    return code > 0 ? "Button " + std::to_string(code) : "";
}

void NdsInputActions::set_key_names(KeyName name, KeyFromName from_name) {
    key_name_ = name;
    key_from_name_ = from_name;
}

void NdsInputActions::add(NdsInputAction action, const std::string& binding) {
    actions_.push_back(std::move(action));
    parse(static_cast<int>(actions_.size()) - 1, binding, true);
}

int NdsInputActions::find(const std::string& id) const {
    for (size_t i = 0; i < actions_.size(); ++i)
        if (actions_[i].id == id) return static_cast<int>(i);
    return -1;
}

std::string NdsInputActions::format(int action) const {
    std::string out;
    for (int c = 0; c < kColumns; ++c) {
        if (c) out += '|';
        const int code = actions_[action].bind[c];
        if (!code) continue;
        std::string name = c < kKeyColumns ? (key_name_ ? key_name_(code) : "")
                                           : nds_pad_code_name(code);
        if (name.find('|') != std::string::npos) name.clear();
        out += name;
    }
    return out;
}

bool NdsInputActions::parse(int action, const std::string& text, bool as_default) {
    std::array<int, 4> bind{};
    size_t at = 0;
    for (int c = 0; c < kColumns && at <= text.size(); ++c) {
        const size_t end = std::min(text.find('|', at), text.size());
        const std::string name = text.substr(at, end - at);
        at = end + 1;
        if (name.empty()) continue;
        const int code = c < kKeyColumns ? (key_from_name_ ? key_from_name_(name) : 0)
                                         : nds_pad_code_from_name(name);
        if (code <= 0 || (c < kKeyColumns && code >= 512)) return false;
        bind[c] = code;
    }
    if (at <= text.size()) return false;
    actions_[action].bind = bind;
    if (as_default) actions_[action].defaults = bind;
    return true;
}

int NdsInputActions::bind(int action, int column, int code) {
    int lost = -1;
    if (code) {
        const int first = column < kKeyColumns ? 0 : kKeyColumns;
        for (size_t i = 0; i < actions_.size(); ++i) {
            if (actions_[i].section != actions_[action].section) continue;
            for (int c = first; c < first + 2; ++c) {
                if (actions_[i].bind[c] != code) continue;
                actions_[i].bind[c] = 0;
                if (static_cast<int>(i) != action) lost = static_cast<int>(i);
            }
        }
    }
    actions_[action].bind[column] = code;
    return lost;
}

void NdsInputActions::reset() {
    for (NdsInputAction& a : actions_) a.bind = a.defaults;
}

bool NdsInputActions::is_default(int action) const {
    return actions_[action].bind == actions_[action].defaults;
}

bool NdsInputActions::key(int scancode, bool down) {
    if (scancode <= 0 || scancode >= 512) return false;
    keys_.set(static_cast<size_t>(scancode), down);
    for (const NdsInputAction& a : actions_)
        if (a.bind[0] == scancode || a.bind[1] == scancode) return true;
    return false;
}

bool NdsInputActions::pad(int code, bool down) {
    if (code <= 0 || code >= kPadCodes) return false;
    pad_.set(static_cast<size_t>(code), down);
    for (const NdsInputAction& a : actions_)
        if (a.bind[2] == code || a.bind[3] == code) return true;
    return false;
}

void NdsInputActions::release_keys() { keys_.reset(); }
void NdsInputActions::release_pad() { pad_.reset(); }

bool NdsInputActions::bound(NdsHostAction action, int code, bool pad) const {
    const int first = pad ? kKeyColumns : 0;
    for (const NdsInputAction& a : actions_)
        if (a.kind == NdsInputAction::Host && a.index == static_cast<int>(action))
            return code && (a.bind[first] == code || a.bind[first + 1] == code);
    return false;
}

bool NdsInputActions::held(const NdsInputAction& a, bool keys, bool pad) const {
    if (keys)
        for (int c = 0; c < kKeyColumns; ++c)
            if (a.bind[c] && keys_.test(static_cast<size_t>(a.bind[c]))) return true;
    if (pad)
        for (int c = kKeyColumns; c < kColumns; ++c) {
            const int code = a.bind[c];
            if (!code || code >= kPadCodes || !pad_.test(static_cast<size_t>(code))) continue;
            const bool click = a.kind == NdsInputAction::Host &&
                               a.index == static_cast<int>(NdsHostAction::PointerClick);
            if (pad_pointer_ && !click && bound(NdsHostAction::PointerClick, code, true)) continue;
            return true;
        }
    return false;
}

uint16_t NdsInputActions::ds_keys(bool pad) const {
    uint16_t out = 0;
    for (const NdsInputAction& a : actions_)
        if (a.kind == NdsInputAction::DsButton && held(a, !pad, pad))
            out |= static_cast<uint16_t>(1u << a.index);
    return out;
}

uint32_t NdsInputActions::plugin_held() const {
    uint32_t out = 0;
    for (const NdsInputAction& a : actions_)
        if (a.kind == NdsInputAction::Plugin && held(a, true, true)) out |= 1u << a.index;
    return out;
}

bool NdsInputActions::host_held(NdsHostAction action) const {
    for (const NdsInputAction& a : actions_)
        if (a.kind == NdsInputAction::Host && a.index == static_cast<int>(action))
            return held(a, true, true);
    return false;
}
