#include "title_plugin.h"

#include <deque>
#include <map>
#include <mutex>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>

#include "state.h"
#include "gpu2d.h"
#include "gpu3d.h"
#include "io.h"
#include "pad_symbols.h"
#include "runtime_arm.h"
#include "vram.h"
#include "nds_title_plugin.h"

#ifndef NDS_HAVE_TITLE_PLUGIN
const NdsTitlePluginEntry g_nds_title_plugins[] = {nullptr};
const unsigned g_nds_title_plugin_count = 0;
#endif

namespace {

const NdsTitlePlugin* g_plugin = nullptr;
uint64_t g_frame = 0;
uint64_t g_writes = 0;
// Host stylus seen by the latch: presses, releases, last pressed point.
uint64_t g_touch_downs = 0, g_touch_ups = 0;
uint16_t g_touch_last_x = 0, g_touch_last_y = 0;
bool g_presented = false;  // the plugin drew the last presented frame
NdsTitleInput g_host{};
uint8_t g_keyboard[NDS_TITLE_KEYBOARD_SIZE] = {};
uint32_t g_actions_pressed = 0;  // since the last VBlank
std::atomic<int> g_pad_pointer{0};
std::vector<std::string> g_action_labels;
bool g_action_labels_pad = false;
NdsPadStyle g_pad_style = NdsPadStyle::Xbox;
std::map<std::string, std::pair<std::string, bool>> g_control_labels;

uint32_t host_read(uint32_t addr, void* dst, uint32_t len) {
    auto* out = static_cast<uint8_t*>(dst);
    for (uint32_t i = 0; i < len; ++i) out[i] = bus_debug_read8(9, addr + i);
    return len;
}

uint32_t host_write(uint32_t addr, const void* src, uint32_t len) {
    if (addr < 0x02000000u || addr >= 0x02400000u || len > 0x02400000u - addr)
        return 0;
    const auto* in = static_cast<const uint8_t*>(src);
    const NdsCpu old = g_nds_active;
    g_nds_active = NDS_ARM9;
    for (uint32_t i = 0; i < len; ++i) bus_write_u8_slow(addr + i, in[i]);
    g_nds_active = old;
    ++g_writes;
    return len;
}

uint64_t host_frame() { return g_frame; }

void host_capture_layers(int engines) {
    nds_gpu2d_set_layer_capture(static_cast<uint8_t>(engines & 3));
}

void host_set_view_roll(int quarters) { nds_gpu3d_set_view_roll(quarters); }

void host_skip_view_roll(int skip) { nds_gpu3d_set_view_roll_skip(skip != 0); }

std::atomic<bool> g_fast_forward{false};

void host_fast_forward(int on) {
    g_fast_forward.store(on != 0, std::memory_order_relaxed);
}

void host_hide_3d_polygons(const uint32_t* mask_value, int count, int flags) {
    nds_gpu3d_set_hidden_polygons(mask_value,
                                  count > 0 ? static_cast<uint32_t>(count) : 0u,
                                  (flags & NDS_HIDE_CLEAR_TRANSPARENT) != 0,
                                  (flags & NDS_HIDE_KEEP_DEPTH) != 0);
}

uint32_t host_frame_textures(uint32_t* pairs, uint32_t max) {
    return nds_gpu3d_frame_textures(pairs, max);
}

uint32_t host_frame_polygons(NdsTitlePolygon* out, uint32_t max) {
    return nds_gpu3d_frame_polygons(out, max);
}

uint32_t host_read_texture(uint32_t addr, void* dst, uint32_t len) {
    if (!dst) return 0;
    nds_vram_read_texture(addr, static_cast<uint8_t*>(dst), len);
    return len;
}

uint32_t host_read_texture_palette(uint32_t addr, void* dst, uint32_t len) {
    if (!dst) return 0;
    nds_vram_read_texpal(addr, static_cast<uint8_t*>(dst), len);
    return len;
}

int host_layers(NdsTitleLayers* out) {
    static_assert(NDS_LAYER_COUNT == NDS_GPU2D_LAYER_COUNT, "layer enums");
    NdsGpu2dLayers l{};
    if (!out || !nds_gpu2d_layers(&l)) return 0;
    out->frame = l.frame;
    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < NDS_LAYER_COUNT; ++i) out->pixels[e][i] = l.pixels[e][i];
        out->window[e] = l.window[e];
        out->backdrop[e] = l.backdrop[e];
        out->master_bright[e] = l.master_bright[e];
        out->bldcnt[e] = l.bldcnt[e];
        out->evy[e] = l.evy[e];
        out->dispcnt[e] = l.dispcnt[e];
        for (int bg = 0; bg < 4; ++bg) out->bgcnt[e][bg] = l.bgcnt[e][bg];
    }
    out->top_engine = l.top_engine;
    return 1;
}

