#pragma once

// What the player can do and which keys and pad buttons do it: the DS
// buttons, the runner's own functions (menu, lid, microphone, pointer) and
// the title plugin's actions, all rebound the same way. Each action has two
// keys and two pad buttons. Host only and free of SDL: keys are USB HID
// usage ids (= SDL scancodes), pad buttons the launcher's codes
// (nds_input_bindings.h: button + 1; 100 + 2 * axis + (positive ? 1 : 0)).

#include <array>
#include <bitset>
#include <cstdint>
#include <string>
#include <vector>

enum class NdsHostAction : int {
    Menu, Lid, Blow, Turbo, PointerToggle, PointerClick, Screenshot, Count
};

struct NdsInputAction {
    enum Kind { DsButton, Host, Plugin } kind = DsButton;
    int index = 0;        // KEYINPUT bit, NdsHostAction, plugin action
    std::string id;       // stable name in settings and game.toml
    std::string section;  // where the menu lists it; one use per key in it
    std::string label;
    std::array<int, 4> bind{};      // key, key, pad, pad; 0 = none
    std::array<int, 4> defaults{};
};

enum class NdsPadStyle { Xbox, PlayStation, Nintendo };

// A pad code's stable name ("a", "leftshoulder", "righttrigger", "righty+")
// and back (0: unknown), and what the pad in hand prints on it.
std::string nds_pad_code_name(int code);
int nds_pad_code_from_name(const std::string& name);
std::string nds_pad_code_label(int code, NdsPadStyle style);

class NdsInputActions {
public:
    static constexpr int kKeyColumns = 2, kColumns = 4;
    static constexpr int kPadCodes = 112;
    using KeyName = std::string (*)(int scancode);
    using KeyFromName = int (*)(const std::string& name);

    // `binding`: "key|key|pad|pad" by name, empty for none.
    void set_key_names(KeyName name, KeyFromName from_name);
    void add(NdsInputAction action, const std::string& binding);
    const std::vector<NdsInputAction>& all() const { return actions_; }
    int find(const std::string& id) const;  // -1: none

    std::string format(int action) const;
    // Replaces an action's binding (as its default too when `as_default`).
    bool parse(int action, const std::string& text, bool as_default);

    // Gives a key or button to an action. Another action of the same section
    // that had it loses it; returns that action, or -1.
    int bind(int action, int column, int code);
    void reset();
    bool is_default(int action) const;

    // What is held. Both return whether anything is bound to the code.
    bool key(int scancode, bool down);
    bool pad(int code, bool down);
    void release_keys();
    void release_pad();

    // While the pad moves the pointer, the buttons that click do only that.
    void set_pad_pointer(bool on) { pad_pointer_ = on; }
    uint16_t ds_keys(bool pad) const;  // KEYINPUT bits, pressed = 1
    uint32_t plugin_held() const;
    bool host_held(NdsHostAction action) const;
    // Whether a key (or pad button) is one of the action's.
    bool bound(NdsHostAction action, int code, bool pad) const;

private:
    bool held(const NdsInputAction& a, bool keys, bool pad) const;
    std::vector<NdsInputAction> actions_;
    std::bitset<512> keys_;
    std::bitset<kPadCodes> pad_;
    bool pad_pointer_ = false;
    KeyName key_name_ = nullptr;
    KeyFromName key_from_name_ = nullptr;
};
