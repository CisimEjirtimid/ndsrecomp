#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "input_actions.h"

struct NdsTitleAchievement;
struct NdsTitlePlugin;

// The plugins built in, one per cartridge at most (written by CMake, see
// NDS_TITLE_PLUGIN_DIRS).
using NdsTitlePluginEntry = const NdsTitlePlugin* (*)();
extern const NdsTitlePluginEntry g_nds_title_plugins[];
extern const unsigned g_nds_title_plugin_count;

// Runner side of the title plugin ABI (plugin_api/nds_title_plugin.h).
//
// While a plugin is active, player input is latched instead of reaching the
// guest at once: nds_set_key_mask / nds_set_touch record the host state, and
// at the start of every VBlank the plugin sees it and decides what the
// guest gets for the next frame. Without an active plugin nothing changes.

// Starts the built-in plugin written for `rom_sha1`, when `enabled` and there
// is one. Returns whether a plugin is now active.
bool nds_title_plugin_init(const std::string& rom_sha1, bool enabled);
bool nds_title_plugin_active();

// Called from nds_set_key_mask / nds_set_touch while a plugin is active.
void nds_title_plugin_latch_keys(uint16_t pressed);
void nds_title_plugin_latch_touch(uint16_t x, uint16_t y, bool down);
// The D-pad relative to the screen as shown (before book-layout turning).
// nds_set_key_mask resets it to the guest D-pad; the frontend overrides it.
void nds_set_screen_dpad(uint16_t pressed);
// Analog sticks (dead zone applied, -1..1) and mouse motion (accumulated
// until the next VBlank) / buttons (NDS_MOUSE_*), for NdsTitleInput.
void nds_title_plugin_latch_sticks(float lx, float ly, float rx, float ry);
void nds_title_plugin_latch_mouse(float dx, float dy, uint8_t buttons);
// The mouse position in canvas pixels (over = 0 once it leaves the window),
// wheel notches (accumulated until the next VBlank), and host keys by SDL
// scancode; release_keys clears them all (the runner's menu took the
// keyboard).
void nds_title_plugin_latch_pointer(float x, float y, bool over);
void nds_title_plugin_latch_wheel(float notches);
void nds_title_plugin_latch_key(int scancode, bool down);
void nds_title_plugin_release_keys();
// The plugin's actions (NdsTitleAction): which are held, bit per action, and
// what the hints name for each (`pad`: a pad button).
struct NdsTitleAction;
int nds_title_plugin_action_count();
const NdsTitleAction* nds_title_plugin_action(int index);
void nds_title_plugin_latch_actions(uint32_t held);
void nds_title_plugin_set_action_labels(std::vector<std::string> labels, bool pad);
// Whose buttons pad_symbol draws.
void nds_title_plugin_set_pad_style(NdsPadStyle style);
void nds_title_plugin_set_control_label(const std::string& id, std::string label, bool pad);
// NDS_POINTER_*, as the plugin last asked.
int nds_title_plugin_pad_pointer();
// The plugin asks the runner to run as fast as it can (host->fast_forward).
bool nds_title_plugin_fast_forward();

// The plugin's moments (host->keep_moment, go_back), for the frontend to
// serve between frames: the id asked for since the last call, or 0.
uint32_t nds_title_plugin_take_keep_moment();
uint32_t nds_title_plugin_take_go_back();
// The machine was put at another moment (NdsTitleInput.restored).
void nds_title_plugin_note_restored(uint32_t moment);

// VBlank start, before the VBlank IRQ: run the plugin and apply its input.
void nds_title_plugin_vblank();

struct NdsTitleDraw;
// Frontend presentation: true when the plugin drew the whole canvas.
bool nds_title_plugin_present(const NdsTitleDraw* draw);
// The host 3D raster width the plugin needs (0 = native).
uint16_t nds_title_plugin_wide_3d_width();
// Whether the plugin drew the last presented frame (it then owns the mouse).
bool nds_title_plugin_presented();
// After a plugin-presented frame: -1 = not handled (frontend mapping), 0 = no
// touch, 1 = touch at *x, *y.
int nds_title_plugin_pointer(float canvas_x, float canvas_y, uint16_t* x,
                             uint16_t* y);

// The plugin's settings (NdsTitleOption). `value` is an index into the
// option's values; `saved`: brought back from an earlier session.
struct NdsTitleOption;
int nds_title_plugin_option_count();
const NdsTitleOption* nds_title_plugin_option(int index);
int nds_title_plugin_get_option(int index);
void nds_title_plugin_set_option(int index, int value, bool saved);
// Whether the plugin says what is being played, and its words for it (empty
// at the title screen).
bool nds_title_plugin_describes();
std::string nds_title_plugin_describe();

// The plugin's achievements as they stand (none: no page for them), and the
// oldest notice it asked for that was not taken yet.
std::vector<NdsTitleAchievement> nds_title_plugin_achievements();
struct NdsTitleNotice {
    std::string title, detail;
};
bool nds_title_plugin_take_notice(NdsTitleNotice* out);

// Whether the plugin says where chapters start, and what it asked for since
// the last call: false for nothing, an empty title for the picture alone.
bool nds_title_plugin_has_chapters();
struct NdsTitleChapter {
    unsigned number = 0;
    std::string title;
};
bool nds_title_plugin_take_chapter(NdsTitleChapter* out);

// "<name>: <plugin status>", or empty when no plugin is active.
std::string nds_title_plugin_status();