void host_log(const char* message) {
    std::fprintf(stderr, "[%s] %s\n", g_plugin ? g_plugin->name : "plugin",
                 message);
}

// Asked for by the plugin during a frame, served by the frontend after it.
std::atomic<uint32_t> g_keep_moment{0}, g_go_back{0};
uint32_t g_last_moment = 0, g_restored = 0;

uint32_t host_keep_moment() {
    if (++g_last_moment == NDS_RESTORED_STATE) g_last_moment = 1;
    g_keep_moment = g_last_moment;
    return g_last_moment;
}

void host_go_back(uint32_t moment) { g_go_back = moment; }

std::mutex g_notices_lock;  // the chapter's too
std::deque<NdsTitleNotice> g_notices;

NdsTitleChapter g_chapter;

void host_keep_chapter(int number, const char* title) {
    if (number < 1 || number > 32) return;
    const std::lock_guard<std::mutex> hold(g_notices_lock);
    // The picture's request never replaces a start not yet kept.
    if (g_chapter.number && !g_chapter.title.empty() && !title) return;
    g_chapter = {static_cast<unsigned>(number), title ? title : ""};
}

void host_notify(const char* title, const char* detail) {
    if (!title || !*title) return;
    const std::lock_guard<std::mutex> hold(g_notices_lock);
    if (g_notices.size() < 16) g_notices.push_back({title, detail ? detail : ""});
}

int host_action_label(int index, char* out, size_t cap, int* pad) {
    if (index < 0 || static_cast<size_t>(index) >= g_action_labels.size() ||
        g_action_labels[index].empty() || !out || !cap)
        return 0;
    std::snprintf(out, cap, "%s", g_action_labels[index].c_str());
    if (pad) *pad = g_action_labels_pad ? 1 : 0;
    return 1;
}

int host_control_label(const char* id, char* out, size_t cap, int* pad) {
    const auto it = g_control_labels.find(id ? id : "");
    if (it == g_control_labels.end() || it->second.first.empty() || !out || !cap) return 0;
    std::snprintf(out, cap, "%s", it->second.first.c_str());
    if (pad) *pad = it->second.second ? 1 : 0;
    return 1;
}

int host_pad_symbol(const char* label, int height, uint32_t* out, size_t cap, int* width) {
    const int code = nds_pad_code_from_label(label ? label : "", g_pad_style);
    if (!nds_pad_symbol_known(code, g_pad_style) || height < 4 || height > 512) return 0;
    const NdsPadSymbol& s = nds_pad_symbol(code, g_pad_style, height);
    if (width) *width = s.w;
    if (!out) return 1;
    if (cap < s.pixels.size()) return 0;
    std::copy(s.pixels.begin(), s.pixels.end(), out);
    return 1;
}

const NdsTitleHost kHost = {NDS_TITLE_PLUGIN_ABI, host_read, host_frame,
                            host_log, host_write, host_capture_layers,
                            host_layers, host_set_view_roll,
                            host_skip_view_roll, host_fast_forward,
                            host_hide_3d_polygons, host_frame_textures,
                            host_read_texture, host_read_texture_palette,
                            host_frame_polygons, host_action_label,
                            host_control_label, host_keep_moment,
                            host_go_back, host_notify,
                            host_keep_chapter, host_pad_symbol};

}  // namespace

bool nds_title_plugin_init(const std::string& rom_sha1, bool enabled) {
    g_plugin = nullptr;
    const NdsTitlePlugin* plugin = nullptr;
    for (unsigned i = 0; i < g_nds_title_plugin_count && !plugin; ++i) {
        const NdsTitlePlugin* p = g_nds_title_plugins[i]();
        if (p && p->rom_sha1 && rom_sha1 == p->rom_sha1) plugin = p;
    }
    if (!plugin) {
        if (g_nds_title_plugin_count)
            std::fprintf(stderr, "[plugin] none built in is for this ROM\n");
        return false;
    }
    if (!enabled) {
        std::fprintf(stderr, "[plugin] %s built in, disabled\n", plugin->name);
        return false;
    }
    if (plugin->abi != NDS_TITLE_PLUGIN_ABI) {
        std::fprintf(stderr, "[plugin] %s: ABI %u, runner has %u; not started\n",
                     plugin->name, plugin->abi, NDS_TITLE_PLUGIN_ABI);
        return false;
    }
    g_plugin = plugin;
    if (plugin->start && !plugin->start(&kHost)) {
        std::fprintf(stderr, "[plugin] %s declined to start\n", plugin->name);
        g_plugin = nullptr;
        return false;
    }
    g_host = NdsTitleInput{};
    std::fill(std::begin(g_keyboard), std::end(g_keyboard), uint8_t{0});
    g_host.keyboard = g_keyboard;
    std::fprintf(stderr, "[plugin] %s active\n", plugin->name);
    return true;
}

bool nds_title_plugin_active() { return g_plugin != nullptr; }

bool nds_title_plugin_fast_forward() {
    return g_plugin && g_fast_forward.load(std::memory_order_relaxed);
}

void nds_title_plugin_latch_keys(uint16_t pressed) {
    g_host.keys = pressed;
    g_host.screen_dpad = pressed & NDS_KEY_DPAD;
}

void nds_set_screen_dpad(uint16_t pressed) {
    g_host.screen_dpad = pressed & NDS_KEY_DPAD;
}

void nds_title_plugin_latch_touch(uint16_t x, uint16_t y, bool down) {
    if (down && !g_host.touch_down) ++g_touch_downs;
    if (!down && g_host.touch_down) ++g_touch_ups;
    if (down) {
        g_touch_last_x = x;
        g_touch_last_y = y;
    }
    g_host.touch_down = down ? 1u : 0u;
    g_host.touch_x = down ? x : 0u;
    g_host.touch_y = down ? y : 0u;
}

void nds_title_plugin_latch_sticks(float lx, float ly, float rx, float ry) {
    g_host.stick[0][0] = lx;
    g_host.stick[0][1] = ly;
    g_host.stick[1][0] = rx;
    g_host.stick[1][1] = ry;
}

void nds_title_plugin_latch_mouse(float dx, float dy, uint8_t buttons) {
    g_host.mouse_dx += dx;
    g_host.mouse_dy += dy;
    g_host.mouse_buttons = buttons;
}

void nds_title_plugin_latch_pointer(float x, float y, bool over) {
    if (over) {
        g_host.mouse_x = x;
        g_host.mouse_y = y;
    }
    g_host.mouse_over = over ? 1u : 0u;
}

void nds_title_plugin_latch_wheel(float notches) { g_host.wheel += notches; }

void nds_title_plugin_latch_key(int scancode, bool down) {
    if (scancode >= 0 && scancode < NDS_TITLE_KEYBOARD_SIZE)
        g_keyboard[scancode] = down ? 1u : 0u;
}

int nds_title_plugin_action_count() {
    return g_plugin && g_plugin->actions ? std::min(g_plugin->action_count, 32) : 0;
}

const NdsTitleAction* nds_title_plugin_action(int index) {
    return index >= 0 && index < nds_title_plugin_action_count()
               ? &g_plugin->actions[index]
               : nullptr;
}

void nds_title_plugin_latch_actions(uint32_t held) {
    g_actions_pressed |= held & ~g_host.actions;
    g_host.actions = held;
}

void nds_title_plugin_set_action_labels(std::vector<std::string> labels, bool pad) {
    g_action_labels = std::move(labels);
    g_action_labels_pad = pad;
}

void nds_title_plugin_set_pad_style(NdsPadStyle style) { g_pad_style = style; }

void nds_title_plugin_set_control_label(const std::string& id, std::string label, bool pad) {
    g_control_labels[id] = {std::move(label), pad};
}

uint32_t nds_title_plugin_take_keep_moment() { return g_keep_moment.exchange(0); }

uint32_t nds_title_plugin_take_go_back() { return g_go_back.exchange(0); }

void nds_title_plugin_note_restored(uint32_t moment) { g_restored = moment; }

int nds_title_plugin_pad_pointer() {
    return g_plugin ? g_pad_pointer.load(std::memory_order_relaxed) : 0;
}

void nds_title_plugin_release_keys() {
    g_host.actions = g_actions_pressed = 0;
    std::fill(std::begin(g_keyboard), std::end(g_keyboard), uint8_t{0});
}

void nds_title_plugin_vblank() {
    if (!g_plugin) return;
    ++g_frame;
    NdsTitleInput io = g_host;
    io.actions |= g_actions_pressed;
    g_actions_pressed = 0;
    io.restored = g_restored;
    g_restored = 0;
    // Motion is per frame: what moved since the last VBlank.
    g_host.mouse_dx = 0.0f;
    g_host.mouse_dy = 0.0f;
    g_host.wheel = 0.0f;
    if (g_plugin->frame) g_plugin->frame(&kHost, &io);
    g_pad_pointer.store(io.pad_pointer, std::memory_order_relaxed);
    nds_apply_guest_keys(static_cast<uint16_t>(0x0FFFu & ~io.keys));
    nds_apply_guest_touch(io.touch_x, io.touch_y, io.touch_down != 0);
}

bool nds_title_plugin_present(const NdsTitleDraw* draw) {
    g_presented = g_plugin && g_plugin->present && draw &&
                  g_plugin->present(&kHost, draw) != 0;
    return g_presented;
}

uint16_t nds_title_plugin_wide_3d_width() {
    return g_plugin ? g_plugin->wide_3d_width : 0;
}

bool nds_title_plugin_presented() { return g_plugin && g_presented; }

int nds_title_plugin_pointer(float canvas_x, float canvas_y, uint16_t* x,
                             uint16_t* y) {
    if (!g_plugin || !g_presented) return -1;
    if (!g_plugin->pointer) return 0;
    return g_plugin->pointer(canvas_x, canvas_y, x, y) ? 1 : 0;
}

int nds_title_plugin_option_count() {
    return g_plugin && g_plugin->options && g_plugin->get_option &&
                   g_plugin->set_option
               ? g_plugin->option_count
               : 0;
}

const NdsTitleOption* nds_title_plugin_option(int index) {
    return index >= 0 && index < nds_title_plugin_option_count()
               ? &g_plugin->options[index]
               : nullptr;
}

int nds_title_plugin_get_option(int index) {
    return nds_title_plugin_option(index) ? g_plugin->get_option(index) : 0;
}

void nds_title_plugin_set_option(int index, int value, bool saved) {
    const NdsTitleOption* option = nds_title_plugin_option(index);
    if (option && value >= 0 && value < option->count)
        g_plugin->set_option(index, value, saved ? 1 : 0);
}

bool nds_title_plugin_describes() { return g_plugin && g_plugin->describe; }

std::string nds_title_plugin_describe() {
    char text[160] = {};
    if (!nds_title_plugin_describes() ||
        !g_plugin->describe(&kHost, text, sizeof(text)))
        return {};
    text[sizeof(text) - 1] = 0;
    return text;
}

std::vector<NdsTitleAchievement> nds_title_plugin_achievements() {
    std::vector<NdsTitleAchievement> all;
    if (!g_plugin || !g_plugin->achievement) return all;
    for (int i = 0; i < 1000; ++i) {
        NdsTitleAchievement a{};
        if (!g_plugin->achievement(i, &a)) break;
        a.title[sizeof(a.title) - 1] = a.detail[sizeof(a.detail) - 1] = 0;
        all.push_back(a);
    }
    return all;
}

bool nds_title_plugin_take_notice(NdsTitleNotice* out) {
    const std::lock_guard<std::mutex> hold(g_notices_lock);
    if (g_notices.empty()) return false;
    *out = std::move(g_notices.front());
    g_notices.pop_front();
    return true;
}

bool nds_title_plugin_has_chapters() { return g_plugin && g_plugin->chapters; }

bool nds_title_plugin_take_chapter(NdsTitleChapter* out) {
    const std::lock_guard<std::mutex> hold(g_notices_lock);
    if (!g_chapter.number) return false;
    *out = std::move(g_chapter);
    g_chapter = {};
    return true;
}

std::string nds_title_plugin_status() {
    if (!g_plugin) return {};
    std::string out = g_plugin->name;
    if (g_plugin->status) {
        char buf[512] = {};
        g_plugin->status(buf, sizeof(buf));
        out += ": ";
        out += buf;
    }
    if (g_writes) out += " [" + std::to_string(g_writes) + " guest writes]";
    if (g_touch_downs)
        out += " [stylus " + std::to_string(g_touch_downs) + " down/" +
               std::to_string(g_touch_ups) + " up, last (" +
               std::to_string(g_touch_last_x) + ", " +
               std::to_string(g_touch_last_y) + ")" +
               (g_host.touch_down ? " held" : "") + "]";
    return out;
}
