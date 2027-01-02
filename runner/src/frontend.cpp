#include "frontend.h"
#include "shared_input_event.h"
#include <ctime>
#include <recomp_audio_native_queue.hpp>
#include "host_profile.h"
#include "frontend_window_size.h"
#include "arm9_native.h"
#if defined(NDS_PLATFORM_EXTENSION)
#include "platform_extension.h"
#endif
#include "cpu_render_handoff.h"
#include "execution_model.h"
#include "standard_review.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "book_layout.h"
#include "debug_server.h"
#include "diagnostics.h"
#include "headroom.h"
#include "path_audit.h"
#include "gpu2d.h"
#include "gpu3d.h"
#include "melonds_compute/TextureUpscale.h"
#include "io.h"
#include "profile_report.h"
#include "relative_mouse_touch.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "savestate_slots.h"
#include "host_menu.h"
#if defined(NDS_RA_CLIENT_NAME)
#include "retro_achievements.h"
#endif
#include "ui_canvas.h"
#include "spu.h"
#include "title_patches.h"
#include "nds_title_plugin.h"
#include "input_actions.h"
#include "title_plugin.h"
#if defined(NDS_HAVE_COMPUTE_RENDERER)
#include "melonds_compute/ComputeHost.h"
#include "melonds_compute/CpuSurvivorHost.h"
#include "gpu3d_survivors.h"
#endif
#include <retro_presentation/png.h>

bool nds_capture_write_png(const std::string& path, const uint32_t* pixels,
                           int width, int height) {
    return rp_png_write_argb(path.c_str(), pixels, width, height, width) == 0;
}

namespace {
// Written per presented frame by the frontend loop, read from the same
// thread by the `frontend_stats` debug command at the debug_pump() safe
// point. Stays all-zero (active=0) when no frontend is running.
NdsFrontendLiveStats g_live_stats{};
// Accessed only by the SDL/frontend owner, including debug_pump callbacks.
bool g_frontend_paused = false;
NdsFrontendPacingStats g_pacing_stats{};
uint64_t g_pacing_previous_counter = 0;

void record_frontend_pacing(uint64_t counter, uint64_t emu_ticks,
                            uint64_t present_ticks, uint64_t frequency,
                            uint64_t overlapped_work_ticks = 0) {
    if (!g_pacing_stats.armed) return;
    g_pacing_stats.frequency = frequency;
    g_pacing_stats.max_emu_ticks =
        std::max(g_pacing_stats.max_emu_ticks, emu_ticks);
    g_pacing_stats.max_present_ticks =
        std::max(g_pacing_stats.max_present_ticks, present_ticks);
    const auto work_ticks=overlapped_work_ticks ? overlapped_work_ticks : emu_ticks+present_ticks;
    if (work_ticks > frequency / 60u)
        ++g_pacing_stats.work_over_budget;
    const uint64_t work_us = work_ticks * 1000000u / frequency;
    ++g_pacing_stats.work_histogram[std::min<uint64_t>(256u, work_us / 250u)];
    ++g_pacing_stats.work_samples;
    if (work_us <= 13300u) ++g_pacing_stats.work_at_most_13300us;
    if (g_pacing_previous_counter != 0 && counter >= g_pacing_previous_counter) {
        const uint64_t delta = counter - g_pacing_previous_counter;
        g_pacing_stats.max_interval_ticks =
            std::max(g_pacing_stats.max_interval_ticks, delta);
        const uint64_t microseconds = delta * 1000000u / frequency;
        ++g_pacing_stats.interval_histogram[std::min<uint64_t>(256u, microseconds / 250u)];
        constexpr uint64_t bounds[] = {17000, 20000, 25000, 33334, 50000};
        unsigned bucket = 0;
        while (bucket < 5 && microseconds > bounds[bucket]) ++bucket;
        ++g_pacing_stats.interval_buckets[bucket];
        ++g_pacing_stats.samples;
    }
    g_pacing_previous_counter = counter;
}
NdsFrontendBlackBandCapture g_black_band{};
NdsFrontendInputDebugState g_input_debug{};

// ---- Presented-frame digest ring (frontend.h) ----------------------------
constexpr uint32_t kFrameDigestRing = 8192;   // ~136 s at 60 fps
NdsFrontendFrameDigest g_frame_digests[kFrameDigestRing];
std::atomic<uint64_t> g_frame_digest_count{0};
// Incremented on every successful savestate LOAD. Two processes launched
// independently present a different number of frames before the load lands, so
// the epoch, not the frame index, is what aligns their digest streams.
uint32_t g_frame_digest_epoch = 0;
// Latched once, at the first present, from the environment: the ring covers
// the whole process life or none of it. Never armed by a probe.
int g_frame_digest_enabled = -1;

bool frame_digest_enabled() {
    if (g_frame_digest_enabled < 0) {
        const char* const value = std::getenv("NDS_FRAME_HASH");
        g_frame_digest_enabled =
            (value && value[0] == '1' && value[1] == '\0') ? 1 : 0;
    }
    return g_frame_digest_enabled != 0;
}

// FNV-1a over 32-bit words. Chosen for being trivially reproducible from a
// Python-side reimplementation, not for cryptographic strength.
uint64_t digest_words(const uint32_t* words, size_t count, uint64_t seed) {
    uint64_t h = seed;
    for (size_t i = 0; i < count; ++i) {
        h ^= words[i];
        h *= 1099511628211ull;
    }
    return h;
}

void record_frame_digest(uint64_t frame, const uint32_t* top, uint32_t top_w,
                         const uint32_t* bottom, uint32_t bottom_w,
                         bool direct_present,
                         const NdsGpu2dHdFrame* owned_hd = nullptr,
                         bool owned = false) {
    if (!frame_digest_enabled()) return;
    NdsGpu2dHdFrame hd{};
    const bool have_hd = owned ? (owned_hd ? (hd=*owned_hd,true) : false)
                               : nds_gpu2d_hd_frame_peek(&hd);
    NdsFrontendFrameDigest entry{};
    entry.frame = frame;
    entry.top_width = top_w;
    entry.bottom_width = bottom_w;
    entry.flags = (direct_present ? NDS_FRAME_DIGEST_DIRECT_PRESENT : 0u) |
                  (have_hd ? NDS_FRAME_DIGEST_HD : 0u);
    entry.epoch = g_frame_digest_epoch;
    // On a direct-present frame the top surface lives on the GPU and
    // `top_pixels` is still the 256-wide native framebuffer, while `top_width`
    // has already been widened for the presenter's geometry. Hashing top_width
    // words would read past the native buffer.
    const uint32_t top_hash_width = direct_present ? 256u : top_w;
    if (top)
        entry.top_hash = digest_words(
            top, static_cast<size_t>(top_hash_width) * 192u,
            1469598103934665603ull);
    if (bottom)
        entry.bottom_hash = digest_words(
            bottom, static_cast<size_t>(bottom_w) * 192u,
            1469598103934665603ull);
    if (have_hd && hd.top_pixels && hd.below_pixels) {
        const size_t words = static_cast<size_t>(hd.width) * 192u * 2u;
        uint64_t h = digest_words(hd.top_pixels, words,
                                  1469598103934665603ull);
        h = digest_words(hd.below_pixels, words, h);
        const uint32_t tail[7] = {
            hd.width, hd.priority_3d, hd.order_3d, hd.bldcnt,
            hd.master_bright,
            static_cast<uint32_t>(hd.eva) | (uint32_t{hd.evb} << 8) |
                (uint32_t{hd.evy} << 16),
            hd.render_xpos,
        };
        entry.hd_hash = digest_words(tail, 7, h);
    }
    const uint64_t index =
        g_frame_digest_count.load(std::memory_order_relaxed);
    g_frame_digests[index % kFrameDigestRing] = entry;
    g_frame_digest_count.store(index + 1, std::memory_order_release);
}

void observe_top_black_bands(const uint32_t* pixels, uint64_t frame,
                             uint64_t system_timestamp = UINT64_MAX) {
    if (!g_black_band.enabled || !pixels) return;
    ++g_black_band.scanned_frames;

    uint32_t current_start = 0;
    uint32_t current_rows = 0;
    uint32_t longest_start = 0;
    uint32_t longest_rows = 0;
    for (uint32_t y = 0; y < 192; ++y) {
        uint32_t black_pixels = 0;
        for (uint32_t x = 0; x < 256; ++x) {
            if ((pixels[y * 256 + x] & 0x00FFFFFFu) == 0)
                ++black_pixels;
        }
        if (black_pixels >= 252) {
            if (current_rows == 0) current_start = y;
            ++current_rows;
            if (current_rows > longest_rows) {
                longest_start = current_start;
                longest_rows = current_rows;
            }
        } else {
            current_rows = 0;
        }
    }

    // Ignore an intentional full-screen fade. The reported artifact is a
    // partial band surrounded by otherwise-published image rows.
    if (longest_rows < 8 || longest_rows >= 192) return;
    ++g_black_band.band_frames;
    if (longest_rows <= g_black_band.worst_row_count) return;
    g_black_band.has_capture = 1;
    g_black_band.worst_frame = frame;
    g_black_band.worst_system_timestamp = system_timestamp == UINT64_MAX
        ? scheduler_system_timestamp() : system_timestamp;
    g_black_band.worst_start_row = longest_start;
    g_black_band.worst_row_count = longest_rows;
    std::memcpy(g_black_band.top_pixels, pixels,
                sizeof(g_black_band.top_pixels));
}
}  // namespace

#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
#define SDL_MAIN_HANDLED
#if defined(NDS_HAVE_SDL3)
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#else
#include <SDL.h>
#endif
#include "recomp_runtime_ui.h"

#include "frontend_latency.h"
#include "frontend_window_pair.h"
#include "presentation_geometry.h"
#include <retro_presentation/pacing.h>

namespace {

#if defined(NDS_HAVE_SDL3)
#undef SDL_GameController
#undef SDL_GameControllerButton
#undef SDL_GameControllerClose
#undef SDL_GameControllerGetAxis
#undef SDL_GameControllerName
#undef SDL_GameControllerOpen
#undef SDL_CONTROLLER_AXIS_LEFTX
#undef SDL_CONTROLLER_AXIS_LEFTY
#undef SDL_CONTROLLER_AXIS_RIGHTX
#undef SDL_CONTROLLER_AXIS_RIGHTY
#undef SDL_CONTROLLER_AXIS_TRIGGERLEFT
#undef SDL_CONTROLLER_AXIS_TRIGGERRIGHT
#undef SDL_CONTROLLER_BUTTON_A
#undef SDL_CONTROLLER_BUTTON_B
#undef SDL_CONTROLLER_BUTTON_BACK
#undef SDL_CONTROLLER_BUTTON_DPAD_DOWN
#undef SDL_CONTROLLER_BUTTON_DPAD_LEFT
#undef SDL_CONTROLLER_BUTTON_DPAD_RIGHT
#undef SDL_CONTROLLER_BUTTON_DPAD_UP
#undef SDL_CONTROLLER_BUTTON_INVALID
#undef SDL_CONTROLLER_BUTTON_LEFTSHOULDER
#undef SDL_CONTROLLER_BUTTON_LEFTSTICK
#undef SDL_CONTROLLER_BUTTON_RIGHTSHOULDER
#undef SDL_CONTROLLER_BUTTON_RIGHTSTICK
#undef SDL_CONTROLLER_BUTTON_START
#undef SDL_CONTROLLER_BUTTON_X
#undef SDL_CONTROLLER_BUTTON_Y
#undef SDL_CONTROLLERBUTTONDOWN
#undef SDL_CONTROLLERBUTTONUP
#undef SDL_CONTROLLERDEVICEADDED
#undef SDL_CONTROLLERDEVICEREMOVED
#undef SDL_KEYDOWN
#undef SDL_KEYUP
#undef SDL_MOUSEBUTTONDOWN
#undef SDL_MOUSEBUTTONUP
#undef SDL_MOUSEMOTION
#undef SDL_MOUSEWHEEL
#undef SDL_QUIT
#undef SDL_FALSE
#undef SDL_TRUE
#undef SDL_INIT_GAMECONTROLLER
#undef SDL_ScaleModeNearest
#undef SDL_WINDOW_ALLOW_HIGHDPI
#undef AUDIO_S16SYS
#define SDL_GameController SDL_Gamepad
#define SDL_GameControllerButton SDL_GamepadButton
#define SDL_GameControllerClose SDL_CloseGamepad
#define SDL_GameControllerGetAxis SDL_GetGamepadAxis
#define SDL_GameControllerName SDL_GetGamepadName
#define SDL_GameControllerOpen SDL_OpenGamepad
#define SDL_CONTROLLER_AXIS_LEFTX SDL_GAMEPAD_AXIS_LEFTX
#define SDL_CONTROLLER_AXIS_LEFTY SDL_GAMEPAD_AXIS_LEFTY
#define SDL_CONTROLLER_AXIS_RIGHTX SDL_GAMEPAD_AXIS_RIGHTX
#define SDL_CONTROLLER_AXIS_RIGHTY SDL_GAMEPAD_AXIS_RIGHTY
#define SDL_CONTROLLER_AXIS_TRIGGERLEFT SDL_GAMEPAD_AXIS_LEFT_TRIGGER
#define SDL_CONTROLLER_AXIS_TRIGGERRIGHT SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
#define SDL_CONTROLLER_BUTTON_A SDL_GAMEPAD_BUTTON_SOUTH
#define SDL_CONTROLLER_BUTTON_B SDL_GAMEPAD_BUTTON_EAST
#define SDL_CONTROLLER_BUTTON_BACK SDL_GAMEPAD_BUTTON_BACK
#define SDL_CONTROLLER_BUTTON_DPAD_DOWN SDL_GAMEPAD_BUTTON_DPAD_DOWN
#define SDL_CONTROLLER_BUTTON_DPAD_LEFT SDL_GAMEPAD_BUTTON_DPAD_LEFT
#define SDL_CONTROLLER_BUTTON_DPAD_RIGHT SDL_GAMEPAD_BUTTON_DPAD_RIGHT
#define SDL_CONTROLLER_BUTTON_DPAD_UP SDL_GAMEPAD_BUTTON_DPAD_UP
#define SDL_CONTROLLER_BUTTON_INVALID SDL_GAMEPAD_BUTTON_INVALID
#define SDL_CONTROLLER_BUTTON_LEFTSHOULDER SDL_GAMEPAD_BUTTON_LEFT_SHOULDER
#define SDL_CONTROLLER_BUTTON_LEFTSTICK SDL_GAMEPAD_BUTTON_LEFT_STICK
#define SDL_CONTROLLER_BUTTON_RIGHTSHOULDER SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER
#define SDL_CONTROLLER_BUTTON_RIGHTSTICK SDL_GAMEPAD_BUTTON_RIGHT_STICK
#define SDL_CONTROLLER_BUTTON_START SDL_GAMEPAD_BUTTON_START
#define SDL_CONTROLLER_BUTTON_X SDL_GAMEPAD_BUTTON_WEST
#define SDL_CONTROLLER_BUTTON_Y SDL_GAMEPAD_BUTTON_NORTH
#define SDL_CONTROLLERBUTTONDOWN SDL_EVENT_GAMEPAD_BUTTON_DOWN
#define SDL_CONTROLLERBUTTONUP SDL_EVENT_GAMEPAD_BUTTON_UP
#define SDL_CONTROLLERDEVICEADDED SDL_EVENT_GAMEPAD_ADDED
#define SDL_CONTROLLERDEVICEREMOVED SDL_EVENT_GAMEPAD_REMOVED
#define SDL_KEYDOWN SDL_EVENT_KEY_DOWN
#define SDL_KEYUP SDL_EVENT_KEY_UP
#define SDL_MOUSEBUTTONDOWN SDL_EVENT_MOUSE_BUTTON_DOWN
#define SDL_MOUSEBUTTONUP SDL_EVENT_MOUSE_BUTTON_UP
#define SDL_MOUSEMOTION SDL_EVENT_MOUSE_MOTION
#define SDL_MOUSEWHEEL SDL_EVENT_MOUSE_WHEEL
#define SDL_QUIT SDL_EVENT_QUIT
#define SDL_FALSE false
#define SDL_TRUE true
#define SDL_INIT_GAMECONTROLLER SDL_INIT_GAMEPAD
#define SDL_ScaleModeNearest SDL_SCALEMODE_NEAREST
#define SDL_WINDOW_ALLOW_HIGHDPI SDL_WINDOW_HIGH_PIXEL_DENSITY
#define AUDIO_S16SYS SDL_AUDIO_S16
#else
#define SDL_EVENT_WINDOW_CLOSE_REQUESTED SDL_WINDOWEVENT_CLOSE
#define SDL_EVENT_WINDOW_FOCUS_GAINED SDL_WINDOWEVENT_FOCUS_GAINED
#define SDL_EVENT_WINDOW_FOCUS_LOST SDL_WINDOWEVENT_FOCUS_LOST
#define SDL_EVENT_WINDOW_MOUSE_LEAVE SDL_WINDOWEVENT_LEAVE
#endif

constexpr int kScreenWidth = 256;
constexpr int kScreenHeight = 192;

enum class MphPrimeInputKind : uint8_t {
    None,
    Key,
    Mouse,
};

struct MphPrimeBinding {
    MphPrimeInputKind kind = MphPrimeInputKind::None;
    SDL_Scancode key = SDL_SCANCODE_UNKNOWN;
    uint8_t mouse = 0;
};

enum class MphPrimeAction : uint8_t {
    MoveForward,
    MoveBack,
    MoveLeft,
    MoveRight,
    Jump,
    MorphBall,
    BoostZoom,
    ScanVisor,
    UiLeft,
    UiRight,
    UiOk,
    Shoot,
    ScanShoot,
    Beam,
    Missile,
    Weapon1,
    Weapon2,
    Weapon3,
    Weapon4,
    Weapon5,
    Weapon6,
    VirtualStylus,
    Menu,
    Count,
};

struct MphPrimeBindingSet {
    std::array<MphPrimeBinding,
               static_cast<size_t>(MphPrimeAction::Count)> bindings{};
    bool valid = true;
};

struct MphTouchStep {
    uint16_t x = 0;
    uint16_t y = 0;
    bool down = false;
    uint8_t frames = 0;
};

struct MphTouchSequence {
    std::array<MphTouchStep, 6> steps{};
    uint8_t count = 0;
    uint8_t index = 0;
    uint8_t remaining = 0;

    bool active() const { return index < count; }

    void start(std::initializer_list<MphTouchStep> source) {
        count = static_cast<uint8_t>(
            std::min(source.size(), steps.size()));
        std::copy_n(source.begin(), count, steps.begin());
        index = 0;
        remaining = count ? steps[0].frames : 0;
    }

    void tick() {
        if (!active()) return;
        const MphTouchStep& step = steps[index];
        nds_set_touch(step.x, step.y, step.down);
        if (remaining > 0) --remaining;
        if (remaining == 0) {
            ++index;
            if (active()) remaining = steps[index].frames;
        }
    }
};

std::string binding_name_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       if (c == '_' || c == '-') return ' ';
                       return static_cast<char>(std::tolower(c));
                   });
    while (!value.empty() && value.front() == ' ') value.erase(value.begin());
    while (!value.empty() && value.back() == ' ') value.pop_back();
    return value;
}

SDL_Scancode scancode_from_binding_name(const std::string& value) {
    const std::string normalized = binding_name_lower(value);
    SDL_Scancode key = SDL_GetScancodeFromName(value.c_str());
    if (key != SDL_SCANCODE_UNKNOWN)
        return key;
    if (normalized.size() == 1) {
        const char c = normalized[0];
        if (c >= 'a' && c <= 'z') {
            return static_cast<SDL_Scancode>(
                SDL_SCANCODE_A + (c - 'a'));
        }
        if (c >= '1' && c <= '9') {
            return static_cast<SDL_Scancode>(
                SDL_SCANCODE_1 + (c - '1'));
        }
        if (c == '0')
            return SDL_SCANCODE_0;
    }
    if (normalized == "ctrl" || normalized == "control" ||
        normalized == "left ctrl" || normalized == "left control") {
        return SDL_SCANCODE_LCTRL;
    }
    if (normalized == "right ctrl" || normalized == "right control")
        return SDL_SCANCODE_RCTRL;
    if (normalized == "shift" || normalized == "left shift")
        return SDL_SCANCODE_LSHIFT;
    if (normalized == "right shift")
        return SDL_SCANCODE_RSHIFT;
    if (normalized == "space")
        return SDL_SCANCODE_SPACE;
    if (normalized == "tab")
        return SDL_SCANCODE_TAB;
    if (normalized == "enter" || normalized == "return")
        return SDL_SCANCODE_RETURN;
    if (normalized == "backspace")
        return SDL_SCANCODE_BACKSPACE;
    return SDL_SCANCODE_UNKNOWN;
}

MphPrimeBinding parse_mph_prime_binding(const std::string& value) {
    const std::string normalized = binding_name_lower(value);
    if (normalized.empty() || normalized == "none" ||
        normalized == "unbound") {
        return {};
    }
    if (normalized == "mouse left" || normalized == "left mouse")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_LEFT};
    if (normalized == "mouse right" || normalized == "right mouse")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_RIGHT};
    if (normalized == "mouse middle" || normalized == "middle mouse")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_MIDDLE};
    if (normalized == "mouse 4")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_X1};
    if (normalized == "mouse 5")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_X2};

    SDL_Scancode key = scancode_from_binding_name(value);
    return {key == SDL_SCANCODE_UNKNOWN ? MphPrimeInputKind::None
                                        : MphPrimeInputKind::Key,
            key, 0};
}

// ── Gamepad bindings for Prime Controls actions ─────────────────────────
enum class MphPadInputKind : uint8_t {
    None,
    Button,
    TriggerLeft,
    TriggerRight,
};

struct MphPadBinding {
    MphPadInputKind kind = MphPadInputKind::None;
    SDL_GameControllerButton button = SDL_CONTROLLER_BUTTON_INVALID;
};

struct MphPadBindingSet {
    std::array<MphPadBinding,
               static_cast<size_t>(MphPrimeAction::Count)> bindings{};
    bool valid = true;
};

MphPadBinding parse_mph_pad_binding(const std::string& value,
                                    bool* recognized) {
    if (recognized) *recognized = true;
    const std::string normalized = binding_name_lower(value);
    if (normalized.empty() || normalized == "none" ||
        normalized == "unbound") {
        return {};
    }
    auto button = [](SDL_GameControllerButton b) {
        return MphPadBinding{MphPadInputKind::Button, b};
    };
    if (normalized == "pad a") return button(SDL_CONTROLLER_BUTTON_A);
    if (normalized == "pad b") return button(SDL_CONTROLLER_BUTTON_B);
    if (normalized == "pad x") return button(SDL_CONTROLLER_BUTTON_X);
    if (normalized == "pad y") return button(SDL_CONTROLLER_BUTTON_Y);
    if (normalized == "pad lb")
        return button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    if (normalized == "pad rb")
        return button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    if (normalized == "pad l3")
        return button(SDL_CONTROLLER_BUTTON_LEFTSTICK);
    if (normalized == "pad r3")
        return button(SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    if (normalized == "pad up") return button(SDL_CONTROLLER_BUTTON_DPAD_UP);
    if (normalized == "pad down")
        return button(SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    if (normalized == "pad left")
        return button(SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    if (normalized == "pad right")
        return button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    if (normalized == "pad start")
        return button(SDL_CONTROLLER_BUTTON_START);
    if (normalized == "pad back" || normalized == "pad select")
        return button(SDL_CONTROLLER_BUTTON_BACK);
    if (normalized == "pad lt")
        return {MphPadInputKind::TriggerLeft, SDL_CONTROLLER_BUTTON_INVALID};
    if (normalized == "pad rt")
        return {MphPadInputKind::TriggerRight, SDL_CONTROLLER_BUTTON_INVALID};
    if (recognized) *recognized = false;
    return {};
}

bool pad_binding_matches(const MphPadBinding& binding,
                         MphPadInputKind kind,
                         SDL_GameControllerButton button) {
    if (binding.kind != kind) return false;
    return kind != MphPadInputKind::Button || binding.button == button;
}

MphPadBindingSet make_mph_pad_bindings(
    const NdsMphPrimeControlBindings& source) {
    MphPadBindingSet set{};
    auto put = [&](MphPrimeAction action, const std::string& value) {
        bool recognized = true;
        set.bindings[static_cast<size_t>(action)] =
            parse_mph_pad_binding(value, &recognized);
        if (!recognized) {
            std::fprintf(stderr,
                         "[sdl] invalid MPH Prime Controls pad binding: %s\n",
                         value.c_str());
            set.valid = false;
        }
    };
    put(MphPrimeAction::MoveForward, source.move_forward);
    put(MphPrimeAction::MoveBack, source.move_back);
    put(MphPrimeAction::MoveLeft, source.move_left);
    put(MphPrimeAction::MoveRight, source.move_right);
    put(MphPrimeAction::Jump, source.jump);
    put(MphPrimeAction::MorphBall, source.morph_ball);
    put(MphPrimeAction::BoostZoom, source.boost_zoom);
    put(MphPrimeAction::ScanVisor, source.scan_visor);
    put(MphPrimeAction::UiLeft, source.ui_left);
    put(MphPrimeAction::UiRight, source.ui_right);
    put(MphPrimeAction::UiOk, source.ui_ok);
    put(MphPrimeAction::Shoot, source.shoot);
    put(MphPrimeAction::ScanShoot, source.scan_shoot);
    put(MphPrimeAction::Beam, source.beam);
    put(MphPrimeAction::Missile, source.missile);
    put(MphPrimeAction::Weapon1, source.weapon1);
    put(MphPrimeAction::Weapon2, source.weapon2);
    put(MphPrimeAction::Weapon3, source.weapon3);
    put(MphPrimeAction::Weapon4, source.weapon4);
    put(MphPrimeAction::Weapon5, source.weapon5);
    put(MphPrimeAction::Weapon6, source.weapon6);
    put(MphPrimeAction::VirtualStylus, source.virtual_stylus);
    put(MphPrimeAction::Menu, source.menu);
    return set;
}

bool binding_matches_key(const MphPrimeBinding& binding, SDL_Scancode key) {
    return binding.kind == MphPrimeInputKind::Key && binding.key == key;
}

bool binding_matches_mouse(const MphPrimeBinding& binding, uint8_t button) {
    return binding.kind == MphPrimeInputKind::Mouse &&
           binding.mouse == button;
}

uint16_t mph_prime_hold_mask(MphPrimeAction action) {
    switch (action) {
        case MphPrimeAction::MoveForward: return 1u << 6;  // Up
        case MphPrimeAction::MoveBack:    return 1u << 7;  // Down
        case MphPrimeAction::MoveLeft:    return 1u << 5;  // Left
        case MphPrimeAction::MoveRight:   return 1u << 4;  // Right
        case MphPrimeAction::Jump:        return 1u << 1;  // B
        case MphPrimeAction::BoostZoom:   return 1u << 8;  // R
        case MphPrimeAction::Shoot:
        case MphPrimeAction::ScanShoot:   return 1u << 9;  // L
        case MphPrimeAction::Menu:        return 1u << 3;  // Start
        default:                          return 0;
    }
}

void start_mph_touch_action(MphPrimeAction action,
                            MphTouchSequence& sequence) {
    const MphTouchStep up{0, 0, false, 2};
    auto tap = [&](uint16_t x, uint16_t y, uint8_t touch_frames = 2,
                   uint8_t release_frames = 2) {
        sequence.start({up, {x, y, true, touch_frames},
                        {0, 0, false, release_frames}});
    };
    switch (action) {
        case MphPrimeAction::MorphBall:
            // melonPrimeDS releases late here; boost ball is unreliable if
            // the stylus is restored to aim-center immediately after morph.
            tap(231, 167, 2, 8);
            break;
        case MphPrimeAction::ScanVisor:
            // Hold the visor touch long enough for the transition path that
            // melonPrimeDS handled with a 30-frame loop.
            tap(128, 173, 30, 2);
            break;
        case MphPrimeAction::UiOk:
            tap(128, 142);
            break;
        case MphPrimeAction::UiLeft:
            tap(71, 141);
            break;
        case MphPrimeAction::UiRight:
            tap(185, 141);
            break;
        case MphPrimeAction::Beam:
            if (nds_title_patches_request_mph_weapon(0))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Missile:
            if (nds_title_patches_request_mph_weapon(2))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon1:
            if (nds_title_patches_request_mph_weapon(7))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon2:
            if (nds_title_patches_request_mph_weapon(6))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon3:
            if (nds_title_patches_request_mph_weapon(5))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon4:
            if (nds_title_patches_request_mph_weapon(4))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon5:
            if (nds_title_patches_request_mph_weapon(3))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon6:
            if (nds_title_patches_request_mph_weapon(1))
                sequence.start({up, {128, 96, true, 2}});
            break;
        default:
            break;
    }
}

MphPrimeBindingSet make_mph_prime_bindings(
    const NdsMphPrimeControlBindings& source) {
    MphPrimeBindingSet set{};
    auto put = [&](MphPrimeAction action, const std::string& value) {
        MphPrimeBinding binding = parse_mph_prime_binding(value);
        if (binding.kind == MphPrimeInputKind::None &&
            binding_name_lower(value) != "none" &&
            binding_name_lower(value) != "unbound") {
            std::fprintf(stderr,
                         "[sdl] invalid MPH Prime Controls binding: %s\n",
                         value.c_str());
            set.valid = false;
        }
        set.bindings[static_cast<size_t>(action)] = binding;
    };
    put(MphPrimeAction::MoveForward, source.move_forward);
    put(MphPrimeAction::MoveBack, source.move_back);
    put(MphPrimeAction::MoveLeft, source.move_left);
    put(MphPrimeAction::MoveRight, source.move_right);
    put(MphPrimeAction::Jump, source.jump);
    put(MphPrimeAction::MorphBall, source.morph_ball);
    put(MphPrimeAction::BoostZoom, source.boost_zoom);
    put(MphPrimeAction::ScanVisor, source.scan_visor);
    put(MphPrimeAction::UiLeft, source.ui_left);
    put(MphPrimeAction::UiRight, source.ui_right);
    put(MphPrimeAction::UiOk, source.ui_ok);
    put(MphPrimeAction::Shoot, source.shoot);
    put(MphPrimeAction::ScanShoot, source.scan_shoot);
    put(MphPrimeAction::Beam, source.beam);
    put(MphPrimeAction::Missile, source.missile);
    put(MphPrimeAction::Weapon1, source.weapon1);
    put(MphPrimeAction::Weapon2, source.weapon2);
    put(MphPrimeAction::Weapon3, source.weapon3);
    put(MphPrimeAction::Weapon4, source.weapon4);
    put(MphPrimeAction::Weapon5, source.weapon5);
    put(MphPrimeAction::Weapon6, source.weapon6);
    put(MphPrimeAction::VirtualStylus, source.virtual_stylus);
    put(MphPrimeAction::Menu, source.menu);
    return set;
}
constexpr int kWindowScale = 2;
constexpr uint64_t kSystemCyclesPerFrame = 2130ull * 263ull;
constexpr uint32_t kSystemClockHz = 33513982u;
constexpr int kAudioFrequency = kSystemClockHz / 1024;
constexpr uint32_t kAudioQueueFrames = 2048;
// Playback starts only once kAudioStartFrames (~1.5 s) are queued. The cold
// boot's frames ~5-131 emulate below real time with a measured cumulative
// production deficit of up to ~1.15 s; prebuffering more than that rides the
// whole window out with zero gaps — the stream stays bit-exact, only the
// initial latency is higher. The bounded drain (see drain_audio) then glides
// the queue back down to the ~63 ms steady-state target over a couple of
// seconds without ever freezing video, well before the Health & Safety
// screen needs interactive input.
constexpr uint32_t kAudioStartFrames = 57344;
constexpr uint32_t kAudioFrameBytes = 2u * sizeof(int16_t);
constexpr uint32_t kAudioCapacityFrames = 65536;

struct AudioQueue
#if !defined(NDS_HAVE_SDL3)
    : recomp_audio_native::StereoRing<kAudioCapacityFrames>
#endif
{
    // Host output only. Consumption, guest mixing and pacing remain active.
    bool output_muted = false;
    std::atomic<int> volume{100};
    std::atomic<uint64_t> underruns{0};
    std::atomic<bool> started{false};
};

#if defined(NDS_HAVE_SDL3)
struct NdsAudioDevice {
    SDL_AudioStream* stream = nullptr;
    explicit operator bool() const { return stream != nullptr; }
};

// SDL3 has no mixer callback that can observe a short read the way the SDL2
// ring-buffer callback below does, but the stream "get" callback carries the
// same fact: additional_amount is how many more bytes the device needs beyond
// what is already queued to satisfy this pull. A nonzero value while playback
// is running is exactly the SDL2 path's `take < requested` condition — the
// device ran dry. Without this the underrun counter would be permanently zero
// under SDL3 and NDS_FRONTEND_REQUIRE_AUDIO would assert nothing.
// Runs on the audio thread; `underruns` is atomic for that reason.
void SDLCALL audio_stream_underrun_callback(void* userdata,
                                            SDL_AudioStream* /*stream*/,
                                            int additional_amount,
                                            int total_amount) {
    if (additional_amount <= 0) return;
    auto* queue = static_cast<AudioQueue*>(userdata);
    if (queue && queue->started.load(std::memory_order_relaxed))
    {
        queue->underruns.fetch_add(1, std::memory_order_relaxed);
        nds_frontend_latency::shortage(additional_amount, total_amount);
    }
}
#else
using NdsAudioDevice = SDL_AudioDeviceID;

void SDLCALL audio_callback(void* userdata, Uint8* stream, int len) {
    // SDL owns this thread, so it cannot be registered at creation; it
    // registers itself the first time it runs instead. One thread_local test
    // per callback, and the whole point is that a mixing stall or an underrun
    // storm becomes attributable to host symbols (host_profile.h).
    static thread_local bool hostprof_registered = false;
    if (!hostprof_registered) {
        hostprof_registered = true;
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_AUDIO);
    }
    auto* queue = static_cast<AudioQueue*>(userdata);
    std::memset(stream, 0, static_cast<size_t>(len));
    if (!queue || len <= 0) return;
    const uint32_t requested = static_cast<uint32_t>(len) / kAudioFrameBytes;
    const uint32_t take = queue->pull(reinterpret_cast<int16_t*>(stream), requested);
    if (queue->output_muted)
        std::memset(stream, 0, static_cast<size_t>(len));
    if (const int volume = queue->volume.load(std::memory_order_relaxed); volume != 100) {
        auto* samples = reinterpret_cast<int16_t*>(stream);
        for (int i = 0; i < len / 2; ++i)
            samples[i] = static_cast<int16_t>(samples[i] * volume / 100);
    }
    if (take < requested && queue->started.load(std::memory_order_relaxed)) {
        queue->underruns.fetch_add(1, std::memory_order_relaxed);
        nds_frontend_latency::shortage(
            static_cast<int>((requested - take) * kAudioFrameBytes), len);
    }
}
#endif

// A pad the debug server plays with, next to (or without) a real one.
struct DebugPad {
    bool used = false;
    float axis[6] = {};
};
DebugPad g_debug_pad;

// The mouse id of the pointer a pad moves.
constexpr uint32_t kPadPointerMouse = 0x4E445350u;

bool sdl_push_event(SDL_Event& event);
void sdl_set_mouse_button_state(SDL_Event& event, bool down);

// A left mouse button or a move (press -1) at window pixels (x, y).
bool push_pointer(uint32_t window_id, float x, float y, int press, bool pad) {
    SDL_Window* window = SDL_GetWindowFromID(window_id);
    int ww = 0, wh = 0, pw = 0, ph = 0;
    if (!window) return false;
    SDL_GetWindowSize(window, &ww, &wh);
#if defined(NDS_HAVE_SDL3)
    SDL_GetWindowSizeInPixels(window, &pw, &ph);
#else
    pw = ww;
    ph = wh;
#endif
    if (pw <= 0 || ph <= 0) return false;
    const uint32_t which = pad ? kPadPointerMouse : 0u;
    SDL_Event event{};
    if (press < 0) {
        event.type = SDL_MOUSEMOTION;
        event.motion.windowID = window_id;
        event.motion.which = which;
        event.motion.x = static_cast<decltype(event.motion.x)>(x * ww / pw);
        event.motion.y = static_cast<decltype(event.motion.y)>(y * wh / ph);
    } else {
        event.type = press ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        event.button.windowID = window_id;
        event.button.which = which;
        event.button.button = SDL_BUTTON_LEFT;
        sdl_set_mouse_button_state(event, press != 0);
        event.button.clicks = 1;
        event.button.x = static_cast<decltype(event.button.x)>(x * ww / pw);
        event.button.y = static_cast<decltype(event.button.y)>(y * wh / ph);
    }
    return sdl_push_event(event);
}

bool sdl_push_event(SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return SDL_PushEvent(&event);
#else
    return SDL_PushEvent(&event) == 1;
#endif
}

bool sdl_init_frontend() {
#if defined(NDS_HAVE_SDL3)
#if defined(_WIN32) && defined(NDS_HAVE_COMPUTE_RENDERER)
    // D3D9Ex target textures can be shared with the current GL context. SDL
    // reads this hint while initializing video, before creating a renderer.
    if(nds_survivor_host_requested())
        SDL_SetHint(SDL_HINT_WINDOWS_USE_D3D9EX,"1");
#endif
    return SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS |
                    SDL_INIT_GAMECONTROLLER);
#else
    return SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS |
                    SDL_INIT_TIMER | SDL_INIT_GAMECONTROLLER) == 0;
#endif
}

bool sdl_set_thread_priority_high() {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
#else
    return SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH) == 0;
#endif
}

bool sdl_set_relative_mouse_mode(SDL_Window* window, bool enabled) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetWindowRelativeMouseMode(window, enabled);
#else
    (void)window;
    return SDL_SetRelativeMouseMode(enabled ? SDL_TRUE : SDL_FALSE) == 0;
#endif
}

SDL_Scancode sdl_event_scancode(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return event.key.scancode;
#else
    return event.key.keysym.scancode;
#endif
}

// Wheel notches, positive away from the user whatever the system's
// "natural scrolling" setting.
float sdl_event_wheel_y(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    const float y = event.wheel.y;
#else
    const float y = event.wheel.preciseY;
#endif
    return event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -y : y;
}

bool sdl_event_shift(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return (event.key.mod & SDL_KMOD_SHIFT) != 0;
#else
    return (event.key.keysym.mod & KMOD_SHIFT) != 0;
#endif
}

bool sdl_event_alt(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return (event.key.mod & SDL_KMOD_ALT) != 0;
#else
    return (event.key.keysym.mod & KMOD_ALT) != 0;
#endif
}

unsigned savestate_function_key(SDL_Scancode scancode) {
    if (scancode < SDL_SCANCODE_F1 || scancode > SDL_SCANCODE_F12)
        return 0u;
    return static_cast<unsigned>(scancode - SDL_SCANCODE_F1) + 1u;
}

void sdl_set_event_scancode(SDL_Event& event, SDL_Scancode key) {
#if defined(NDS_HAVE_SDL3)
    event.key.scancode = key;
    event.key.key = SDL_GetKeyFromScancode(key, SDL_KMOD_NONE, true);
    event.key.down = event.type == SDL_KEYDOWN;
#else
    event.key.keysym.scancode = key;
    event.key.keysym.sym = SDL_GetKeyFromScancode(key);
#endif
}

void sdl_set_mouse_button_state(SDL_Event& event, bool down) {
#if defined(NDS_HAVE_SDL3)
    event.button.down = down;
#else
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
#endif
}

bool sdl_window_event_is(const SDL_Event& event, Uint32 window_event) {
#if defined(NDS_HAVE_SDL3)
    return event.type == window_event;
#else
    return event.type == SDL_WINDOWEVENT && event.window.event == window_event;
#endif
}

void sdl_make_window_event(SDL_Event& event, Uint32 window_event,
                           uint32_t window_id) {
#if defined(NDS_HAVE_SDL3)
    event.type = window_event;
#else
    event.type = SDL_WINDOWEVENT;
    event.window.event = static_cast<Uint8>(window_event);
#endif
    event.window.windowID = window_id;
}

SDL_JoystickID sdl_controller_device_id(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return event.gdevice.which;
#else
    return event.cdevice.which;
#endif
}

uint8_t sdl_controller_button(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return event.gbutton.button;
#else
    return event.cbutton.button;
#endif
}

SDL_JoystickID sdl_controller_id(SDL_GameController* controller) {
#if defined(NDS_HAVE_SDL3)
    return SDL_GetGamepadID(controller);
#else
    return SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
#endif
}

SDL_GameController* open_first_controller() {
#if defined(NDS_HAVE_SDL3)
    int count = 0;
    SDL_JoystickID* gamepads = SDL_GetGamepads(&count);
    if (!gamepads) return nullptr;
    SDL_GameController* controller = nullptr;
    for (int index = 0; index < count && !controller; ++index) {
        if (!SDL_IsGamepad(gamepads[index])) continue;
        controller = SDL_GameControllerOpen(gamepads[index]);
    }
    SDL_free(gamepads);
    if (controller) {
        std::fprintf(stderr, "[sdl] Player 1 controller: %s\n",
                     SDL_GameControllerName(controller));
    }
    return controller;
#else
    for (int index = 0; index < SDL_NumJoysticks(); ++index) {
        if (!SDL_IsGameController(index)) continue;
        if (SDL_GameController* controller = SDL_GameControllerOpen(index)) {
            std::fprintf(stderr, "[sdl] Player 1 controller: %s\n",
                         SDL_GameControllerName(controller));
            return controller;
        }
    }
    return nullptr;
#endif
}

// How the bottom window's logical coordinates reach the touchscreen.
struct TouchMapping {
    NdsScreenLayout layout = NdsScreenLayout::Stacked;
    NdsScreenPlacement placement{};     // every layout but the book ones
    int canvas_height = kScreenWidth;   // book: logical canvas height
    int bottom_width = kScreenWidth;    // bottom screen texture width
};

// The touchscreen pixel under canvas point (x, y); false off the screen.
bool canvas_to_touch(float x, float y, const TouchMapping& mapping, uint16_t* touch_x,
                     uint16_t* touch_y) {
    switch (nds_title_plugin_pointer(x, y, touch_x, touch_y)) {
    case 1: return true;
    case 0: return false;
    default: break;  // the frontend's own layout
    }
    float tx = 0.0f, ty = 0.0f;
    if (nds_screen_layout_is_book(mapping.layout)) {
        const bool left_handed =
            mapping.layout == NdsScreenLayout::BookLeftHanded;
        const NdsLogicalRect area = nds_book_screen_area(
            left_handed, 1, mapping.bottom_width, mapping.canvas_height);
        const float content_left =
            static_cast<float>((mapping.bottom_width - kScreenWidth) / 2);
        if (!nds_book_logical_to_screen(left_handed, area, x, y, &tx, &ty) ||
            tx < content_left || tx >= content_left + kScreenWidth)
            return false;
        tx -= content_left;
    } else if (!nds_screen_touch_position(mapping.placement, mapping.bottom_width, x, y,
                                          &tx, &ty)) {
        return false;
    }
    *touch_x = static_cast<uint16_t>(
        std::clamp<int>(static_cast<int>(tx), 0, kScreenWidth - 1));
    *touch_y = static_cast<uint16_t>(
        std::clamp<int>(static_cast<int>(ty), 0, kScreenHeight - 1));
    return true;
}

void set_touch_from_mouse(float x, float y, bool down,
                          const TouchMapping& mapping) {
    uint16_t touch_x = 0, touch_y = 0;
    if (down && canvas_to_touch(x, y, mapping, &touch_x, &touch_y))
        nds_set_touch(touch_x, touch_y, true);
    else
        nds_set_touch(0, 0, false);
}

uint32_t audio_queue_count(const NdsAudioDevice& device, AudioQueue& queue) {
    if (!device) return 0;
#if defined(NDS_HAVE_SDL3)
    (void)queue;
    const int queued_bytes = SDL_GetAudioStreamQueued(device.stream);
    return queued_bytes > 0
        ? static_cast<uint32_t>(queued_bytes) / kAudioFrameBytes : 0;
#else
    SDL_LockAudioDevice(device);
    const uint32_t count = queue.count;
    SDL_UnlockAudioDevice(device);
    return count;
#endif
}

NdsCapture g_capture;
long g_capture_frame = 0;

struct NativeAudioSink {
    const NdsAudioDevice& device;
    AudioQueue& queue;
    bool pacing = false;
    uint32_t count() { return audio_queue_count(device, queue); }
    void wait() {
        // Source exhaustion begins pacing slack; full-block waits remain idle.
        if (!pacing || !nds_arm9_native_prepare_idle(1000)) SDL_Delay(1);
    }
    recomp_audio_native::Push try_push(const int16_t* samples, uint32_t frames) {
#if defined(NDS_HAVE_SDL3)
        if (kAudioCapacityFrames - count() < frames)
            return recomp_audio_native::Push::Full;
        return SDL_PutAudioStreamData(device.stream, samples,
            static_cast<int>(frames * kAudioFrameBytes))
                ? recomp_audio_native::Push::Done : recomp_audio_native::Push::Failed;
#else
        SDL_LockAudioDevice(device);
        const bool pushed = queue.push(samples, frames);
        SDL_UnlockAudioDevice(device);
        return pushed ? recomp_audio_native::Push::Done : recomp_audio_native::Push::Full;
#endif
    }
};

uint32_t drain_audio(const NdsAudioDevice& device, AudioQueue& queue,
                     bool throttle, uint32_t pace_floor, bool& queue_error,
                     const std::vector<int16_t>* owned_pcm = nullptr) {
    if (g_capture.opt.enabled) {
        // Capture: the mixed output goes to the WAV, never to a device, and
        // nothing paces the loop.
        if (owned_pcm) {
            g_capture.audio(g_capture_frame, owned_pcm->data(), owned_pcm->size() / 2);
            return 0;
        }
        std::array<int16_t, 2048> out{};
        for (;;) {
            const uint32_t n = nds_spu_read_output(out.data(), 1024);
            if (!n) break;
            g_capture.audio(g_capture_frame, out.data(), n);
        }
        return 0;
    }
    if (!device) return 0;
    NativeAudioSink sink{device, queue};
    size_t pcm_offset = 0;
    auto source = [&](int16_t* output, uint32_t capacity) {
        uint32_t frames;
        if (owned_pcm) {
            frames = static_cast<uint32_t>(std::min<size_t>(capacity,
                (owned_pcm->size() - pcm_offset) / 2u));
            if (frames != 0u) {
                std::copy_n(owned_pcm->data() + pcm_offset, frames * 2u, output);
                pcm_offset += frames * 2u;
            }
        } else {
            frames = nds_spu_read_output(output, capacity);
        }
        sink.pacing = frames == 0;
        return frames;
    };
    return recomp_audio_native::drain(sink, source, throttle, pace_floor, queue_error);
}

void clear_audio_queue(const NdsAudioDevice& device, AudioQueue& queue) {
    if (!device) return;
#if defined(NDS_HAVE_SDL3)
    SDL_ClearAudioStream(device.stream);
    (void)queue;
#else
    SDL_LockAudioDevice(device);
    queue.reset();
    SDL_UnlockAudioDevice(device);
#endif
}

void pause_audio(const NdsAudioDevice& device, bool paused) {
    if (!device) return;
#if defined(NDS_HAVE_SDL3)
    if (paused) SDL_PauseAudioStreamDevice(device.stream);
    else SDL_ResumeAudioStreamDevice(device.stream);
#else
    SDL_PauseAudioDevice(device, paused ? 1 : 0);
#endif
}

void close_audio(NdsAudioDevice& device) {
    if (!device) return;
#if defined(NDS_HAVE_SDL3)
    SDL_DestroyAudioStream(device.stream);
    device.stream = nullptr;
#else
    SDL_CloseAudioDevice(device);
    device = 0;
#endif
}

// `percent` of full output; a muted run stays muted.
void set_audio_volume(NdsAudioDevice& device, AudioQueue& queue, int percent) {
    queue.volume.store(percent, std::memory_order_relaxed);
#if defined(NDS_HAVE_SDL3)
    if (device.stream && !queue.output_muted)
        SDL_SetAudioStreamGain(device.stream, percent / 100.0f);
#else
    (void)device;  // the callback scales
#endif
}

NdsAudioDevice open_audio_device(AudioQueue& queue,
                                 const SDL_AudioSpec& want) {
#if defined(NDS_HAVE_SDL3)
    NdsAudioDevice device{};
    device.stream = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, nullptr, nullptr);
    if (device.stream && queue.output_muted &&
        !SDL_SetAudioStreamGain(device.stream, 0.0f)) {
        // An unattended real-device test must never fall back to audible
        // output if the requested per-stream mute cannot be applied.
        std::fprintf(stderr, "[sdl] cannot mute audio output: %s\n", SDL_GetError());
        close_audio(device);
    }
    if (device.stream &&
        !SDL_SetAudioStreamGetCallback(
            device.stream, audio_stream_underrun_callback, &queue)) {
        // Refuse a device that cannot report underruns rather than silently
        // shipping a frontend whose audio gate asserts nothing.
        std::fprintf(stderr,
            "[sdl] audio underrun callback unavailable: %s\n", SDL_GetError());
        close_audio(device);
    }
    return device;
#else
    SDL_AudioSpec got{};
    NdsAudioDevice device = SDL_OpenAudioDevice(nullptr, 0, &want, &got, 0);
    if (device && (got.freq != want.freq || got.format != want.format ||
                   got.channels != want.channels)) {
        std::fprintf(stderr,
            "[sdl] refusing mismatched audio format: want=%d/%u/%u "
            "got=%d/%u/%u\n",
            want.freq, want.format, want.channels,
            got.freq, got.format, got.channels);
        close_audio(device);
    }
    return device;
#endif
}

// The host's microphone (--mic host): recorded at 44100 Hz mono, handed to
// the TSC a frame at a time as melonDS's frontend does (735 samples a frame).
// Opened only on request: a game never gets the PC's microphone by default.
struct HostMic {
#if defined(NDS_HAVE_SDL3)
    SDL_AudioStream* stream = nullptr;
    explicit operator bool() const { return stream != nullptr; }
#else
    SDL_AudioDeviceID device = 0;
    explicit operator bool() const { return device != 0; }
#endif
    std::array<int16_t, 4096> pending{};
    int frame_len = 0;
};

constexpr int kMicFrequency = 44100;
constexpr int kMicFrameSamples = kMicFrequency / 60;   // 735

bool open_host_mic(HostMic& mic) {
    SDL_AudioSpec want{};
    want.freq = kMicFrequency;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
#if defined(NDS_HAVE_SDL3)
    mic.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING,
                                           &want, nullptr, nullptr);
    if (!mic.stream) return false;
    SDL_ResumeAudioStreamDevice(mic.stream);
#else
    SDL_AudioSpec got{};
    want.samples = 1024;
    mic.device = SDL_OpenAudioDevice(nullptr, 1, &want, &got, 0);
    if (!mic.device) return false;
    if (got.freq != want.freq || got.format != want.format ||
        got.channels != want.channels) {
        SDL_CloseAudioDevice(mic.device);
        mic.device = 0;
        return false;
    }
    SDL_PauseAudioDevice(mic.device, 0);
#endif
    return true;
}

void close_host_mic(HostMic& mic) {
#if defined(NDS_HAVE_SDL3)
    if (mic.stream) SDL_DestroyAudioStream(mic.stream);
    mic.stream = nullptr;
#else
    if (mic.device) SDL_CloseAudioDevice(mic.device);
    mic.device = 0;
#endif
}

// Once a frame: the newest frame of recorded samples to the TSC. Older ones
// are dropped so the input never lags; with nothing new the last frame stays.
void feed_host_mic(HostMic& mic) {
    if (!mic) return;
    int16_t* buf = mic.pending.data();
    const int cap = static_cast<int>(mic.pending.size());
    for (;;) {
#if defined(NDS_HAVE_SDL3)
        const int got = SDL_GetAudioStreamData(mic.stream, buf,
                                               cap * int(sizeof(int16_t)));
#else
        const int got = static_cast<int>(SDL_DequeueAudio(
            mic.device, buf, static_cast<Uint32>(cap * sizeof(int16_t))));
#endif
        if (got <= 0) break;
        const int n = got / int(sizeof(int16_t));
        mic.frame_len = std::min(n, kMicFrameSamples);
        if (n < cap) {
            if (n > kMicFrameSamples)
                std::memmove(buf, buf + n - kMicFrameSamples,
                             sizeof(int16_t) * kMicFrameSamples);
            break;
        }
    }
    if (mic.frame_len > 0) nds_mic_input_frame(buf, mic.frame_len);
}

void discard_spu_output() {
    std::array<int16_t, 2048> samples{};
    while (nds_spu_read_output(samples.data(), 1024) != 0) {}
}

uint64_t environment_u64(const char* name) {
    const char* value = std::getenv(name);
    if (!value || !*value) return 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    return end == value ? 0 : static_cast<uint64_t>(parsed);
}

uint64_t framebuffer_rgb_fnv(int screen) {
    const uint32_t* framebuffer = nds_gpu2d_framebuffer(screen);
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < 256u * 192u; ++i) {
        const uint32_t pixel = framebuffer[i];
        const uint8_t rgb[3] = {
            static_cast<uint8_t>(pixel >> 16),
            static_cast<uint8_t>(pixel >> 8),
            static_cast<uint8_t>(pixel),
        };
        for (const uint8_t byte : rgb) {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

constexpr const char* kRuntimeMouseSensitivityKey =
    "input.mouse_sensitivity";
constexpr const char* kRuntimeScreenLayoutKey = "display.screen_layout";
constexpr const char* kRuntimeTextureFilterKey = "display.texture_filter";
constexpr const char* kRuntimeTexturePackKey = "display.texture_pack";
constexpr const char* kRuntimeTextureSamplingKey = "display.texture_sampling";
constexpr const char* kRuntimeScreenGapKey = "display.screen_gap";
constexpr const char* kRuntimeScreenGapSizeKey = "display.screen_gap_size";
constexpr const char* kRuntimeFullscreenKey = "display.fullscreen";
constexpr const char* kRuntimeResolutionKey = "display.internal_resolution";
constexpr const char* kRuntimeVolumeKey = "audio.volume";
constexpr const char* kRuntimePadSymbolsKey = "input.pad_symbols";
constexpr const char* kRuntimeAutosaveKey = "game.autosave";
// A title plugin's options, by its key.
constexpr const char* kRuntimePluginPrefix = "plugin.";
constexpr const char* kRuntimeResumeKey = "system.resume";
constexpr const char* kRuntimeQuitKey = "system.quit";

// A platform may let the title finish what it is doing, such as a save.
bool player_may_leave() {
#if defined(NDS_PLATFORM_EXTENSION)
    return !nds_platform_extension().close();
#else
    return true;
#endif
}

struct RuntimeMenuState {
    NdsFrontendOptions* options = nullptr;
    bool* running = nullptr;
    bool close_requested = false;
    // Set by the menu; the frontend loop rebuilds the presentation.
    bool layout_changed = false;
    // The player picked a layout this session, so it is saved; launchers
    // that never offer the choice never see the key.
    bool layout_chosen = false;
    // Texture filter or pack changed: the loop rebuilds the 3D renderer.
    bool textures_changed = false;
    bool textures_chosen = false;
    bool mouse_changed = false;
    bool gap_changed = false;
    bool resolution_changed = false;
    bool fullscreen_changed = false;
    bool volume_changed = false;
    // The game waits while the menu is open; a changed setting lets it
    // draw this many frames, so the player sees what it does.
    int preview_frames = 0;
    // Settings to write as key=value lines by themselves.
    std::vector<std::pair<std::string, std::string>> unsaved;
};

// The index of the title plugin's option a menu item stands for, or -1.
int runtime_menu_plugin_option(const RecompRuntimeUiItem* item) {
    const size_t prefix = std::strlen(kRuntimePluginPrefix);
    if (std::strncmp(item->key, kRuntimePluginPrefix, prefix) != 0) return -1;
    for (int i = 0; i < nds_title_plugin_option_count(); ++i)
        if (std::strcmp(nds_title_plugin_option(i)->key, item->key + prefix) == 0)
            return i;
    return -1;
}

bool texture_filter_smooth(const NdsFrontendOptions& options) {
    return options.texture_filter == 2 ? options.texture_upscale > 1
                                       : options.texture_filter == 1;
}

}  // namespace

void nds_frontend_apply_texture_options(const NdsFrontendOptions& options) {
    nds_texture_upscale_set_factor(options.texture_upscale);
    nds_texture_set_filter(texture_filter_smooth(options)
                               ? NdsTextureFilter::Smooth
                               : NdsTextureFilter::Original);
    nds_texture_pack_set_dir(options.texture_pack_dir);
    nds_texture_pack_set_enabled(options.texture_pack);
    nds_texture_dump_set_dir(options.texture_dump_dir);
    nds_texture_set_sampling(options.texture_sampling == 1
                                 ? NdsTextureSampling::Filtered
                                 : NdsTextureSampling::Nearest);
}

namespace {

// Rewrite one key=value line of the launcher's runtime settings file,
// keeping every other line.
bool save_runtime_setting(const std::string& path, const std::string& name,
                          const std::string& value) {
    if (path.empty()) return false;
    std::filesystem::path settings(path);
    std::error_code error;
    if (!settings.parent_path().empty()) {
        std::filesystem::create_directories(settings.parent_path(), error);
        if (error) return false;
    }

    std::vector<std::string> lines;
    bool found = false;
    bool saw_version = false;
    {
        std::ifstream in(settings);
        std::string line;
        while (std::getline(in, line)) {
            const size_t equals = line.find('=');
            if (equals != std::string::npos) {
                const std::string key = line.substr(0, equals);
                if (key == "settings_version") saw_version = true;
                if (key == name) {
                    line = name + "=" + value;
                    found = true;
                }
            }
            lines.push_back(line);
        }
    }
    if (!saw_version)
        lines.insert(lines.begin(), "settings_version=12");
    if (!found)
        lines.push_back(name + "=" + value);

    std::ofstream out(settings, std::ios::trunc);
    if (!out) return false;
    for (const std::string& line : lines)
        out << line << '\n';
    return static_cast<bool>(out);
}

int runtime_menu_get_value(void* context, const RecompRuntimeUiItem* item,
                           int* value_out) {
    auto* state = static_cast<RuntimeMenuState*>(context);
    if (!state || !state->options || !item || !value_out) return 0;
    if (std::strcmp(item->key, kRuntimeMouseSensitivityKey) == 0) {
        *value_out = state->options->relative_mouse_sensitivity;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScreenLayoutKey) == 0) {
        *value_out = static_cast<int>(state->options->screen_layout);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeTextureFilterKey) == 0) {
        *value_out = texture_filter_smooth(*state->options) ? 1 : 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeTexturePackKey) == 0) {
        *value_out = state->options->texture_pack ? 1 : 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeTextureSamplingKey) == 0) {
        *value_out = state->options->texture_sampling;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScreenGapKey) == 0) {
        *value_out = state->options->screen_gap;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScreenGapSizeKey) == 0) {
        *value_out = state->options->screen_gap_size;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeFullscreenKey) == 0) {
        *value_out = state->options->fullscreen != NdsFullscreenMode::Off;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeResolutionKey) == 0) {
        *value_out = state->options->internal_resolution;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeVolumeKey) == 0) {
        *value_out = state->options->volume;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimePadSymbolsKey) == 0) {
        *value_out = state->options->pad_symbols;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeAutosaveKey) == 0) {
        *value_out = state->options->autosave
            ? static_cast<int>(state->options->autosave_minutes) : -1;
        return 1;
    }
    if (const int option = runtime_menu_plugin_option(item); option >= 0) {
        *value_out = nds_title_plugin_get_option(option);
        return 1;
    }
    return 0;
}

int runtime_menu_set_value(void* context, const RecompRuntimeUiItem* item,
                           int value) {
    auto* state = static_cast<RuntimeMenuState*>(context);
    if (!state || !state->options || !item) return 0;
    state->preview_frames = 3;
    if (std::strcmp(item->key, kRuntimeFullscreenKey) == 0) {
        state->options->fullscreen = value ? NdsFullscreenMode::Borderless
                                           : NdsFullscreenMode::Off;
        state->fullscreen_changed = true;
        state->unsaved.emplace_back("fullscreen", value ? "on" : "off");
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeResolutionKey) == 0) {
        if (value < 1 || value > 12) return 0;
        state->options->internal_resolution = static_cast<uint8_t>(value);
        state->resolution_changed = true;
        state->unsaved.emplace_back("internal_resolution", std::to_string(value));
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeVolumeKey) == 0) {
        state->options->volume = static_cast<uint8_t>(std::clamp(value, 0, 100));
        state->volume_changed = true;
        state->unsaved.emplace_back("volume", std::to_string(value));
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeAutosaveKey) == 0) {
        state->options->autosave = value >= 0;
        if (value >= 0) state->options->autosave_minutes = static_cast<unsigned>(value);
        state->unsaved.emplace_back(
            "autosave", value < 0 ? "off" : value ? std::to_string(value) : "closing");
        return 1;
    }
    if (const int option = runtime_menu_plugin_option(item); option >= 0) {
        nds_title_plugin_set_option(option, value, false);
        const NdsTitleOption* o = nds_title_plugin_option(option);
        state->unsaved.emplace_back(item->key,
                                    o->values[nds_title_plugin_get_option(option)]);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeMouseSensitivityKey) == 0) {
        if (value < 10 || value > 400) return 0;
        state->options->relative_mouse_sensitivity =
            static_cast<uint16_t>(value);
        state->mouse_changed = true;
        std::fprintf(stderr, "[sdl] mouse sensitivity set to %d%%\n", value);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScreenLayoutKey) == 0) {
        if (value < static_cast<int>(NdsScreenLayout::Stacked) ||
            value > static_cast<int>(NdsScreenLayout::BookLeftHanded))
            return 0;
        state->options->screen_layout = static_cast<NdsScreenLayout>(value);
        state->layout_changed = true;
        state->layout_chosen = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeTextureFilterKey) == 0) {
        if (value < 0 || value > 1) return 0;
        state->options->texture_filter = static_cast<uint8_t>(value);
        state->textures_changed = true;
        state->textures_chosen = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeTexturePackKey) == 0) {
        if (value < 0 || value > 1) return 0;
        state->options->texture_pack = value != 0;
        state->textures_changed = true;
        state->textures_chosen = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimePadSymbolsKey) == 0) {
        static constexpr const char* kNames[] = {"auto", "xbox", "playstation", "nintendo"};
        if (value < 0 || value > 3) return 0;
        state->options->pad_symbols = static_cast<uint8_t>(value);
        state->unsaved.push_back({"pad_symbols", kNames[value]});
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeTextureSamplingKey) == 0) {
        if (value < 0 || value > 1) return 0;
        // A shader switch: no texture cache to rebuild.
        state->options->texture_sampling = static_cast<uint8_t>(value);
        nds_texture_set_sampling(value == 1 ? NdsTextureSampling::Filtered
                                            : NdsTextureSampling::Nearest);
        state->textures_chosen = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScreenGapKey) == 0) {
        state->options->screen_gap = value != 0;
        state->gap_changed = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScreenGapSizeKey) == 0) {
        state->options->screen_gap_size = nds_screen_gap_size(value);
        state->gap_changed = true;
        return 1;
    }
    return 0;
}

int runtime_menu_run_action(void* context, const RecompRuntimeUiItem* item) {
    auto* state = static_cast<RuntimeMenuState*>(context);
    if (!state || !item) return 0;
    if (std::strcmp(item->key, kRuntimeResumeKey) == 0) {
        state->close_requested = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeQuitKey) == 0) {
        if (!player_may_leave()) state->close_requested = true;
        else if (state->running) *state->running = false;
        return 1;
    }
    return 0;
}

int runtime_menu_is_enabled(void* context, const RecompRuntimeUiItem* item) {
    auto* state = static_cast<RuntimeMenuState*>(context);
    if (!state || !state->options || !item) return 0;
    if (std::strcmp(item->key, kRuntimeMouseSensitivityKey) == 0)
        return state->options->relative_mouse_touch ? 1 : 0;
    // Textures live in the accelerated renderer's cache; a pack needs its
    // folder.
    if (std::strcmp(item->key, kRuntimeTextureFilterKey) == 0 ||
        std::strcmp(item->key, kRuntimeTextureSamplingKey) == 0)
        return nds_gpu3d_is_accelerated() ? 1 : 0;
    if (std::strcmp(item->key, kRuntimeTexturePackKey) == 0)
        return nds_gpu3d_is_accelerated() && nds_texture_pack_available() ? 1
                                                                          : 0;
    if (std::strcmp(item->key, kRuntimeResolutionKey) == 0)
        return nds_gpu3d_is_accelerated() ? 1 : 0;
    if (std::strcmp(item->key, kRuntimeAutosaveKey) == 0)
        return state->options->savestate_directory.empty() ? 0 : 1;
    if (std::strcmp(item->key, kRuntimeScreenGapKey) == 0)
        return state->options->screen_layout == NdsScreenLayout::Stacked;
    if (std::strcmp(item->key, kRuntimeScreenGapSizeKey) == 0)
        return state->options->gap_lines() > 0;
    return 1;
}

void runtime_menu_save(void* context) {
    auto* state = static_cast<RuntimeMenuState*>(context);
    if (!state || !state->options) return;
    if (!nds_save_runtime_settings(*state->options, state->mouse_changed,
                                   state->gap_changed))
        std::fprintf(stderr, "[sdl] could not save runtime settings\n");
    else
        state->mouse_changed = state->gap_changed = false;
    const std::string& path = state->options->runtime_settings_path;
    for (const auto& [key, value] : state->unsaved)
        if (!save_runtime_setting(path, key, value))
            std::fprintf(stderr, "[sdl] could not save %s\n", key.c_str());
    state->unsaved.clear();
    if (state->layout_chosen &&
        !save_runtime_setting(
            path, "screen_layout",
            nds_screen_layout_name(state->options->screen_layout)))
        std::fprintf(stderr, "[sdl] could not save the screen layout\n");
    if (state->textures_chosen &&
        !(save_runtime_setting(
              path, "texture_filter",
              texture_filter_smooth(*state->options) ? "smooth"
                                                     : "original") &&
          save_runtime_setting(path, "texture_pack",
                               state->options->texture_pack ? "on" : "off") &&
          save_runtime_setting(path, "texture_sampling",
                               state->options->texture_sampling == 1
                                   ? "filtered"
                                   : "nearest")))
        std::fprintf(stderr, "[sdl] could not save the texture settings\n");
}

bool runtime_menu_key_input(SDL_Scancode scancode,
                            RecompRuntimeUiInput* input) {
    if (!input) return false;
    switch (scancode) {
        case SDL_SCANCODE_ESCAPE:
            *input = RECOMP_RUNTIME_UI_INPUT_TOGGLE;
            return true;
        case SDL_SCANCODE_BACKSPACE:
            *input = RECOMP_RUNTIME_UI_INPUT_BACK;
            return true;
        case SDL_SCANCODE_UP:
            *input = RECOMP_RUNTIME_UI_INPUT_UP;
            return true;
        case SDL_SCANCODE_DOWN:
            *input = RECOMP_RUNTIME_UI_INPUT_DOWN;
            return true;
        case SDL_SCANCODE_LEFT:
            *input = RECOMP_RUNTIME_UI_INPUT_LEFT;
            return true;
        case SDL_SCANCODE_RIGHT:
            *input = RECOMP_RUNTIME_UI_INPUT_RIGHT;
            return true;
        case SDL_SCANCODE_RETURN:
        case SDL_SCANCODE_KP_ENTER:
            *input = RECOMP_RUNTIME_UI_INPUT_ACCEPT;
            return true;
        default:
            return false;
    }
}

bool runtime_menu_controller_input(SDL_GameControllerButton button,
                                   RecompRuntimeUiInput* input) {
    if (!input) return false;
    switch (button) {
        case SDL_CONTROLLER_BUTTON_START:
            *input = RECOMP_RUNTIME_UI_INPUT_TOGGLE;
            return true;
        case SDL_CONTROLLER_BUTTON_BACK:
        case SDL_CONTROLLER_BUTTON_B:
            *input = RECOMP_RUNTIME_UI_INPUT_BACK;
            return true;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:
            *input = RECOMP_RUNTIME_UI_INPUT_UP;
            return true;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
            *input = RECOMP_RUNTIME_UI_INPUT_DOWN;
            return true;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
            *input = RECOMP_RUNTIME_UI_INPUT_LEFT;
            return true;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
            *input = RECOMP_RUNTIME_UI_INPUT_RIGHT;
            return true;
        case SDL_CONTROLLER_BUTTON_A:
            *input = RECOMP_RUNTIME_UI_INPUT_ACCEPT;
            return true;
        default:
            return false;
    }
}

std::thread::id g_frontend_thread;
RecompRuntimeUi* g_runtime_menu_ui = nullptr;
std::vector<uint32_t> g_runtime_menu_surface;
unsigned g_runtime_menu_width = 0, g_runtime_menu_height = 0;

const uint32_t* runtime_menu_overlay(RecompRuntimeUi* ui,
                                     const uint32_t* pixels,
                                     int width,
                                     int height) {
    if (!ui || !recomp_runtime_ui_is_open(ui) || !pixels ||
        width <= 0 || height <= 0) {
        return pixels;
    }
    const size_t count = static_cast<size_t>(width) *
                         static_cast<size_t>(height);
    auto& surface = g_runtime_menu_surface;
    surface.assign(pixels, pixels + count);
    recomp_runtime_ui_render_argb8888(
        ui, surface.data(), width, height, width * sizeof(uint32_t));
    g_runtime_menu_ui = ui;
    g_runtime_menu_width = static_cast<unsigned>(width);
    g_runtime_menu_height = static_cast<unsigned>(height);
    return surface.data();
}

struct FrontendPresentation {
    bool separate = false;
    // Book layouts share the stacked single window; `book_left_handed`
    // selects the mirror (book_layout.h).
    bool book = false;
    bool book_left_handed = false;
    bool pip = false;
    bool gl_top = false;
    NdsPipCorner pip_corner = NdsPipCorner::BottomRight;
    NdsPipMainScreen pip_main = NdsPipMainScreen::Top;
    SDL_Window* windows[2]{};
    SDL_Renderer* renderers[2]{};
    SDL_Texture* textures[2]{};
    SDL_Texture* sample_targets[2]{};
    // Book layout: the runtime menu is drawn upright over both turned
    // screens from this window-sized overlay instead of inside the top screen.
    SDL_Texture* book_menu = nullptr;
    // HD display capture images (nds_gpu2d_hd_capture_image), and the texture
    // each screen draws from this frame: its native texture or its HD one.
    SDL_Texture* hd_textures[2]{};
    int hd_sizes[2][2]{};
    SDL_Texture* screen_source[2]{};
    uint32_t window_ids[2]{};
    int screen_widths[2]{kScreenWidth, kScreenWidth};
    int canvas_width = kScreenWidth;
    int canvas_height = kScreenHeight * 2;
    int gap = 0;  // DS lines between stacked screens
    // Per window: the logical canvas its LCDs are arranged on and how that
    // canvas fits the drawable. Drawing and pointer mapping share it.
    NdsWindowCanvas canvases[2];
    int sample_scale = 1;
    uint8_t antialiasing = 0;
};

#if NDS_STANDARD_REVIEW
struct ReviewImage {
    unsigned width=0,height=0;
    std::vector<unsigned char> rgba;
    bool valid() const {return width&&height&&rgba.size()==size_t(width)*height*4;}
};
bool review_capture_requested=false;
ReviewImage review_images[2];
void review_read_renderer(SDL_Renderer *renderer,unsigned index) {
    auto &image=review_images[index];image={};
#if defined(NDS_HAVE_SDL3)
    auto *surface=SDL_RenderReadPixels(renderer,nullptr);if(!surface)return;
    auto *rgba=SDL_ConvertSurface(surface,SDL_PIXELFORMAT_RGBA32);SDL_DestroySurface(surface);
    if(!rgba)return;
    if(rgba->w>0&&rgba->h>0&&uint64_t(rgba->w)*rgba->h<=16000000u){
        image.width=unsigned(rgba->w);image.height=unsigned(rgba->h);
        image.rgba.resize(size_t(image.width)*image.height*4);
        for(unsigned y=0;y<image.height;++y)std::memcpy(image.rgba.data()+size_t(y)*image.width*4,
            static_cast<const unsigned char *>(rgba->pixels)+size_t(y)*rgba->pitch,size_t(image.width)*4);
    }
    SDL_DestroySurface(rgba);
#else
    int w=0,h=0;SDL_GetRendererOutputSize(renderer,&w,&h);
    if(w<=0||h<=0||uint64_t(w)*h>16000000u)return;
    image.width=unsigned(w);image.height=unsigned(h);image.rgba.resize(size_t(w)*h*4);
    if(SDL_RenderReadPixels(renderer,nullptr,SDL_PIXELFORMAT_RGBA32,image.rgba.data(),w*4)!=0)image={};
#endif
}
#endif
void review_present_renderer(SDL_Renderer *renderer,unsigned index) {
#if NDS_STANDARD_REVIEW
    if(review_capture_requested)review_read_renderer(renderer,index);
#else
    (void)index;
#endif
    SDL_RenderPresent(renderer);
}

// docs/frame_interpolation.md, MVP blend mode. Holds the previous DS frame's
// post-compositor ARGB pixels per screen plus the scratch the blend is built
// into. These are copies taken after composition, so nothing the guest can
// observe is involved and no scheduler work is attached to them.
struct FrameBlendCache {
    std::vector<uint32_t> previous[2];
    std::vector<uint32_t> blended[2];
    int widths[2]{0, 0};
    bool valid = false;
};

// 50/50 per-channel average, the alpha 0.5 midpoint the 120 Hz target wants.
// The low bit of each channel is dropped rather than rounded (invisible at 8
// bits, one pass of cheap word arithmetic over ~100k pixels), and the alpha
// byte is carried straight from the current frame so a blended upload is
// byte-compatible with the real uploads either side of it.
void blend_half(const uint32_t* previous, const uint32_t* current,
                uint32_t* out, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        out[i] = (current[i] & 0xFF000000u) |
                 (((previous[i] >> 1) & 0x007F7F7Fu) +
                  ((current[i] >> 1) & 0x007F7F7Fu));
    }
}

void cache_presented_frame(FrameBlendCache& cache, int screen,
                           const uint32_t* pixels, int width) {
    const size_t count = static_cast<size_t>(width) * kScreenHeight;
    if (cache.widths[screen] != width) {
        cache.widths[screen] = width;
        cache.previous[screen].assign(count, 0u);
        cache.blended[screen].assign(count, 0u);
    }
    std::memcpy(cache.previous[screen].data(), pixels,
                count * sizeof(uint32_t));
}

#if !defined(NDS_HAVE_SDL3)
uint32_t fullscreen_flags(NdsFullscreenMode mode) {
    switch (mode) {
        case NdsFullscreenMode::Borderless:
            return SDL_WINDOW_FULLSCREEN_DESKTOP;
        case NdsFullscreenMode::Exclusive:
            return static_cast<uint32_t>(SDL_WINDOW_FULLSCREEN);
        default:
            return 0;
    }
}
#endif

void plugin_canvas_destroy();
void host_menu_textures_destroy();

void destroy_presentation(FrontendPresentation& presentation) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // Interop resources borrow the SDL renderer. Release them while both
    // that renderer and the producer GL context still exist, including errors.
    if(nds_survivor_host_enabled()) {
        nds_compute_host_make_current();
        nds_survivor_host_stop();
    }
#endif
    plugin_canvas_destroy();
    host_menu_textures_destroy();
    if (presentation.book_menu) SDL_DestroyTexture(presentation.book_menu);
    presentation.book_menu = nullptr;
    for (int screen = 0; screen < 2; ++screen) {
        if (presentation.hd_textures[screen])
            SDL_DestroyTexture(presentation.hd_textures[screen]);
        presentation.hd_textures[screen] = nullptr;
        presentation.screen_source[screen] = nullptr;
    }
    for (SDL_Texture*& texture : presentation.sample_targets) {
        if (texture) SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    for (SDL_Texture*& texture : presentation.textures) {
        if (texture) SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    if (presentation.separate && presentation.renderers[1])
        SDL_DestroyRenderer(presentation.renderers[1]);
    if (presentation.renderers[0])
        SDL_DestroyRenderer(presentation.renderers[0]);
    presentation.renderers[0] = nullptr;
    presentation.renderers[1] = nullptr;
    if (presentation.separate && presentation.windows[1])
        SDL_DestroyWindow(presentation.windows[1]);
    if (presentation.windows[0])
        SDL_DestroyWindow(presentation.windows[0]);
    presentation.windows[0] = nullptr;
    presentation.windows[1] = nullptr;
}

SDL_Renderer* create_renderer(SDL_Window* window,bool survivor_target=false) {
#if defined(NDS_HAVE_SDL3)
    // Driver order is NOT left to SDL3's default here. SDL3 orders its Windows
    // render drivers direct3d11 first; SDL2 ordered direct3d (D3D9) first, and
    // every release through v0.5.2 was tuned against that. Measured on this
    // workstation over 600 presented frames of the direct-boot soak:
    //
    //   SDL2 (D3D9)      swap 0.147 s   0.25 ms/frame
    //   SDL3 direct3d    swap 0.175 s   0.29 ms/frame
    //   SDL3 direct3d11  swap 2.219 s   3.70 ms/frame   <- SDL3's default
    //   SDL3 direct3d12  swap 2.639 s   4.40 ms/frame
    //
    // The cost is not vsync (SDL_RENDER_VSYNC=0 and =1 measure the same); it is
    // intrinsic to the D3D11 present path. This frontend's pacing clock is the
    // audio queue, so a multi-millisecond present is taken straight out of the
    // frame budget and surfaces as audio underruns -- SDL3-on-D3D11 underran a
    // 2,400-frame soak that SDL2 and SDL3-on-D3D9 both complete clean.
    //
    // So: ask for the driver SDL2 would have picked, and fall through to SDL3's
    // own choice wherever it does not exist (Linux, macOS), then to software.
    // NDS_SDL_RENDER_DRIVER forces a specific driver for diagnosis.
    SDL_Renderer* renderer = nullptr;
#if defined(_WIN32)
    if(survivor_target)
        SDL_SetHint(SDL_HINT_RENDER_DIRECT3D_THREADSAFE,"1");
#else
    (void)survivor_target;
#endif
    if (const char* forced = std::getenv("NDS_SDL_RENDER_DRIVER")) {
        if (forced[0] != '\0') {
            renderer = SDL_CreateRenderer(window, forced);
            if (!renderer)
                std::fprintf(stderr,
                    "[sdl] render driver '%s' unavailable: %s\n",
                    forced, SDL_GetError());
        }
    }
    if (!renderer) renderer = SDL_CreateRenderer(window, "direct3d");
    if (!renderer) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, "software");
    if (renderer) {
        const char* name = SDL_GetRendererName(renderer);
        std::fprintf(stderr, "[sdl] render driver: %s\n",
                     name ? name : "(unknown)");
    }
#else
    (void)survivor_target;
    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
#endif
    return renderer;
}

SDL_Window* create_window(const char* title, int x, int y, int w, int h,
                          uint64_t flags) {
    // Unattended frontend/GPU checks must not show or activate desktop windows.
    if (const char* hidden = std::getenv("NDS_FRONTEND_HIDDEN");
        hidden && std::strcmp(hidden, "1") == 0)
        flags |= SDL_WINDOW_HIDDEN;
#if defined(NDS_HAVE_SDL3)
    SDL_Window* window = SDL_CreateWindow(
        title, w, h, static_cast<SDL_WindowFlags>(flags));
    if (window)
        SDL_SetWindowPosition(window, x, y);
    return window;
#else
    return SDL_CreateWindow(title, x, y, w, h, static_cast<uint32_t>(flags));
#endif
}

bool set_window_fullscreen(SDL_Window* window, NdsFullscreenMode mode) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetWindowFullscreen(window, mode != NdsFullscreenMode::Off);
#else
    return SDL_SetWindowFullscreen(window, fullscreen_flags(mode)) == 0;
#endif
}

// Current refresh rate of the display the window sits on, in whole Hz, or 0
// when SDL cannot answer (SDL_GetError() then carries the reason). The frame
// interpolation gate is the only consumer: it refuses to insert a synthetic
// present unless the panel is comfortably above 60 Hz.
int window_refresh_hz(SDL_Window* window) {
#if defined(NDS_HAVE_SDL3)
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    if (display == 0) return 0;
    const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(display);
    if (!mode) return 0;
    // SDL3 reports refresh_rate as a float (e.g. 164.998); round to the
    // nearest whole Hz so the >= comparison against the integer gate behaves
    // the same as SDL2's integer report.
    return static_cast<int>(std::lround(mode->refresh_rate));
#else
    const int display_index = SDL_GetWindowDisplayIndex(window);
    if (display_index < 0) return 0;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(display_index, &mode) != 0) return 0;
    return mode.refresh_rate;
#endif
}

// Drawable size in pixels of one presentation window: the SDL renderer's
// output when it has one, otherwise the GL window's drawable.
bool window_pixel_size(const FrontendPresentation& presentation, int window,
                       int* width, int* height) {
    *width = *height = 0;
    SDL_Renderer* renderer = presentation.renderers[window];
    if (presentation.gl_top && (window == 0 || presentation.pip)) renderer = nullptr;
#if defined(NDS_HAVE_SDL3)
    if (renderer) return SDL_GetCurrentRenderOutputSize(renderer, width, height);
    return presentation.windows[window] &&
           SDL_GetWindowSizeInPixels(presentation.windows[window], width, height);
#else
    if (renderer) return SDL_GetRendererOutputSize(renderer, width, height) == 0;
    if (!presentation.windows[window]) return false;
    SDL_GL_GetDrawableSize(presentation.windows[window], width, height);
    return *width > 0 && *height > 0;
#endif
}

// One SDL renderer's canvas fitted to its current drawable. All SDL drawing
// below is expressed in canvas coordinates and mapped here.
struct CanvasView {
    SDL_Renderer* renderer = nullptr;
    NdsWindowCanvas canvas;
    NdsPresentationLayout layout;
    SDL_FRect map(const SDL_Rect& r) const {
        const auto p = nds_canvas_rect_to_pixels(layout, canvas, r.x, r.y, r.w, r.h);
        return {p.x, p.y, p.w, p.h};
    }
};

CanvasView canvas_view(const FrontendPresentation& presentation, int window) {
    CanvasView view;
    view.renderer = presentation.renderers[window];
    view.canvas = presentation.canvases[window];
    int width = 0, height = 0;
    if (window_pixel_size(presentation, window, &width, &height))
        view.layout = nds_canvas_layout(view.canvas, width, height);
    return view;
}

void convert_mouse_event_to_logical_coordinates(
    SDL_Event& event, const FrontendPresentation& presentation) {
    const bool button = event.type == SDL_MOUSEBUTTONDOWN ||
                        event.type == SDL_MOUSEBUTTONUP;
    if (!button && event.type != SDL_MOUSEMOTION) return;
    const uint32_t window_id = button ? event.button.windowID : event.motion.windowID;
    const int window = window_id == presentation.window_ids[0] ? 0 :
                       window_id == presentation.window_ids[1] ? 1 : -1;
    if (window < 0 || !presentation.canvases[window].valid()) return;
    int window_width = 0, window_height = 0, pixel_width = 0, pixel_height = 0;
    SDL_GetWindowSize(presentation.windows[window], &window_width, &window_height);
    if (!window_pixel_size(presentation, window, &pixel_width, &pixel_height)) return;
    // A frame a title plugin drew has the drawable's own pixels as its canvas.
    const bool plugin_canvas = window == 0 && nds_title_plugin_presented();
    auto convert = [&](auto& mouse) {
        float x = 0.0f, y = 0.0f;
        if (plugin_canvas) {
            if (window_width <= 0 || window_height <= 0) return;
            x = float(mouse.x) * float(pixel_width) / float(window_width);
            y = float(mouse.y) * float(pixel_height) / float(window_height);
        } else
        nds_window_point_to_canvas(presentation.canvases[window],
            window_width, window_height, pixel_width, pixel_height,
            float(mouse.x), float(mouse.y), &x, &y);
#if defined(NDS_HAVE_SDL3)
        mouse.x = x;
        mouse.y = y;
#else
        mouse.x = static_cast<int>(std::floor(x));
        mouse.y = static_cast<int>(std::floor(y));
#endif
    };
    if (button) convert(event.button);
    else convert(event.motion);
}

bool set_texture_scale_nearest(SDL_Texture* texture) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
#else
    return SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest) == 0;
#endif
}

// An HD image is usually drawn smaller than its own size (a 4x raster in a
// 2x-3x window), where nearest sampling would drop rows and columns.
bool set_texture_scale_linear(SDL_Texture* texture) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
#else
    return SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear) == 0;
#endif
}

// Whole current render target (the supersampling intermediate).
void render_texture_fill_target(SDL_Renderer* renderer, SDL_Texture* texture) {
#if defined(NDS_HAVE_SDL3)
    SDL_RenderTexture(renderer, texture, nullptr, nullptr);
#else
    SDL_RenderCopy(renderer, texture, nullptr, nullptr);
#endif
}

// `destination` is the unrotated canvas rectangle; the texture turns
// `degrees` clockwise about its centre.
void render_texture_rotated(const CanvasView& view, SDL_Texture* texture,
                            const SDL_Rect& destination, double degrees) {
    const SDL_FRect dst = view.map(destination);
#if defined(NDS_HAVE_SDL3)
    SDL_RenderTextureRotated(view.renderer, texture, nullptr, &dst, degrees,
                             nullptr, SDL_FLIP_NONE);
#else
    SDL_RenderCopyExF(view.renderer, texture, nullptr, &dst, degrees,
                      nullptr, SDL_FLIP_NONE);
#endif
}

void render_texture(const CanvasView& view, SDL_Texture* texture,
                    const SDL_Rect& destination) {
    const SDL_FRect dst = view.map(destination);
#if defined(NDS_HAVE_SDL3)
    SDL_RenderTexture(view.renderer, texture, nullptr, &dst);
#else
    SDL_RenderCopyF(view.renderer, texture, nullptr, &dst);
#endif
}

void fill_rect(const CanvasView& view, const SDL_Rect& rect) {
    const SDL_FRect frect = view.map(rect);
#if defined(NDS_HAVE_SDL3)
    SDL_RenderFillRect(view.renderer, &frect);
#else
    SDL_RenderFillRectF(view.renderer, &frect);
#endif
}

const char* notice_glyph(char ch) {
    switch (static_cast<char>(std::toupper(static_cast<unsigned char>(ch)))) {
        case 'A': return "01110100011000111111100011000110001";
        case 'B': return "11110100011000111110100011000111110";
        case 'C': return "01111100001000010000100001000001111";
        case 'D': return "11110100011000110001100011000111110";
        case 'E': return "11111100001000011110100001000011111";
        case 'F': return "11111100001000011110100001000010000";
        case 'G': return "01111100001000010111100011000101111";
        case 'H': return "10001100011000111111100011000110001";
        case 'I': return "11111001000010000100001000010011111";
        case 'J': return "00111000100001000010100101001001100";
        case 'K': return "10001100101010011000101001001010001";
        case 'L': return "10000100001000010000100001000011111";
        case 'M': return "10001110111010110101100011000110001";
        case 'N': return "10001110011010110011100011000110001";
        case 'O': return "01110100011000110001100011000101110";
        case 'P': return "11110100011000111110100001000010000";
        case 'Q': return "01110100011000110001101011001001101";
        case 'R': return "11110100011000111110101001001010001";
        case 'S': return "01111100001000001110000010000111110";
        case 'T': return "11111001000010000100001000010000100";
        case 'U': return "10001100011000110001100011000101110";
        case 'V': return "10001100011000110001100010101000100";
        case 'W': return "10001100011000110101101011101110001";
        case 'X': return "10001100010101000100010101000110001";
        case 'Y': return "10001100010101000100001000010000100";
        case 'Z': return "11111000010001000100010001000011111";
        case '0': return "01110100011001110101110011000101110";
        case '1': return "00100011000010000100001000010001110";
        case '2': return "01110100010000100010001000100011111";
        case '3': return "11110000010000101110000010000111110";
        case '4': return "00010001100101010010111110001000010";
        case '5': return "11111100001000011110000010000111110";
        case '6': return "01110100001000011110100011000101110";
        case '7': return "11111000010001000100010000100001000";
        case '8': return "01110100011000101110100011000101110";
        case '9': return "01110100011000101111000010000101110";
        case ':': return "00000001000010000000001000010000000";
        case '.': return "00000000000000000000000000010000100";
        case '-': return "00000000000000011111000000000000000";
        case '/': return "00001000100001000100010001000010000";
        case '(': return "00010001000100001000010000010000010";
        case ')': return "01000001000001000010000100010001000";
        case '_': return "00000000000000000000000000000011111";
        case ' ': return "00000000000000000000000000000000000";
        default:  return "01110000010001000100001000000000100";
    }
}

void draw_savestate_notice(const CanvasView& view,
                           const SDL_Rect& screen,
                           const char* text) {
    SDL_Renderer* renderer = view.renderer;
    if (!renderer || !text || !*text) return;
    constexpr int kColumns = 40;
    constexpr int kRows = 5;
    constexpr int kGlyphWidth = 6;
    constexpr int kGlyphHeight = 8;
    const SDL_Rect background{screen.x + 5,
                              screen.y + screen.h - kRows * kGlyphHeight - 5,
                              kColumns * kGlyphWidth + 6,
                              kRows * kGlyphHeight + 4};
    SDL_SetRenderDrawColor(renderer, 10, 10, 10, 255);
    fill_rect(view, background);
    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
    int row = 0;
    int column = 0;
    for (const char* p = text; *p && row < kRows; ++p) {
        if (*p == '\n' || column == kColumns) {
            ++row;
            column = 0;
            if (*p == '\n') continue;
            if (row >= kRows) break;
        }
        const char* glyph = notice_glyph(*p);
        for (int gy = 0; gy < 7; ++gy) {
            for (int gx = 0; gx < 5; ++gx) {
                if (glyph[gy * 5 + gx] != '1') continue;
                const SDL_Rect pixel{
                    background.x + 3 + column * kGlyphWidth + gx,
                    background.y + 2 + row * kGlyphHeight + gy, 1, 1};
                fill_rect(view, pixel);
            }
        }
        ++column;
    }
}

bool create_presentation(const NdsFrontendOptions& options,
                         FrontendPresentation& presentation,
                         bool allow_gl_top = true) {
    presentation.separate =
        options.screen_layout == NdsScreenLayout::Separate;
    presentation.book = nds_screen_layout_is_book(options.screen_layout);
    presentation.book_left_handed =
        options.screen_layout == NdsScreenLayout::BookLeftHanded;
    presentation.pip = options.screen_layout == NdsScreenLayout::PictureInPicture;
    presentation.pip_corner = options.pip_corner;
    presentation.pip_main = nds_pip_swap_allowed(options) ? options.pip_main_screen : NdsPipMainScreen::Top;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    const char* direct_selection =
        std::getenv("NDS_COMPUTE_DIRECT_PRESENT");
    const bool direct_enabled =
        !direct_selection || !*direct_selection ||
        std::strcmp(direct_selection, "1") == 0;
    const bool direct_top_requested =
        (options.adaptive_screens & NDS_ADAPTIVE_TOP) != 0u ||
        options.internal_resolution > 1u;
    presentation.gl_top = (presentation.separate ||
        (presentation.pip && nds_survivor_host_requested())) &&
        allow_gl_top &&
        (direct_top_requested || nds_survivor_host_requested()) &&
        nds_gpu3d_renderer_prefers_compute() &&
        direct_enabled;
#endif
    presentation.antialiasing = options.antialiasing;
    const int aa_scale = presentation.gl_top ? 1 : options.antialiasing >= 8 ? 4 :
                         options.antialiasing >= 4 ? 3 :
                         options.antialiasing >= 2 ? 2 : 1;
    presentation.sample_scale = std::max<int>(options.supersampling, aa_scale);
    for (int screen = 0; screen < 2; ++screen) {
        const uint8_t bit = static_cast<uint8_t>(1u << screen);
        if ((options.adaptive_screens & bit) &&
            (options.adaptive_supported & bit)) {
            presentation.screen_widths[screen] =
                options.adaptive_max_width[screen];
        }
    }
    presentation.canvas_width = std::max(
        presentation.screen_widths[0],
        presentation.screen_widths[1]);
    if (presentation.pip)
        presentation.canvas_width = presentation.screen_widths[presentation.pip_main == NdsPipMainScreen::Bottom ? 1 : 0];
    presentation.gap = options.gap_lines();
    // Book: two turned screens side by side, as tall as the widest screen
    // (canvas_width stays the widest screen's width).
    presentation.canvas_height =
        presentation.book ? presentation.canvas_width
        : presentation.pip || presentation.separate ? kScreenHeight
        : kScreenHeight * 2 + presentation.gap;
    const int first_scale = presentation.book && options.window_scale
        ? options.window_scale : kWindowScale;
    const int first_width = presentation.book
        ? 2 * kBookAreaWidth * first_scale
        : (presentation.separate ? presentation.screen_widths[0]
                                 : presentation.canvas_width) * kWindowScale;
    const int first_height = presentation.canvas_height * first_scale;
    const uint64_t top_window_flags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
        (g_capture.opt.enabled ? static_cast<uint64_t>(SDL_WINDOW_HIDDEN) : 0u) |
        (presentation.gl_top
             ? static_cast<uint64_t>(SDL_WINDOW_OPENGL) : 0u);
    presentation.windows[0] = create_window(
        presentation.separate ? "ndsrecomp - Top Screen"
                               : "ndsrecomp firmware preview",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        first_width, first_height,
        top_window_flags);
    if (!presentation.windows[0]) {
        std::fprintf(stderr, "[sdl] window failed: %s\n", SDL_GetError());
        return false;
    }
    NdsInitialWindowSize initial_size{
        presentation.screen_widths[0] * kWindowScale,
        presentation.screen_widths[1] * kWindowScale, first_height};
    if (options.window_scale && !presentation.book) {
        SDL_Rect usable{};
        float coordinate_scale = 1.0f;
#if defined(NDS_HAVE_SDL3)
        const auto display = SDL_GetDisplayForWindow(presentation.windows[0]);
        SDL_GetDisplayUsableBounds(display, &usable);
        const float density = SDL_GetWindowPixelDensity(presentation.windows[0]);
        if (density > 0)
            coordinate_scale = SDL_GetWindowDisplayScale(presentation.windows[0]) / density;
#else
        const int display = SDL_GetWindowDisplayIndex(presentation.windows[0]);
        SDL_GetDisplayUsableBounds(display, &usable);
#endif
        initial_size = nds_initial_window_size(
            presentation.screen_widths[0], presentation.screen_widths[1],
            presentation.separate || presentation.pip, options.window_scale, coordinate_scale,
            usable.w, usable.h, presentation.gap);
        SDL_SetWindowSize(presentation.windows[0],
            presentation.pip ? (presentation.pip_main == NdsPipMainScreen::Bottom ? initial_size.bottom_width : initial_size.top_width) : presentation.separate ? initial_size.top_width
                : std::max(initial_size.top_width, initial_size.bottom_width),
            initial_size.height);
        SDL_SetWindowPosition(presentation.windows[0],
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        if (presentation.separate && usable.w > 96) {
            const int pair_width = initial_size.top_width + initial_size.bottom_width + 32;
            SDL_SetWindowPosition(presentation.windows[0],
                usable.x + (usable.w - pair_width) / 2,
                usable.y + (usable.h - initial_size.height) / 2);
        }
        std::fprintf(stderr,
            "[sdl] initial window scale=%u dpi=%.3f top=%dx%d bottom=%dx%d\n",
            options.window_scale, coordinate_scale, initial_size.top_width,
            initial_size.height, initial_size.bottom_width, initial_size.height);
    }
    if (!options.window_scale && !presentation.separate && !presentation.pip &&
        !g_capture.opt.enabled) {
        SDL_Window* window = presentation.windows[0];
        SDL_Rect usable{};
#if defined(NDS_HAVE_SDL3)
        SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &usable);
#else
        SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(window), &usable);
#endif
        int width = 0, height = 0;
        const bool maximized = options.window_size == "max";
        if (std::sscanf(options.window_size.c_str(), "%dx%d", &width, &height) != 2 ||
            width < 320 || height < 240)
            width = height = 0;
        if (!width && (presentation.book || nds_title_plugin_wide_3d_width()) && usable.h > 0) {
            height = usable.h * 3 / 4;
            width = nds_title_plugin_wide_3d_width() ? height * 16 / 9
                                                     : height * first_width / first_height;
        }
        if (width && usable.w > 0) {
            // It may have been left on a larger screen.
            SDL_SetWindowSize(window, std::min(width, usable.w), std::min(height, usable.h));
            SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        }
        if (maximized) SDL_MaximizeWindow(window);
    }
    if (!presentation.gl_top) {
        presentation.renderers[0] = create_renderer(presentation.windows[0]);
        if (!presentation.renderers[0]) {
            std::fprintf(stderr, "[sdl] renderer failed: %s\n", SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
    }

    if (presentation.separate) {
        int top_x = 0;
        int top_y = 0;
        SDL_GetWindowPosition(presentation.windows[0], &top_x, &top_y);
        presentation.windows[1] = create_window(
            "ndsrecomp - Bottom Screen",
            top_x + initial_size.top_width + 32,
            top_y,
            initial_size.bottom_width,
            initial_size.height,
            SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        if (!presentation.windows[1]) {
            std::fprintf(stderr, "[sdl] bottom window failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
        presentation.renderers[1] =
            create_renderer(presentation.windows[1]
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                ,presentation.gl_top&&nds_survivor_host_requested()
#endif
            );
        if (!presentation.renderers[1]) {
            std::fprintf(stderr, "[sdl] bottom renderer failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
#if defined(NDS_HAVE_SDL3)
        if (!nds_parent_touch_window(presentation.windows[1], presentation.windows[0])) {
            std::fprintf(stderr, "[sdl] touch-window parent failed: %s\n", SDL_GetError());
        }
#endif
    } else {
        presentation.windows[1] = presentation.windows[0];
        presentation.renderers[1] = presentation.renderers[0];
    }

    // Fullscreen is applied only after both separate-layout windows have their
    // final placement. The primary combined/top window is deliberately the
    // sole target so the separate touch window remains usable.
    if (!set_window_fullscreen(presentation.windows[0], options.fullscreen)) {
        std::fprintf(stderr, "[sdl] fullscreen (%s) failed: %s\n",
                     nds_fullscreen_mode_name(options.fullscreen),
                     SDL_GetError());
        destroy_presentation(presentation);
        return false;
    }

    // Window canvases: stacked and separate LCDs present at whole-pixel
    // multiples; picture-in-picture uses the largest contained fit. A
    // separate GL top window maps no pointer (its LCD is not touchable).
    if (presentation.separate) {
        for (int screen = 0; screen < 2; ++screen)
            presentation.canvases[screen] = {presentation.screen_widths[screen],
                                             kScreenHeight, NdsCanvasFit::Integer};
        if (presentation.gl_top) presentation.canvases[0] = {};
    } else if (presentation.book) {
        presentation.canvases[0] = {2 * kBookAreaWidth, presentation.canvas_height,
                                    NdsCanvasFit::Integer};
        presentation.canvases[1] = presentation.canvases[0];
    } else {
        presentation.canvases[0] = {presentation.canvas_width, presentation.canvas_height,
            presentation.pip ? NdsCanvasFit::Adaptive : NdsCanvasFit::Integer};
        presentation.canvases[1] = presentation.canvases[0];
    }
    for (int screen = 0; screen < 2; ++screen) {
        if ((screen == 0 || presentation.pip) && presentation.gl_top) {
            presentation.window_ids[screen] =
                SDL_GetWindowID(presentation.windows[screen]);
            continue;
        }
        presentation.textures[screen] = SDL_CreateTexture(
            presentation.renderers[screen], SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING,
            presentation.screen_widths[screen], kScreenHeight);
        if (!presentation.textures[screen]) {
            std::fprintf(stderr, "[sdl] texture failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
        if (!set_texture_scale_nearest(presentation.textures[screen])) {
            std::fprintf(stderr, "[sdl] texture scale mode failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
        if (presentation.sample_scale > 1) {
            presentation.sample_targets[screen] = SDL_CreateTexture(
                presentation.renderers[screen], SDL_PIXELFORMAT_ARGB8888,
                SDL_TEXTUREACCESS_TARGET,
                presentation.screen_widths[screen] *
                    presentation.sample_scale,
                kScreenHeight * presentation.sample_scale);
            if (!presentation.sample_targets[screen]) {
                std::fprintf(stderr,
                             "[sdl] supersample target failed: %s\n",
                             SDL_GetError());
                destroy_presentation(presentation);
                return false;
            }
            if (!set_texture_scale_nearest(
                    presentation.sample_targets[screen])) {
                std::fprintf(
                    stderr,
                    "[sdl] supersample target scale mode failed: %s\n",
                    SDL_GetError());
                destroy_presentation(presentation);
                return false;
            }
        }
        presentation.window_ids[screen] =
            SDL_GetWindowID(presentation.windows[screen]);
    }
    return true;
}

void render_screen(FrontendPresentation& presentation, const CanvasView& view,
                   int screen, const SDL_Rect& destination, uint8_t opacity = 255,
                   double degrees = 0.0) {
    SDL_Renderer* renderer = presentation.renderers[screen];
    SDL_Texture* source = presentation.screen_source[screen]
        ? presentation.screen_source[screen] : presentation.textures[screen];
    // An HD image already carries more than native density; the supersample
    // target exists to reconstruct a native one.
    if (source == presentation.textures[screen] &&
        presentation.sample_scale > 1 && presentation.sample_targets[screen]) {
        SDL_SetRenderTarget(renderer, presentation.sample_targets[screen]);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        render_texture_fill_target(renderer, source);
        SDL_SetRenderTarget(renderer, nullptr);
        source = presentation.sample_targets[screen];
    }
    // Apply PiP alpha only on the final copy, never the SSAA intermediate.
    SDL_BlendMode blend{};
    uint8_t alpha = 255;
    if (opacity != 255) {
        SDL_GetTextureBlendMode(source, &blend);
        SDL_GetTextureAlphaMod(source, &alpha);
        SDL_SetTextureBlendMode(source, SDL_BLENDMODE_BLEND);
        SDL_SetTextureAlphaMod(source, opacity);
    }
    if (degrees != 0.0)
        render_texture_rotated(view, source, destination, degrees);
    else
        render_texture(view, source, destination);
    if (opacity != 255) {
        SDL_SetTextureAlphaMod(source, alpha);
        SDL_SetTextureBlendMode(source, blend);
    }
}

// Book layout: the unrotated rectangle that, turned a quarter turn about its
// centre, exactly covers the screen's area.
SDL_Rect book_destination(const FrontendPresentation& presentation,
                          int screen) {
    const int width = presentation.screen_widths[screen];
    const NdsLogicalRect area = nds_book_screen_area(
        presentation.book_left_handed, screen, width,
        presentation.canvas_width);
    return SDL_Rect{area.x + (area.width - width) / 2,
                    area.y + (area.height - kScreenHeight) / 2,
                    width, kScreenHeight};
}

struct PresentationTicks {
    uint64_t upload = 0;
    uint64_t draw = 0;
    uint64_t swap = 0;
    uint64_t pool_wait = 0, gl_setup = 0, gl_error = 0, overlay = 0;
    bool ok = true;
};

// Four one-canvas-pixel arms with a 3-pixel gap, as inclusive segments.
void draw_stylus_cross(const CanvasView& view, int x, int y) {
    SDL_SetRenderDrawColor(view.renderer, 255, 255, 255, 255);
    fill_rect(view, SDL_Rect{x - 5, y, 4, 1});
    fill_rect(view, SDL_Rect{x + 2, y, 4, 1});
    fill_rect(view, SDL_Rect{x, y - 5, 1, 4});
    fill_rect(view, SDL_Rect{x, y + 2, 1, 4});
}

void draw_virtual_stylus(const CanvasView& view, const SDL_Rect& destination,
                         float stylus_x, float stylus_y) {
    draw_stylus_cross(
        view,
        destination.x + static_cast<int>(
            std::lround(stylus_x * destination.w / 256.0f)),
        destination.y + static_cast<int>(
            std::lround(stylus_y * destination.h / 192.0f)));
}

// Book layout: the stylus position (native 256-wide touch coordinates) on
// the turned bottom screen.
void draw_book_virtual_stylus(const CanvasView& view,
                              const FrontendPresentation& presentation,
                              float stylus_x, float stylus_y) {
    const int width = presentation.screen_widths[1];
    const NdsLogicalRect area = nds_book_screen_area(
        presentation.book_left_handed, 1, width, presentation.canvas_width);
    float x = 0.0f;
    float y = 0.0f;
    nds_book_screen_to_logical(
        presentation.book_left_handed, area,
        stylus_x + static_cast<float>((width - kScreenWidth) / 2), stylus_y,
        &x, &y);
    draw_stylus_cross(view, static_cast<int>(std::lround(x)),
                      static_cast<int>(std::lround(y)));
}

// Book layout: composite the open runtime menu onto a transparent upright
// surface the size of the canvas and blend it over both turned screens.
void draw_book_menu(FrontendPresentation& presentation, const CanvasView& view,
                    RecompRuntimeUi* runtime_ui) {
    if (!runtime_ui || !recomp_runtime_ui_is_open(runtime_ui)) return;
    SDL_Renderer* renderer = presentation.renderers[0];
    const int width = 2 * kBookAreaWidth;
    const int height = presentation.canvas_width;
    if (!presentation.book_menu) {
        presentation.book_menu = SDL_CreateTexture(
            renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
            width, height);
        if (!presentation.book_menu) return;
        SDL_SetTextureBlendMode(presentation.book_menu, SDL_BLENDMODE_BLEND);
        set_texture_scale_nearest(presentation.book_menu);
    }
    static std::vector<uint32_t> surface;
    surface.assign(static_cast<size_t>(width) * static_cast<size_t>(height),
                   0u);
    recomp_runtime_ui_render_argb8888(runtime_ui, surface.data(), width,
                                      height, width * sizeof(uint32_t));
    // The menu dims what lies beneath it; dimming the transparent surface
    // yields opaque black, so restore that backdrop as a translucent dim over
    // the turned screens. The panel itself is never pure black.
    for (uint32_t& pixel : surface)
        if (pixel == 0xFF000000u) pixel = 0xB0000000u;
    SDL_UpdateTexture(presentation.book_menu, nullptr, surface.data(),
                      width * sizeof(uint32_t));
    render_texture(view, presentation.book_menu, SDL_Rect{0, 0, width, height});
}

// ---- The menu in the window's own pixels (host_menu.h) -------------------
// Null when there is no font for it; the shared runtime menu then serves.
std::unique_ptr<HostMenu> g_host_menu;
struct HostMenuTexture {
    SDL_Texture* texture = nullptr;
    int w = 0, h = 0;
};
HostMenuTexture g_host_menu_panel, g_host_menu_toast;
// The game's picture without menu or notice, for a savestate's card: read
// back from the next presented frame when asked for.
struct WindowShot {
    bool wanted = false;
    int w = 0, h = 0;
    std::vector<uint32_t> pixels;
    bool whole = false;  // at the window's size, not a card's
} g_window_shot;
constexpr int kShotWidth = 480;

void render_output_size(SDL_Renderer* renderer, int* w, int* h);

void host_menu_textures_destroy() {
    for (HostMenuTexture* t : {&g_host_menu_panel, &g_host_menu_toast}) {
        if (t->texture) SDL_DestroyTexture(t->texture);
        *t = {};
    }
}

// One SDL window that this frontend draws itself.
bool host_menu_usable(const FrontendPresentation& presentation) {
    return g_host_menu && !presentation.separate && !presentation.gl_top;
}

void read_window_shot(SDL_Renderer* renderer) {
    g_window_shot.wanted = false;
    g_window_shot.pixels.clear();
#if defined(NDS_HAVE_SDL3)
    SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr);
    if (!surface) return;
    SDL_Surface* argb = SDL_ConvertSurface(surface, SDL_PIXELFORMAT_ARGB8888);
    SDL_DestroySurface(surface);
    if (!argb) return;
    std::vector<uint32_t> pixels(static_cast<size_t>(argb->w) * argb->h);
    for (int y = 0; y < argb->h; ++y)
        std::memcpy(pixels.data() + static_cast<size_t>(y) * argb->w,
                    static_cast<const uint8_t*>(argb->pixels) +
                        static_cast<size_t>(y) * argb->pitch,
                    static_cast<size_t>(argb->w) * 4);
    const int w = argb->w, h = argb->h;
    SDL_DestroySurface(argb);
#else
    int w = 0, h = 0;
    render_output_size(renderer, &w, &h);
    if (w <= 0 || h <= 0) return;
    std::vector<uint32_t> pixels(static_cast<size_t>(w) * h);
    if (SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_ARGB8888,
                             pixels.data(), w * 4) != 0)
        return;
#endif
    g_window_shot.pixels =
        ui::thumbnail(pixels.data(), w, h, g_window_shot.whole ? w : kShotWidth,
                      &g_window_shot.h);
    g_window_shot.w = g_window_shot.h
        ? static_cast<int>(g_window_shot.pixels.size()) / g_window_shot.h : 0;
}

void draw_host_menu_surface(const CanvasView& view, HostMenuTexture& t,
                            const HostMenu::Surface& s) {
    if (!s.pixels || s.w <= 0 || s.h <= 0) return;
    bool upload = s.changed;
    if (t.texture && (t.w != s.w || t.h != s.h)) {
        SDL_DestroyTexture(t.texture);
        t = {};
    }
    if (!t.texture) {
        t.texture = SDL_CreateTexture(view.renderer, SDL_PIXELFORMAT_ARGB8888,
                                      SDL_TEXTUREACCESS_STREAMING, s.w, s.h);
        if (!t.texture) return;
        t.w = s.w;
        t.h = s.h;
        SDL_SetTextureBlendMode(t.texture, SDL_BLENDMODE_BLEND);
        set_texture_scale_nearest(t.texture);
        upload = true;
    }
    if (upload) SDL_UpdateTexture(t.texture, nullptr, s.pixels, s.w * 4);
    render_texture(view, t.texture, SDL_Rect{s.x, s.y, s.w, s.h});
}

// The pointer a pad moves: a ring with a dot, drawn over the window.
struct PadPointer {
    bool on = false, down = false;
    float x = -1, y = -1;  // window pixels
    HostMenuTexture texture;
    std::vector<uint32_t> pixels;
};
PadPointer g_pad_pointer;

void draw_pad_pointer(const CanvasView& view, int window_h) {
    PadPointer& p = g_pad_pointer;
    const int size = std::max(16, window_h / 24);
    HostMenu::Surface s;
    s.changed = static_cast<int>(p.pixels.size()) != size * size;
    if (s.changed) {
        p.pixels.assign(static_cast<size_t>(size) * size, 0u);
        const float c = (size - 1) / 2.0f;
        // Coverage of a ring of radius r and half width w, over a dark rim.
        auto cover = [](float d, float r, float w) {
            return std::clamp(w + 0.5f - std::fabs(d - r), 0.0f, 1.0f);
        };
        const float r = size * 0.36f, w = std::max(1.0f, size * 0.045f);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                const float d = std::hypot(x - c, y - c);
                const float light = std::max(cover(d, r, w), cover(d, 0, w * 1.5f));
                const float dark = std::max(cover(d, r, w * 2.2f), cover(d, 0, w * 2.7f));
                const uint32_t v = static_cast<uint32_t>(
                    255 * (dark > 0 ? light / std::max(light, dark) : 0));
                const uint32_t a = static_cast<uint32_t>(255 * std::max(light, dark * 0.7f));
                p.pixels[static_cast<size_t>(y) * size + x] = a << 24 | v << 16 | v << 8 | v;
            }
    }
    s.w = s.h = size;
    s.x = static_cast<int>(std::lround(p.x)) - size / 2;
    s.y = static_cast<int>(std::lround(p.y)) - size / 2;
    s.pixels = p.pixels.data();
    draw_host_menu_surface(view, p.texture, s);
}

void draw_host_menu(const FrontendPresentation& presentation) {
    if (!host_menu_usable(presentation)) return;
    SDL_Renderer* renderer = presentation.renderers[0];
    if (g_window_shot.wanted) read_window_shot(renderer);
    CanvasView view = canvas_view(presentation, 0);
    int w = 0, h = 0;
    render_output_size(renderer, &w, &h);
    view.canvas = {w, h, NdsCanvasFit::Adaptive};
    view.layout = nds_canvas_layout(view.canvas, w, h);
    if (g_pad_pointer.on && !g_host_menu->is_open()) draw_pad_pointer(view, h);
    if (g_host_menu->is_open()) {
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 120);
        fill_rect(view, SDL_Rect{0, 0, w, h});
        draw_host_menu_surface(view, g_host_menu_panel, g_host_menu->render(w, h));
    }
    draw_host_menu_surface(view, g_host_menu_toast, g_host_menu->render_toast(w, h));
}

// ---- Title plugin presentation (plugin_api/nds_title_plugin.h) ----------
// One single-window canvas per frame. Layer textures are uploaded lazily,
// once per captured frame, the first time the plugin draws them.
struct PluginCanvas {
    FrontendPresentation* presentation = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* layers[2][NDS_LAYER_COUNT]{};
    uint64_t uploaded[2][NDS_LAYER_COUNT]{};
    // NDS_DRAW_3D: uploaded once per presented frame, on first use.
    SDL_Texture* wide3d = nullptr;
    int wide3d_w = 0, wide3d_h = 0;
    // The wide images' widths in DS pixels when last uploaded: a KEEP draw
    // maps its source rectangle with these, not the 3D engine's width now
    // (a plugin that stopped widening the view still shows the old image).
    int wide3d_ds_w = 0, wide3d_blend_ds_w = 0;
    bool wide3d_fresh = false;
    // NDS_DRAW_3D_BLEND: the current and previous rendered frames (CPU
    // copies, kept only while the plugin draws this source) and their mix.
    SDL_Texture* wide3d_blend = nullptr;
    int wide3d_blend_w = 0, wide3d_blend_h = 0;
    bool wide3d_blend_fresh = false;
    std::vector<uint32_t> wide_cur, wide_prev, wide_mix;
    uint64_t wide_cur_serial = 0;
    bool wide_have_prev = false;
    // The wide image fetched for this presented frame (one read per frame).
    const uint32_t* wide_pixels = nullptr;
    uint32_t wide_w = 0, wide_h = 0;
    bool wide_fetched = false;
    // HD display capture is suspended while the plugin shows the wide 3D
    // image instead: nothing presents its result.
    bool hd_capture_suspended = false;
    NdsGpu2dLayers frame{};
    bool have_frame = false;
    // NdsTitleDraw.tint: the colour the following draws are multiplied by.
    uint32_t tint = 0xFFFFFFu;
    // The plugin's own images (NdsTitleDraw.image), one texture per slot.
    SDL_Texture* images[NDS_DRAW_IMAGE_SLOTS]{};
    int image_w[NDS_DRAW_IMAGE_SLOTS]{}, image_h[NDS_DRAW_IMAGE_SLOTS]{};
};
PluginCanvas g_canvas;

void plugin_canvas_destroy() {
    for (auto& engine : g_canvas.layers)
        for (SDL_Texture*& texture : engine) {
            if (texture) SDL_DestroyTexture(texture);
            texture = nullptr;
        }
    for (SDL_Texture* texture : g_canvas.images)
        if (texture) SDL_DestroyTexture(texture);
    if (g_canvas.wide3d) SDL_DestroyTexture(g_canvas.wide3d);
    if (g_canvas.wide3d_blend) SDL_DestroyTexture(g_canvas.wide3d_blend);
    g_canvas = PluginCanvas{};
}

// The wide 3D image for this presented frame, read once.
const uint32_t* plugin_wide_image(uint32_t* w, uint32_t* h) {
    if (!g_canvas.wide_fetched) {
        g_canvas.wide_pixels =
            nds_gpu3d_wide_image(&g_canvas.wide_w, &g_canvas.wide_h);
        g_canvas.wide_fetched = true;
    }
    *w = g_canvas.wide_w;
    *h = g_canvas.wide_h;
    return g_canvas.wide_pixels;
}

// A streaming texture of the given size, replacing one of another size. The
// words carry the 3D alpha; the view is opaque.
SDL_Texture* wide_texture(SDL_Texture*& texture, int* tw, int* th, uint32_t w,
                          uint32_t h) {
    if (texture && (*tw != static_cast<int>(w) || *th != static_cast<int>(h))) {
        SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    if (!texture) {
        texture = SDL_CreateTexture(g_canvas.renderer, SDL_PIXELFORMAT_ARGB8888,
                                    SDL_TEXTUREACCESS_STREAMING,
                                    static_cast<int>(w), static_cast<int>(h));
        if (!texture) return nullptr;
        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
        *tw = static_cast<int>(w);
        *th = static_cast<int>(h);
    }
    return texture;
}

// NDS_DRAW_3D_BLEND: the current frame averaged with the one rendered before
// it, as a game's 50/50 display-capture blend shows them. The first frame
// (or one after a size change) is shown alone.
bool upload_wide_blend() {
    uint32_t w = 0, h = 0;
    const uint32_t* const pixels = plugin_wide_image(&w, &h);
    if (!pixels) return false;
    const size_t n = static_cast<size_t>(w) * h;
    const uint64_t serial = nds_gpu3d_wide_image_serial();
    if (serial != g_canvas.wide_cur_serial || g_canvas.wide_cur.size() != n) {
        g_canvas.wide_have_prev = g_canvas.wide_cur.size() == n;
        std::swap(g_canvas.wide_prev, g_canvas.wide_cur);
        g_canvas.wide_cur.assign(pixels, pixels + n);
        g_canvas.wide_cur_serial = serial;
    }
    const std::vector<uint32_t>* shown = &g_canvas.wide_cur;
    if (g_canvas.wide_have_prev) {
        g_canvas.wide_mix.resize(n);
        const uint32_t* a = g_canvas.wide_cur.data();
        const uint32_t* b = g_canvas.wide_prev.data();
        uint32_t* out = g_canvas.wide_mix.data();
        // Per byte floor((a + b) / 2), four channels at once.
        for (size_t i = 0; i < n; ++i)
            out[i] = (a[i] & b[i]) + (((a[i] ^ b[i]) >> 1) & 0x7F7F7F7Fu);
        shown = &g_canvas.wide_mix;
    }
    SDL_Texture* const texture =
        wide_texture(g_canvas.wide3d_blend, &g_canvas.wide3d_blend_w,
                     &g_canvas.wide3d_blend_h, w, h);
    if (!texture) return false;
    SDL_UpdateTexture(texture, nullptr, shown->data(),
                      static_cast<int>(w * sizeof(uint32_t)));
    return true;
}

bool texture_size(SDL_Texture* texture, float* w, float* h) {
#if defined(NDS_HAVE_SDL3)
    return SDL_GetTextureSize(texture, w, h);
#else
    int iw = 0, ih = 0;
    if (SDL_QueryTexture(texture, nullptr, nullptr, &iw, &ih) != 0) return false;
    *w = static_cast<float>(iw);
    *h = static_cast<float>(ih);
    return true;
#endif
}

// The texture for a draw source and its size in DS pixels. `keep`
// (NDS_DRAW_KEEP): a layer or the wide 3D image as last uploaded, without
// refreshing it from this frame.
SDL_Texture* plugin_source(int source, int* w, int* h, bool keep = false) {
    FrontendPresentation* const p = g_canvas.presentation;
    if (!p) return nullptr;
    if (source == NDS_DRAW_TOP_SCREEN || source == NDS_DRAW_BOTTOM_SCREEN) {
        *w = p->screen_widths[source];
        *h = kScreenHeight;
        // HD display capture's image when this frame has one.
        return p->screen_source[source] ? p->screen_source[source]
                                        : p->textures[source];
    }
    if (source == NDS_DRAW_3D) {
        if (!g_canvas.wide3d_fresh && !(keep && g_canvas.wide3d)) {
            uint32_t iw = 0, ih = 0;
            const uint32_t* const pixels = plugin_wide_image(&iw, &ih);
            if (!pixels) return nullptr;
            if (!wide_texture(g_canvas.wide3d, &g_canvas.wide3d_w,
                              &g_canvas.wide3d_h, iw, ih))
                return nullptr;
            SDL_UpdateTexture(g_canvas.wide3d, nullptr, pixels,
                              static_cast<int>(iw * sizeof(uint32_t)));
            g_canvas.wide3d_fresh = true;
            g_canvas.wide3d_ds_w = nds_gpu3d_output_width();
        }
        *w = g_canvas.wide3d_ds_w;
        *h = kScreenHeight;
        return g_canvas.wide3d;
    }
    if (source == NDS_DRAW_3D_BLEND) {
        if (!g_canvas.wide3d_blend_fresh &&
            !(keep && g_canvas.wide3d_blend)) {
            if (!upload_wide_blend()) return nullptr;
            g_canvas.wide3d_blend_fresh = true;
            g_canvas.wide3d_blend_ds_w = nds_gpu3d_output_width();
        }
        *w = g_canvas.wide3d_blend_ds_w;
        *h = kScreenHeight;
        return g_canvas.wide3d_blend;
    }
    const int index = source - NDS_DRAW_LAYER_FIRST;
    if (index < 0 || index >= 2 * NDS_LAYER_COUNT || !g_canvas.have_frame)
        return nullptr;
    const int engine = index / NDS_LAYER_COUNT;
    const int layer = index % NDS_LAYER_COUNT;
    SDL_Texture*& texture = g_canvas.layers[engine][layer];
    if (!texture) {
        texture = SDL_CreateTexture(g_canvas.renderer, SDL_PIXELFORMAT_ARGB8888,
                                    SDL_TEXTUREACCESS_STREAMING, kScreenWidth,
                                    kScreenHeight);
        if (!texture) return nullptr;
        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
        g_canvas.uploaded[engine][layer] = 0;
    }
    if (g_canvas.uploaded[engine][layer] != g_canvas.frame.frame &&
        !(keep && g_canvas.uploaded[engine][layer] != 0)) {
        SDL_UpdateTexture(texture, nullptr, g_canvas.frame.pixels[engine][layer],
                          kScreenWidth * sizeof(uint32_t));
        g_canvas.uploaded[engine][layer] = g_canvas.frame.frame;
    }
    *w = kScreenWidth;
    *h = kScreenHeight;
    return texture;
}

int plugin_source_size(int source, int* w, int* h) {
    int sw = 0, sh = 0;
    if (source == NDS_DRAW_3D || source == NDS_DRAW_3D_BLEND) {
        // The size alone: uploading here would replace an image the plugin
        // keeps on screen (NDS_DRAW_KEEP) with this frame's.
        const int width = nds_gpu3d_output_width();
        if (width <= 0) return 0;
        if (w) *w = width;
        if (h) *h = kScreenHeight;
        return 1;
    }
    if (!plugin_source(source, &sw, &sh)) return 0;
    if (w) *w = sw;
    if (h) *h = sh;
    return 1;
}

// Draw `src` of a texture `sw` x `sh` units across into `dst` (the texture
// may hold more pixels per unit: HD screens).
void plugin_render(SDL_Texture* texture, int sw, int sh, const float* src,
                   const float* dst, float degrees, float alpha, int flags) {
    const bool smooth = (flags & NDS_DRAW_SMOOTH) != 0;
    // Mirrored in the source's own axes, before the turn.
    const int flip = ((flags & NDS_DRAW_FLIP_X) ? SDL_FLIP_HORIZONTAL : 0) |
                     ((flags & NDS_DRAW_FLIP_Y) ? SDL_FLIP_VERTICAL : 0);
    if (!texture || !dst) return;
    float tw = 0.0f, th = 0.0f;
    if (!texture_size(texture, &tw, &th)) return;
    // Source rectangles are in DS pixels; HD textures are larger.
    const float sx = tw / static_cast<float>(sw), sy = th / static_cast<float>(sh);
    const Uint8 a = static_cast<Uint8>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    SDL_SetTextureAlphaMod(texture, a);
    SDL_SetTextureColorMod(texture, static_cast<Uint8>(g_canvas.tint >> 16),
                           static_cast<Uint8>(g_canvas.tint >> 8),
                           static_cast<Uint8>(g_canvas.tint));
#if defined(NDS_HAVE_SDL3)
    SDL_SetTextureScaleMode(texture, smooth ? SDL_SCALEMODE_LINEAR
                                            : SDL_SCALEMODE_NEAREST);
#else
    SDL_SetTextureScaleMode(texture, smooth ? SDL_ScaleModeLinear
                                            : SDL_ScaleModeNearest);
#endif
#if defined(NDS_HAVE_SDL3)
    SDL_FRect s{0.0f, 0.0f, tw, th};
    if (src) s = SDL_FRect{src[0] * sx, src[1] * sy, src[2] * sx, src[3] * sy};
    const SDL_FRect d{dst[0], dst[1], dst[2], dst[3]};
    SDL_RenderTextureRotated(g_canvas.renderer, texture, &s, &d, degrees,
                             nullptr, static_cast<SDL_FlipMode>(flip));
#else
    SDL_Rect s{0, 0, static_cast<int>(tw), static_cast<int>(th)};
    if (src)
        s = SDL_Rect{static_cast<int>(src[0] * sx), static_cast<int>(src[1] * sy),
                     static_cast<int>(src[2] * sx), static_cast<int>(src[3] * sy)};
    const SDL_FRect d{dst[0], dst[1], dst[2], dst[3]};
    SDL_RenderCopyExF(g_canvas.renderer, texture, &s, &d, degrees, nullptr,
                      static_cast<SDL_RendererFlip>(flip));
#endif
    SDL_SetTextureAlphaMod(texture, 255);
    SDL_SetTextureColorMod(texture, 255, 255, 255);
}

void plugin_tint(uint32_t rgb) { g_canvas.tint = rgb & 0xFFFFFFu; }

void plugin_draw(int source, const float* src, const float* dst, float degrees,
                 float alpha, int flags) {
    int sw = 0, sh = 0;
    SDL_Texture* texture =
        plugin_source(source, &sw, &sh, (flags & NDS_DRAW_KEEP) != 0);
    plugin_render(texture, sw, sh, src, dst, degrees, alpha, flags);
}

// Upload `pixels` (w x h, straight alpha) into image slot `slot`.
bool plugin_image_upload(int slot, const uint32_t* pixels, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    SDL_Texture*& texture = g_canvas.images[slot];
    if (texture && (g_canvas.image_w[slot] != w || g_canvas.image_h[slot] != h)) {
        SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    if (!texture) {
        texture = SDL_CreateTexture(g_canvas.renderer, SDL_PIXELFORMAT_ARGB8888,
                                    SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!texture) return false;
        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
        g_canvas.image_w[slot] = w;
        g_canvas.image_h[slot] = h;
    }
    SDL_UpdateTexture(texture, nullptr, pixels, w * static_cast<int>(sizeof(uint32_t)));
    return true;
}

void plugin_image(int slot, const uint32_t* pixels, int w, int h,
                  const float* src, const float* dst, float degrees,
                  float alpha, int flags) {
    if (slot < 0 || slot >= NDS_DRAW_IMAGE_SLOTS || !g_canvas.renderer) return;
    if (pixels && !plugin_image_upload(slot, pixels, w, h)) return;
    plugin_render(g_canvas.images[slot], g_canvas.image_w[slot],
                  g_canvas.image_h[slot], src, dst, degrees, alpha, flags);
}

// NdsTitleDraw.keep_3d: this frame's wide 3D image, its alpha included,
// into an image slot (drawn later with image(slot, NULL, ...)).
int plugin_keep_3d(int slot, int* w, int* h) {
    if (slot < 0 || slot >= NDS_DRAW_IMAGE_SLOTS || !g_canvas.renderer) return 0;
    uint32_t iw = 0, ih = 0;
    const uint32_t* const pixels = plugin_wide_image(&iw, &ih);
    if (!pixels || !plugin_image_upload(slot, pixels, static_cast<int>(iw),
                                        static_cast<int>(ih)))
        return 0;
    if (w) *w = static_cast<int>(iw);
    if (h) *h = static_cast<int>(ih);
    return 1;
}

void plugin_clip(const float* rect) {
    if (!g_canvas.renderer) return;
    if (!rect) {
#if defined(NDS_HAVE_SDL3)
        SDL_SetRenderClipRect(g_canvas.renderer, nullptr);
#else
        SDL_RenderSetClipRect(g_canvas.renderer, nullptr);
#endif
        return;
    }
    // Whole pixels, covering the requested area.
    const int x0 = static_cast<int>(std::floor(rect[0]));
    const int y0 = static_cast<int>(std::floor(rect[1]));
    const int x1 = static_cast<int>(std::ceil(rect[0] + rect[2]));
    const int y1 = static_cast<int>(std::ceil(rect[1] + rect[3]));
    const SDL_Rect r{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
#if defined(NDS_HAVE_SDL3)
    SDL_SetRenderClipRect(g_canvas.renderer, &r);
#else
    SDL_RenderSetClipRect(g_canvas.renderer, &r);
#endif
}

void plugin_fill(const float* dst, uint32_t argb) {
    if (!dst || !g_canvas.renderer) return;
    SDL_SetRenderDrawBlendMode(g_canvas.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(g_canvas.renderer, (argb >> 16) & 0xFFu,
                           (argb >> 8) & 0xFFu, argb & 0xFFu, argb >> 24);
#if defined(NDS_HAVE_SDL3)
    const SDL_FRect r{dst[0], dst[1], dst[2], dst[3]};
    SDL_RenderFillRect(g_canvas.renderer, &r);
#else
    const SDL_FRect r{dst[0], dst[1], dst[2], dst[3]};
    SDL_RenderFillRectF(g_canvas.renderer, &r);
#endif
    SDL_SetRenderDrawBlendMode(g_canvas.renderer, SDL_BLENDMODE_NONE);
}

void render_output_size(SDL_Renderer* renderer, int* w, int* h) {
#if defined(NDS_HAVE_SDL3)
    SDL_GetCurrentRenderOutputSize(renderer, w, h);
#else
    SDL_GetRendererOutputSize(renderer, w, h);
#endif
}

// While a plugin shows the wide 3D image, HD display capture's result is
// never presented: stop paying for it, but keep the asynchronous hi-res
// readback the wide image is read from.
void suspend_hd_capture_for_wide_3d(bool suspend) {
#if defined(NDS_GPU3D_HAVE_READ_HIRES_INTO)
    if (suspend == g_canvas.hd_capture_suspended) return;
    const bool hires = nds_gpu3d_compute_output_texture_hires() != 0u;
    nds_gpu2d_set_hd_capture(!suspend && hires);
    nds_gpu3d_set_hires_readback(hires);
    g_canvas.hd_capture_suspended = suspend;
#else
    (void)suspend;
#endif
}

// Lets the title plugin draw the single window. Its canvas is the window's
// render output in pixels, so a remaster layout can use any window shape;
// mouse events convert through the transform the last frame used, so they
// arrive in the same pixels (convert_mouse_event_to_logical_coordinates).
// True when it drew; the frontend's own canvas is drawn otherwise.
bool present_through_plugin(FrontendPresentation& presentation,
                            SDL_Renderer* renderer,
                            double screen_degrees) {
    if (!nds_title_plugin_active()) return false;
    int output_w = 0, output_h = 0;
    render_output_size(renderer, &output_w, &output_h);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    g_canvas.presentation = &presentation;
    g_canvas.renderer = renderer;
    g_canvas.have_frame = nds_gpu2d_layers(&g_canvas.frame);
    g_canvas.wide3d_fresh = false;
    g_canvas.wide3d_blend_fresh = false;
    g_canvas.wide_fetched = false;
    const NdsTitleDraw draw{output_w, output_h,
                            static_cast<float>(screen_degrees),
                            plugin_source_size, plugin_draw, plugin_fill,
                            plugin_clip, plugin_image, plugin_keep_3d,
                            plugin_tint};
    const bool drew = nds_title_plugin_present(&draw);
    plugin_clip(nullptr);
    plugin_tint(0xFFFFFFu);
    suspend_hd_capture_for_wide_3d(
        drew && (g_canvas.wide3d_fresh || g_canvas.wide3d_blend_fresh));
    return drew;
}

#if defined(NDS_HAVE_COMPUTE_RENDERER)
// Two native-sized slots. Only the producer writes the building slot; main
// presents the prior completed slot, then joins before consuming/reusing either
// slot or touching live simulation. No CPU images grow with internal scale.
struct OwnedPresentationFrame {
    std::vector<uint32_t> pixels[2], native_top, hd_top, hd_below, objects, raster;
    std::vector<int16_t> pcm;
    NdsComputePresentationFrame gl{};
    uint16_t widths[2]{256,256};
    uint64_t system_timestamp{}, audio_epoch{}, digest_epoch{}, job{}, adaptive_ticks{};
    uint64_t emu_begin{}, emu_end{}, cycles_begin{}, cycles_end{};
    bool direct{}, valid{}, powered_off{};

    void Capture(const NdsFrontendOptions& options, bool gl_top) {
        valid=false; gl={}; pcm.clear();
        powered_off=nds_powered_off();
        if (powered_off || nds_gpu3d_compute_runtime_failed()) return;
        if(nds_survivor_host_enabled() &&
           (gl.survivors=nds_gpu2d_survivor_current())) {
            for(unsigned screen=0;screen<2;++screen) {
                widths[screen]=gl.survivors->widths[screen];
                const auto* base=gl.survivors->native_base[screen];
                pixels[screen].assign(base,base+256u*192u);
            }
            native_top.clear();direct=true;adaptive_ticks=0;
            gl.scale=nds_gpu3d_internal_scale();
        } else {
        const auto* native=nds_gpu2d_framebuffer(0);
        native_top.assign(native,native+256u*192u);
        const uint32_t* top=native;
        const uint32_t* bottom=nds_gpu2d_framebuffer(1);
        widths[0]=widths[1]=256;
        nds_gpu2d_invalidate_hd_frame();
        direct=nds_gpu2d_direct_present_frame_active();
        const auto start=SDL_GetPerformanceCounter();
        const bool native_hd=gl_top && nds_gpu3d_internal_scale()>1u &&
                             nds_gpu3d_output_width()==256u;
        if (((options.adaptive_screens & NDS_ADAPTIVE_TOP) || native_hd) && !direct)
            top=nds_gpu2d_adaptive_framebuffer(0,&widths[0]);
        else if (direct) widths[0]=nds_gpu3d_output_width();
        if (options.adaptive_screens & NDS_ADAPTIVE_BOTTOM)
            bottom=nds_gpu2d_adaptive_framebuffer(1,&widths[1]);
        adaptive_ticks=SDL_GetPerformanceCounter()-start;
        pixels[0].assign(top,top+(direct ? 256u : widths[0])*192u);
        pixels[1].assign(bottom,bottom+widths[1]*192u);
        gl.has_direct=nds_gpu2d_direct_frame(&gl.direct);
        if (gl.has_direct) {
            objects.assign(gl.direct.object_pixels,
                           gl.direct.object_pixels+gl.direct.width*192u);
            gl.direct.object_pixels=objects.data();
            if (gl.direct.raster_params) {
                raster.assign(gl.direct.raster_params,gl.direct.raster_params+192u*4u);
                gl.direct.raster_params=raster.data();
            }
        }
        gl.has_hd=nds_gpu2d_hd_frame_peek(&gl.hd);
        if (gl.has_hd) {
            const size_t count=size_t(gl.hd.width)*192u*2u;
            hd_top.assign(gl.hd.top_pixels,gl.hd.top_pixels+count);
            hd_below.assign(gl.hd.below_pixels,gl.hd.below_pixels+count);
            gl.hd.top_pixels=hd_top.data(); gl.hd.below_pixels=hd_below.data();
        }
        gl.native_texture=nds_gpu3d_compute_output_texture();
        gl.hires_texture=nds_gpu3d_compute_output_texture_hires();
        gl.scale=nds_gpu3d_internal_scale();
        }
        std::array<int16_t,2048> samples{};
        for (uint32_t frames; (frames=nds_spu_read_output(samples.data(),1024));) {
            if (pcm.size()+frames*2u>65536u)
                throw std::runtime_error("CPU frame PCM exceeds bounded publication");
            pcm.insert(pcm.end(),samples.begin(),samples.begin()+frames*2u);
        }
        system_timestamp=scheduler_system_timestamp();
        audio_epoch=nds_spu_presentation_epoch();
        valid=true;
    }
};
#endif

PresentationTicks present_screens(FrontendPresentation& presentation,
                                  const uint32_t* top_pixels,
                                  int top_width,
                                  const uint32_t* bottom_pixels,
                                  int bottom_width,
                                  RecompRuntimeUi* runtime_ui,
                                  bool virtual_stylus_visible,
                                  float virtual_stylus_x,
                                  float virtual_stylus_y,
                                  const char* savestate_notice
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                                  ,const NdsComputePresentationFrame* owned = nullptr
#endif
                                  ) {
    PresentationTicks ticks{};
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    const auto* survivors=owned?owned->survivors:
        nds_survivor_host_enabled()?nds_gpu2d_survivor_current():nullptr;
    if(presentation.pip && presentation.gl_top && !survivors) {
        // Before the first GPU publication, and immediately after a paused
        // state load, the canonical saved CPU images are the current frame.
        const auto p=nds_screen_placement(NdsScreenLayout::PictureInPicture,
            presentation.screen_widths[0],presentation.screen_widths[1],presentation.pip_corner,presentation.pip_main);
        std::vector<uint32_t> pixels(size_t(p.width)*p.height,0xFF000000u);
        const uint32_t* sources[2]{top_pixels,bottom_pixels};const int widths[2]{top_width,bottom_width};
        for(unsigned layer=0;layer<2;++layer) {
            const unsigned screen=layer?p.main_screen^1u:p.main_screen;const auto& r=p.screens[screen];
            if(!sources[screen])continue;
            for(int y=0;y<r.h;++y)for(int x=0;x<r.w;++x) {
                const int logical=x*presentation.screen_widths[screen]/r.w;
                const int sx=logical-(presentation.screen_widths[screen]-widths[screen])/2;
                const auto color=sx>=0&&sx<widths[screen]
                    ? sources[screen][(y*192/r.h)*widths[screen]+sx] : 0xFF000000u;
                auto& destination=pixels[(r.y+y)*p.width+r.x+x];
                destination=nds_screen_blend_pixel(destination,color,nds_screen_opacity(p,screen));
            }
        }
        NdsComputePresentationFrame flat{};NdsComputePresentTicks gl{};
        const auto* shown=runtime_menu_overlay(runtime_ui,pixels.data(),p.width,p.height);
        ticks.ok=nds_compute_host_present_top(shown,uint16_t(p.width),nullptr,&gl,presentation.antialiasing,&flat);
        ticks.upload=gl.upload;ticks.draw=gl.draw;ticks.swap=gl.swap;
        return ticks;
    }
    if(presentation.pip && presentation.gl_top && survivors) {
        const auto placement=nds_screen_placement(NdsScreenLayout::PictureInPicture,
            survivors->widths[0],survivors->widths[1],presentation.pip_corner,presentation.pip_main);
        std::vector<uint32_t> black[2],white[2];
        const bool menu=runtime_ui&&(recomp_runtime_ui_is_open(runtime_ui)||recomp_runtime_ui_toast_visible(runtime_ui));
        for(unsigned screen=0;screen<2;++screen) {
            const unsigned w=survivors->widths[screen];
            const bool pointer=screen==1 && virtual_stylus_visible;
            const bool notice=screen==placement.main_screen && savestate_notice && *savestate_notice;
            if(!(menu&&screen==placement.main_screen)&&!pointer&&!notice)continue;
            black[screen].assign(w*192,0xFF000000u);white[screen].assign(w*192,0xFFFFFFFFu);
            for(auto* pixels:{black[screen].data(),white[screen].data()}) {
                if(menu&&screen==placement.main_screen)
                    recomp_runtime_ui_render_argb8888(runtime_ui,pixels,w,192,w*4);
                const auto put=[&](int x,int y,uint32_t color){if(x>=0&&x<int(w)&&y>=0&&y<192)pixels[y*w+x]=color;};
                if(pointer) {
                    const int x=int(w-256)/2+int(std::lround(virtual_stylus_x)),y=int(std::lround(virtual_stylus_y));
                    for(int d=-5;d<=5;++d)if(d<=-2||d>=2){put(x+d,y,0xFFFFFF00u);put(x,y+d,0xFFFFFF00u);}
                }
                if(notice) {
                    for(int y=144;y<188;++y)for(int x=5;x<std::min<int>(w-5,251);++x)put(x,y,0xFF0A0A0Au);
                    int row=0,col=0;
                    for(const char* c=savestate_notice;*c&&row<5;++c) {
                        if(*c=='\n'||col==40){++row;col=0;if(*c=='\n')continue;if(row==5)break;}
                        const char* glyph=notice_glyph(*c);
                        for(int gy=0;gy<7;++gy)for(int gx=0;gx<5;++gx)
                            if(glyph[gy*5+gx]=='1')put(8+col*6+gx,147+row*8+gy,0xFFFFFFFFu);
                        ++col;
                    }
                }
            }
        }
        const uint32_t* b[2]{black[0].empty()?nullptr:black[0].data(),black[1].empty()?nullptr:black[1].data()};
        const uint32_t* w[2]{white[0].empty()?nullptr:white[0].data(),white[1].empty()?nullptr:white[1].data()};
        NdsComputePresentTicks gl{};
        ticks.ok=nds_survivor_host_present_layout(presentation.windows[0],survivors,placement,b,w,presentation.antialiasing,&gl);
        ticks.upload+=gl.upload;ticks.draw+=gl.draw;ticks.swap+=gl.swap;
        return ticks;
    }
    if(presentation.gl_top&&nds_survivor_host_enabled()&&survivors) {
        const bool menu=runtime_ui&&(recomp_runtime_ui_is_open(runtime_ui)||
                                    recomp_runtime_ui_toast_visible(runtime_ui));
        auto overlay=[&](unsigned screen,std::vector<uint32_t>& black,std::vector<uint32_t>& white) {
            if(!menu)return;
            const unsigned w=survivors->widths[screen];
            black.assign(w*192,0xFF000000u);white.assign(w*192,0xFFFFFFFFu);
            for(auto* pixels:{black.data(),white.data()})
                recomp_runtime_ui_render_argb8888(runtime_ui,pixels,w,192,w*4);
        };
        std::vector<uint32_t> black,white;
        overlay(0,black,white);
        NdsComputePresentTicks top{};
        if(!nds_survivor_host_present_top(presentation.windows[0],survivors,
            black.empty()?nullptr:black.data(),white.empty()?nullptr:white.data(),
            presentation.antialiasing,&top)){ticks.ok=false;return ticks;}
        ticks.upload+=top.upload;ticks.draw+=top.draw;ticks.swap+=top.swap;

        auto* renderer=presentation.renderers[1];
        const unsigned w=survivors->widths[1];
        const SDL_Rect destination{0,0,int(w),192};
        const CanvasView view=canvas_view(presentation,1);
        SDL_Texture* gpu_bottom=nullptr;
        if(survivors->needs_gpu[1]&&!survivors->capture) {
            // Render the GPU image at the exact presented size of its LCD.
            const auto shown=nds_canvas_rect_to_device(view.layout,view.canvas,{0,0,int(w),192});
            const int vw=shown.w,vh=shown.h;
            black.clear();white.clear();overlay(1,black,white);
            NdsComputePresentTicks bottom{};
            gpu_bottom=nds_survivor_host_present_bottom(survivors,vw,vh,
                black.empty()?nullptr:black.data(),white.empty()?nullptr:white.data(),
                presentation.antialiasing,&bottom);
            if(!gpu_bottom){ticks.ok=false;return ticks;}
            ticks.upload+=bottom.upload;ticks.draw+=bottom.draw;ticks.swap+=bottom.swap;
        } else {
            // The legacy SDL image remains native 2D data. A wider logical
            // LCD centers it without invoking the 3D image observer.
            std::vector<uint32_t> centered;
            const uint32_t* pixels=survivors->native_base[1];
            if(w!=256) {
                centered.assign(w*192,0xFF000000u);
                for(unsigned y=0;y<192;++y)
                    std::copy_n(pixels+y*256,256,centered.data()+y*w+(w-256)/2);
                pixels=centered.data();
            }
            pixels=runtime_menu_overlay(runtime_ui,pixels,w,192);
            const auto start=SDL_GetPerformanceCounter();
            SDL_UpdateTexture(presentation.textures[1],nullptr,pixels,w*4);
            ticks.upload+=SDL_GetPerformanceCounter()-start;
        }
        auto start=SDL_GetPerformanceCounter();
        SDL_SetRenderDrawColor(renderer,20,20,20,255);SDL_RenderClear(renderer);
        if(gpu_bottom)render_texture(view,gpu_bottom,destination);
        else render_screen(presentation,view,1,destination);
        if(virtual_stylus_visible) {
            const SDL_Rect touch{int(w-256)/2,0,256,192};
            draw_virtual_stylus(view,touch,virtual_stylus_x,virtual_stylus_y);
        }
        draw_savestate_notice(view,destination,savestate_notice);
        ticks.draw+=SDL_GetPerformanceCounter()-start;
        start=SDL_GetPerformanceCounter();review_present_renderer(renderer,1);
        ticks.swap+=SDL_GetPerformanceCounter()-start;
        return ticks;
    }
#endif
    if (presentation.gl_top) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        NdsGpu2dDirectFrame direct_frame{};
        const bool latency = nds_frontend_latency::enabled.load(std::memory_order_relaxed);
        const auto pool_begin = latency ? SDL_GetPerformanceCounter() : 0;
        const bool direct = owned ? (direct_frame=owned->direct,owned->has_direct)
                                  : nds_gpu2d_direct_frame(&direct_frame);
        if (latency) ticks.pool_wait = SDL_GetPerformanceCounter() - pool_begin;
        NdsComputePresentTicks gl_ticks{};
        gl_ticks.diagnostic = latency;
        if (!nds_compute_host_present_top(
                top_pixels, static_cast<uint16_t>(top_width),
                direct ? &direct_frame : nullptr, &gl_ticks,
                presentation.antialiasing,owned)) {
            std::fprintf(stderr, "[gpu3d] direct top presentation failed\n");
            ticks.ok = false;
            return ticks;
        }
        ticks.upload += gl_ticks.upload;
        ticks.draw += gl_ticks.draw;
        ticks.swap += gl_ticks.swap;
        ticks.gl_setup = gl_ticks.setup;
        ticks.gl_error = gl_ticks.error;
        const auto overlay_begin = latency ? SDL_GetPerformanceCounter() : 0;
        bottom_pixels = runtime_menu_overlay(
            runtime_ui, bottom_pixels, bottom_width, kScreenHeight);
        if (latency) ticks.overlay = SDL_GetPerformanceCounter() - overlay_begin;
        uint64_t start = SDL_GetPerformanceCounter();
        SDL_UpdateTexture(presentation.textures[1], nullptr, bottom_pixels,
                          bottom_width * sizeof(uint32_t));
        ticks.upload += SDL_GetPerformanceCounter() - start;
        const SDL_Rect screen_rect{
            0, 0, presentation.screen_widths[1], kScreenHeight};
        SDL_Renderer* renderer = presentation.renderers[1];
        start = SDL_GetPerformanceCounter();
        const CanvasView view = canvas_view(presentation, 1);
        SDL_SetRenderDrawColor(renderer, 20, 20, 20, 255);
        SDL_RenderClear(renderer);
        render_screen(presentation, view, 1, screen_rect);
        if (virtual_stylus_visible)
            draw_virtual_stylus(view, screen_rect,
                                virtual_stylus_x, virtual_stylus_y);
        draw_savestate_notice(view, screen_rect, savestate_notice);
        ticks.draw += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
        review_present_renderer(renderer,1);
        ticks.swap += SDL_GetPerformanceCounter() - start;
#endif
        return ticks;
    }
    // The menu is drawn into one screen's native pixels (a book layout draws
    // it upright over both screens instead).
    const int menu_screen =
        presentation.book || !runtime_ui || !recomp_runtime_ui_is_open(runtime_ui)
            ? -1
        : presentation.pip && presentation.pip_main == NdsPipMainScreen::Bottom
            ? 1 : 0;
    if (menu_screen == 1)
        bottom_pixels = runtime_menu_overlay(runtime_ui, bottom_pixels, bottom_width, kScreenHeight);
    else if (menu_screen == 0)
        top_pixels = runtime_menu_overlay(runtime_ui, top_pixels, top_width, kScreenHeight);
    uint64_t start = SDL_GetPerformanceCounter();
    SDL_UpdateTexture(presentation.textures[0], nullptr, top_pixels,
                      top_width * sizeof(uint32_t));
    SDL_UpdateTexture(presentation.textures[1], nullptr, bottom_pixels,
                      bottom_width * sizeof(uint32_t));
    // HD display capture: a screen with an HD image for this frame draws it
    // in place of its native texture, in every layout. Not while the menu is
    // composited into the native top screen, nor on a widened screen.
    for (int screen = 0; screen < 2; ++screen) {
        presentation.screen_source[screen] = presentation.textures[screen];
        const uint32_t* hd = nullptr;
        uint16_t hd_width = 0;
        uint16_t hd_height = 0;
        if (screen == menu_screen ||
            presentation.screen_widths[screen] != kScreenWidth ||
            !nds_gpu2d_hd_capture_image(screen, &hd, &hd_width, &hd_height))
            continue;
        SDL_Texture*& texture = presentation.hd_textures[screen];
        if (texture && (presentation.hd_sizes[screen][0] != hd_width ||
                        presentation.hd_sizes[screen][1] != hd_height)) {
            SDL_DestroyTexture(texture);
            texture = nullptr;
        }
        if (!texture) {
            texture = SDL_CreateTexture(
                presentation.renderers[screen], SDL_PIXELFORMAT_ARGB8888,
                SDL_TEXTUREACCESS_STREAMING, hd_width, hd_height);
            if (!texture) {
                std::fprintf(stderr, "[sdl] HD texture %ux%u failed: %s\n",
                             hd_width, hd_height, SDL_GetError());
                continue;
            }
            set_texture_scale_linear(texture);
            presentation.hd_sizes[screen][0] = hd_width;
            presentation.hd_sizes[screen][1] = hd_height;
        }
        SDL_UpdateTexture(texture, nullptr, hd, hd_width * sizeof(uint32_t));
        presentation.screen_source[screen] = texture;
    }
    ticks.upload += SDL_GetPerformanceCounter() - start;
    if (!presentation.separate) {
        SDL_Renderer* renderer = presentation.renderers[0];
        start = SDL_GetPerformanceCounter();
        // A title plugin may draw the whole window (not while the settings
        // menu is open: the menu keeps the frontend's own layout).
        const double screen_degrees =
            presentation.book
                ? nds_book_rotation_degrees(presentation.book_left_handed)
                : 0.0;
        const bool menu_open = runtime_ui && recomp_runtime_ui_is_open(runtime_ui);
        const bool plugin_drew =
            !menu_open &&
            present_through_plugin(presentation, renderer, screen_degrees);
        const CanvasView view = canvas_view(presentation, 0);
        if (!plugin_drew) {
            const uint8_t shade = presentation.gap ? 0 : 20;  // the gap is black
            SDL_SetRenderDrawColor(renderer, shade, shade, shade, 255);
            SDL_RenderClear(renderer);
        }
        if (plugin_drew) {
            // The notice in the window's own pixels.
            CanvasView window_view = view;
            int output_w = 0, output_h = 0;
            render_output_size(renderer, &output_w, &output_h);
            window_view.canvas = {output_w, output_h, NdsCanvasFit::Adaptive};
            window_view.layout =
                nds_canvas_layout(window_view.canvas, output_w, output_h);
            draw_savestate_notice(window_view, SDL_Rect{0, 0, output_w, output_h},
                                  savestate_notice);
        } else if (presentation.book) {
            render_screen(presentation, view, 0,
                          book_destination(presentation, 0), 255, screen_degrees);
            render_screen(presentation, view, 1,
                          book_destination(presentation, 1), 255, screen_degrees);
            if (virtual_stylus_visible)
                draw_book_virtual_stylus(view, presentation,
                                         virtual_stylus_x, virtual_stylus_y);
            // Host text (notice, menu) stays upright across the canvas.
            draw_savestate_notice(
                view,
                SDL_Rect{0, 0, 2 * kBookAreaWidth, presentation.canvas_width},
                savestate_notice);
            draw_book_menu(presentation, view, runtime_ui);
        } else {
            const auto placement=nds_screen_placement(presentation.pip?NdsScreenLayout::PictureInPicture:NdsScreenLayout::Stacked,
                presentation.screen_widths[0],presentation.screen_widths[1],presentation.pip_corner,presentation.pip_main,presentation.gap);
            const auto& a=placement.screens[0];const auto& b=placement.screens[1];
            const SDL_Rect top_rect{a.x,a.y,a.w,a.h},bottom_rect{b.x,b.y,b.w,b.h};
            const auto pointer=[&] {
                if(!virtual_stylus_visible)return;
                const auto r=nds_bottom_touch_rect(placement,presentation.screen_widths[1]);
                const SDL_Rect touch{r.x,r.y,r.w,r.h};
                draw_virtual_stylus(view,touch,virtual_stylus_x,virtual_stylus_y);
            };
            render_screen(presentation,view,int(placement.main_screen),placement.main_screen?bottom_rect:top_rect);
            if(placement.main_screen==1)pointer();
            render_screen(presentation,view,int(placement.main_screen^1u),placement.main_screen?top_rect:bottom_rect,
                nds_screen_opacity(placement,placement.main_screen^1u));
            if(placement.main_screen==0)pointer();
            draw_savestate_notice(view, presentation.pip?(placement.main_screen?bottom_rect:top_rect):bottom_rect, savestate_notice);
        }
        draw_host_menu(presentation);
        ticks.draw += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
        review_present_renderer(renderer,0);
        ticks.swap += SDL_GetPerformanceCounter() - start;
        return ticks;
    }

    for (int screen = 0; screen < 2; ++screen) {
        const SDL_Rect screen_rect{
            0, 0, presentation.screen_widths[screen], kScreenHeight};
        SDL_Renderer* renderer = presentation.renderers[screen];
        start = SDL_GetPerformanceCounter();
        const CanvasView view = canvas_view(presentation, screen);
        SDL_SetRenderDrawColor(renderer, 20, 20, 20, 255);
        SDL_RenderClear(renderer);
        render_screen(presentation, view, screen, screen_rect);
        if (screen == 1 && virtual_stylus_visible)
            draw_virtual_stylus(view, screen_rect,
                                virtual_stylus_x, virtual_stylus_y);
        if (screen == 1)
            draw_savestate_notice(view, screen_rect, savestate_notice);
        ticks.draw += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
        review_present_renderer(renderer,unsigned(screen));
        ticks.swap += SDL_GetPerformanceCounter() - start;
    }
    return ticks;
}

} // namespace

int nds_run_interactive_frontend(const NdsFrontendOptions& initial_options) {
    g_frontend_thread = std::this_thread::get_id();
    NdsFrontendOptions options = initial_options;
    if (nds_frontend_owner_review_enabled()) options.start_paused = true;
    SDL_SetMainReady();
    // SDL_INIT_TIMER matters on Windows: it raises the OS timer resolution
    // to 1 ms (SDL_HINT_TIMER_RESOLUTION default). Without it SDL_Delay(1)
    // sleeps a full ~15.6 ms scheduler quantum, so the audio-queue throttle
    // overshoots every frame, pinning the loop at ~57 FPS and cyclically
    // starving the audio queue (the audible boot crackle).
    if (options.capture.enabled) {
        // No window, no audio device, no GL: SDL's dummy drivers and the
        // software renderer; the composed canvas is written by NdsCapture.
#if defined(_WIN32)
        _putenv_s("SDL_VIDEODRIVER", "dummy");
        _putenv_s("SDL_AUDIODRIVER", "dummy");
        _putenv_s("NDS_SDL_RENDER_DRIVER", "software");
#else
        setenv("SDL_VIDEODRIVER", "dummy", 1);
        setenv("SDL_AUDIODRIVER", "dummy", 1);
        setenv("NDS_SDL_RENDER_DRIVER", "software", 1);
#endif
        g_capture.opt = options.capture;
        try {
            g_capture.open(kAudioFrequency);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "capture: %s\n", error.what());
            return 2;
        }
    }
    if (!sdl_init_frontend()) {
        std::fprintf(stderr, "[sdl] init failed: %s\n", SDL_GetError());
        return 1;
    }
    if (!sdl_set_thread_priority_high())
        std::fprintf(stderr, "[sdl] thread priority unchanged: %s\n",
                     SDL_GetError());

#if !defined(NDS_HAVE_SDL3)
    if (!SDL_SetHintWithPriority(SDL_HINT_RENDER_SCALE_QUALITY, "0",
                                 SDL_HINT_OVERRIDE)) {
        std::fprintf(stderr,
                     "[sdl] render scale quality hint was not applied\n");
    }
#endif
    FrontendPresentation presentation{};
    if (!create_presentation(options, presentation, !g_capture.opt.enabled)) {
        SDL_Quit();
        return 1;
    }
    // Pointer geometry of the current layout; recomputed when the runtime
    // menu rebuilds the presentation in another layout or changes the gap.
    int bottom_content_left = 0;
    int top_content_left = 0;
    NdsScreenPlacement touch_placement{};
    NdsScreenRect bottom_touch_rect{};
    // Shared-window click routing: the rendered top screen and the native
    // 256-wide touch area (in a book layout, their turned areas).
    NdsLogicalRect stacked_top_screen{};
    NdsLogicalRect stacked_bottom_touch{};
    TouchMapping touch_mapping{};
    auto refresh_layout_geometry = [&]() {
        const int bottom_logical_width = presentation.separate
            ? presentation.screen_widths[1]
            : presentation.canvas_width;
        bottom_content_left = (bottom_logical_width - kScreenWidth) / 2;
        top_content_left = presentation.separate
            ? 0
            : (presentation.canvas_width - presentation.screen_widths[0]) / 2;
        touch_placement = nds_screen_placement(options.screen_layout,
            presentation.separate ? bottom_logical_width
                                  : presentation.screen_widths[0],
            presentation.screen_widths[1], presentation.pip_corner,
            presentation.pip_main, presentation.gap);
        bottom_touch_rect =
            nds_bottom_touch_rect(touch_placement, presentation.screen_widths[1]);
        if (presentation.book) {
            stacked_top_screen = nds_book_screen_area(
                presentation.book_left_handed, 0,
                presentation.screen_widths[0], presentation.canvas_width);
            stacked_bottom_touch = nds_book_screen_area(
                presentation.book_left_handed, 1, kScreenWidth,
                presentation.canvas_width);
        } else {
            const auto& top = touch_placement.screens[0];
            stacked_top_screen = {top.x, top.y, top.w, top.h};
            stacked_bottom_touch = {bottom_touch_rect.x, bottom_touch_rect.y,
                                    bottom_touch_rect.w, bottom_touch_rect.h};
        }
        touch_mapping = TouchMapping{options.screen_layout, touch_placement,
                                     presentation.canvas_width,
                                     presentation.screen_widths[1]};
    };
    refresh_layout_geometry();
    // Relative stylus input (mouse deltas, stick) arrives along the window's
    // axes; on a turned book screen it must move along the screen's own.
    auto turn_stylus_delta = [&](float& dx, float& dy) {
        if (!presentation.book) return;
        const float window_dx = dx;
        const float window_dy = dy;
        nds_book_turn_delta(presentation.book_left_handed, window_dx,
                            window_dy, &dx, &dy);
    };
    std::fprintf(stderr,
        "[sdl] layout=%s fullscreen=%s adaptive=%s supersampling=%ux aa=%ux "
        "internal=%ux\n",
        nds_screen_layout_name(options.screen_layout),
        nds_fullscreen_mode_name(options.fullscreen),
        nds_adaptive_screens_name(options.adaptive_screens),
        static_cast<unsigned>(options.supersampling),
        static_cast<unsigned>(options.antialiasing),
        static_cast<unsigned>(options.internal_resolution));
    // A title plugin may need a wider host 3D raster (its wide_3d_width).
    const uint16_t output_width = static_cast<uint16_t>(std::max<int>(
        std::max(presentation.screen_widths[0], presentation.screen_widths[1]),
        nds_title_plugin_wide_3d_width()));
    if (!nds_gpu3d_set_output_width(output_width)) {
        std::fprintf(stderr,
                     "[sdl] adaptive 3D width %u is unavailable\n",
                     output_width);
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    // Must precede nds_compute_host_start(): the scale is a baked shader
    // constant, so it has to be known before the renderer compiles anything.
    //
    // Deliberately NOT gated on the direct presenter. Rendering at scale and
    // presenting at scale are separate: the scaled raster still point-samples
    // the same native surface every faithful consumer reads, so a run without
    // the GPU presenter is a valid way to prove that invariance holds. Only
    // the visible benefit needs gl_top, so that is what the notice says.
    const uint8_t initial_internal_resolution = options.internal_resolution;
    if (!nds_gpu3d_set_internal_scale(initial_internal_resolution)) {
        std::fprintf(stderr,
                     "[sdl] internal resolution %ux is unavailable\n",
                     static_cast<unsigned>(initial_internal_resolution));
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    if (options.internal_resolution > 1 && !presentation.gl_top) {
        std::fprintf(stderr,
            "[sdl] internal resolution %ux is presented for display-capture "
            "scenes only (HD capture); direct 3D needs the separate-window "
            "OpenGL top-screen presenter\n",
            static_cast<unsigned>(options.internal_resolution));
    }
    // The adaptive compositor only pays for the extra per-pixel stores when
    // something can consume them.
    nds_gpu2d_set_hd_emit(initial_internal_resolution > 1 &&
                          presentation.gl_top);
    nds_frontend_apply_texture_options(options);

#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // Activate only after every fallible visible-frontend allocation. From
    // here onward teardown always destroys the compute renderer while this
    // context is current.
    if (!nds_compute_host_start(
            presentation.gl_top ? presentation.windows[0] : nullptr)) {
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    // Auto is allowed to recover from missing/failed GL 4.3. A direct-top
    // presentation was created without an SDL renderer, so rebuild the same
    // windows on the faithful SDL/software path after that fallback.
    if (presentation.gl_top && !nds_compute_host_active()) {
        destroy_presentation(presentation);
        presentation = {};
        if (!create_presentation(options, presentation, false)) {
            SDL_Quit();
            return 1;
        }
    }
    if(presentation.gl_top&&nds_survivor_host_requested()&&nds_compute_host_active()) {
        nds_gpu2d_set_survivor_widths(
            presentation.screen_widths[0],presentation.screen_widths[1]);
        if(!nds_survivor_host_start(presentation.renderers[1])) {
            std::fprintf(stderr,"[gpu3d] CPU survivor presentation unavailable; using existing renderer\n");
            if(presentation.pip) {
                nds_compute_host_stop();
                destroy_presentation(presentation); presentation={};
                if(!create_presentation(options,presentation,false) || !nds_compute_host_start(nullptr)) {
                    destroy_presentation(presentation); SDL_Quit(); return 1;
                }
            }
        }
    }
    nds_gpu2d_set_direct_present(
        nds_compute_host_has_visible_context()&&!nds_survivor_host_enabled());
    const char* window_direct = std::getenv("NDS_COMPUTE_WINDOW_DIRECT");
    bool qualified_hd_windows = false;
#if defined(NDS_MKDS_PERFORMANCE) && !defined(NDS_MPH_PERFORMANCE)
    // Only the MKDS-only enhanced package has qualified the HD window path.
    // Other title/profile bundles retain the existing 1x probe admission.
    qualified_hd_windows = nds_performance_execution();
#endif
    const bool window_requested = window_direct ?
        std::strcmp(window_direct, "1") == 0 : qualified_hd_windows;
    nds_gpu2d_set_direct_windows(window_requested &&
        (qualified_hd_windows || options.internal_resolution == 1u));
    // Only where a hi-res 3D surface exists to rebuild captures from.
    nds_gpu2d_set_hd_capture(nds_gpu3d_compute_output_texture_hires() != 0u);
#else
    if (nds_gpu3d_renderer_policy() == NdsGpu3dRendererPolicy::Auto) {
        std::fprintf(stderr,
            "[gpu3d] OpenGL renderer not built; "
            "automatic fallback to threaded soft\n");
    }
#endif

    // "Frame interpolation (experimental)" — docs/frame_interpolation.md.
    // Resolved here, after the compute-renderer fallback above, because that
    // can rebuild the presentation on the SDL path and clear gl_top.
    //
    // Diagnostic-only override: NDS_FRAME_INTERPOLATION_MIN_REFRESH=<hz>
    // lowers the refresh gate so the blend path can be exercised on a 60 Hz
    // panel during validation. Leave it unset in normal use — a synthetic
    // present has nowhere to land on a display that is not comfortably above
    // 60 Hz, and forcing one only spends present time for no visible frame.
    constexpr int kInterpolationMinRefreshHz = 100;
    // The audio queue is this frontend's real-time clock, so it is also the
    // budget for the extra present: a blend happens only while the queue
    // still holds a comfortable runway (half the steady-state target, ~31 ms).
    // At or below that the loop is not keeping up and the synthetic present is
    // skipped for that frame. Nothing in this path ever sleeps or busy-loops.
    constexpr uint32_t kInterpolationAudioFloorFrames = kAudioQueueFrames / 2;
    int interpolation_min_refresh_hz = kInterpolationMinRefreshHz;
    if (const uint64_t forced_min_refresh =
            environment_u64("NDS_FRAME_INTERPOLATION_MIN_REFRESH")) {
        interpolation_min_refresh_hz =
            static_cast<int>(std::min<uint64_t>(forced_min_refresh, 1000));
        std::fprintf(stderr,
            "[sdl] frame interpolation: diagnostic min-refresh override "
            "%d Hz\n", interpolation_min_refresh_hz);
    }
    const bool interpolation_requested =
        options.frame_interpolation == NdsFrameInterpolation::Blend;
    bool interpolation_active = false;
    int interpolation_refresh_hz = 0;
    if (interpolation_requested) {
        if (presentation.gl_top) {
            std::fprintf(stderr,
                "[sdl] frame interpolation (experimental) is disabled: the "
                "direct OpenGL top-screen presenter owns its own swap and "
                "needs an offscreen output texture before a blended frame "
                "can be inserted\n");
        } else {
            interpolation_refresh_hz =
                window_refresh_hz(presentation.windows[0]);
            if (interpolation_refresh_hz <= 0) {
                interpolation_refresh_hz = 0;
                std::fprintf(stderr,
                    "[sdl] frame interpolation: display refresh unavailable "
                    "(%s)\n", SDL_GetError());
            }
            interpolation_active =
                interpolation_refresh_hz >= interpolation_min_refresh_hz;
            std::fprintf(stderr,
                "[sdl] frame interpolation (experimental): mode=blend "
                "active=%s refresh=%dHz min_refresh=%dHz\n",
                interpolation_active ? "yes" : "no",
                interpolation_refresh_hz, interpolation_min_refresh_hz);
        }
    }

    const bool latency_trace = nds_frontend_latency::begin();
    AudioQueue audio_queue{};
    if (const char* mute = std::getenv("NDS_FRONTEND_AUDIO_MUTE"))
        audio_queue.output_muted = std::strcmp(mute, "1") == 0;
    SDL_AudioSpec want{};
    // The mixer runs once per 1024 DS system cycles. Request its integer host
    // rate directly; the sub-sample remainder is absorbed by the bounded queue
    // instead of producing a roughly once-per-second underrun at 32768 Hz.
    want.freq = kAudioFrequency;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
#if !defined(NDS_HAVE_SDL3)
    want.samples = 1024;
    want.callback = audio_callback;
    want.userdata = &audio_queue;
#endif
    NdsAudioDevice audio{};
    if (!g_capture.opt.enabled) {
        audio = open_audio_device(audio_queue, want);
        if (!audio)
            std::fprintf(stderr, "[sdl] audio unavailable: %s\n", SDL_GetError());
        else
            std::fprintf(stderr, "[sdl] audio driver: %s, output muted: %s\n",
                SDL_GetCurrentAudioDriver(), audio_queue.output_muted ? "yes" : "no");
    }
    set_audio_volume(audio, audio_queue, options.volume);
    HostMic host_mic;
    if (options.host_microphone) {
        if (open_host_mic(host_mic))
            std::fprintf(stderr, "[sdl] microphone: host recording device\n");
        else
            std::fprintf(stderr, "[sdl] microphone unavailable: %s\n",
                         SDL_GetError());
    }

    std::fprintf(stderr,
        "[sdl] controls: gamepad=Player 1 | bottom mouse=touch | "
        "Esc=menu (its Controls page lists and changes the rest)\n");
    if (options.relative_mouse_touch) {
        std::fprintf(stderr,
            "[sdl] relative mouse: click game screen to capture; "
            "Esc or focus loss releases; sensitivity=%u%% invert-y=%s "
            "aim=%s\n",
            static_cast<unsigned>(options.relative_mouse_sensitivity),
            options.relative_mouse_invert_y ? "on" : "off",
            options.relative_mouse_direct_aim ? "direct-unbounded"
                                              : "virtual-touch");
    }
    const bool mph_prime_controls_available =
        options.mph_prime_controls && options.relative_mouse_direct_aim;
    const bool mph_prime_unified_window_focus =
        mph_prime_controls_available &&
        options.mph_prime_unified_window_focus;
    const bool virtual_stylus_available =
        options.virtual_stylus.enabled && !mph_prime_controls_available;
    MphPrimeBindingSet mph_prime_bindings{};
    MphPadBindingSet mph_pad_bindings{};
    if (mph_prime_controls_available) {
        mph_prime_bindings = make_mph_prime_bindings(options.mph_bindings);
        mph_pad_bindings = make_mph_pad_bindings(options.mph_pad_bindings);
        if (!mph_prime_bindings.valid || !mph_pad_bindings.valid) {
            destroy_presentation(presentation);
            SDL_Quit();
            return 1;
        }
        std::fprintf(stderr,
            "[sdl] MPH Prime Controls: melonPrimeDS bindings enabled; "
            "virtual stylus sensitivity=%u%%\n",
            static_cast<unsigned>(
                options.mph_virtual_stylus_sensitivity));
    }
    MphPrimeBinding virtual_stylus_binding =
        parse_mph_prime_binding(options.virtual_stylus.binding);
    MphPrimeBinding virtual_stylus_tap_binding =
        parse_mph_prime_binding(options.virtual_stylus.tap_binding);
    bool virtual_stylus_hold_recognized = true;
    bool virtual_stylus_tap_recognized = true;
    MphPadBinding virtual_stylus_pad_hold =
        parse_mph_pad_binding(options.virtual_stylus.pad_hold_binding,
                              &virtual_stylus_hold_recognized);
    MphPadBinding virtual_stylus_pad_tap =
        parse_mph_pad_binding(options.virtual_stylus.pad_tap_binding,
                              &virtual_stylus_tap_recognized);
    if (virtual_stylus_available &&
        ((virtual_stylus_binding.kind == MphPrimeInputKind::None &&
          binding_name_lower(options.virtual_stylus.binding) != "none" &&
          binding_name_lower(options.virtual_stylus.binding) != "unbound") ||
         (virtual_stylus_tap_binding.kind == MphPrimeInputKind::None &&
          binding_name_lower(options.virtual_stylus.tap_binding) != "none" &&
          binding_name_lower(options.virtual_stylus.tap_binding) != "unbound") ||
         !virtual_stylus_hold_recognized ||
         !virtual_stylus_tap_recognized)) {
        std::fprintf(stderr,
            "[sdl] invalid Virtual Stylus binding "
            "(key=%s tap=%s pad_hold=%s pad_tap=%s)\n",
            options.virtual_stylus.binding.c_str(),
            options.virtual_stylus.tap_binding.c_str(),
            options.virtual_stylus.pad_hold_binding.c_str(),
            options.virtual_stylus.pad_tap_binding.c_str());
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    if (virtual_stylus_available) {
        std::fprintf(stderr,
            "[sdl] Virtual Stylus: hold %s or %s; tap %s/%s or mouse left; "
            "sensitivity=%u%% pad=%u%%\n",
            options.virtual_stylus.binding.c_str(),
            options.virtual_stylus.pad_hold_binding.c_str(),
            options.virtual_stylus.tap_binding.c_str(),
            options.virtual_stylus.pad_tap_binding.c_str(),
            static_cast<unsigned>(options.virtual_stylus.sensitivity),
            static_cast<unsigned>(options.virtual_stylus.pad_sensitivity));
    }

    SDL_GameController* controller = open_first_controller();
    SDL_JoystickID controller_id = controller
        ? sdl_controller_id(controller)
        : -1;
    uint16_t keyboard_pressed = 0;
    uint16_t controller_pressed = 0;
    uint16_t mouse_pressed = 0;
    uint16_t mph_prime_pressed = 0;
    // Left analog stick mapped to the D-pad (movement in MPH, menus
    // everywhere), kept separate from button-event state so a wobbling
    // stick never fights explicit D-pad presses.
    uint16_t stick_pressed = 0;
    // Mouse buttons held, for a title plugin (NDS_MOUSE_*).
    uint8_t plugin_mouse_buttons = 0;
    // Every action and what does it: the title plugin's first, then the
    // runner's, then the DS buttons.
    NdsInputActions actions;
    actions.set_key_names(
        [](int code) -> std::string {
            const char* name = SDL_GetScancodeName(static_cast<SDL_Scancode>(code));
            return name ? name : "";
        },
        [](const std::string& name) {
            return static_cast<int>(SDL_GetScancodeFromName(name.c_str()));
        });
    for (int i = 0; i < nds_title_plugin_action_count(); ++i) {
        const NdsTitleAction* a = nds_title_plugin_action(i);
        actions.add({NdsInputAction::Plugin, i, std::string("plugin.") + a->key,
                     a->section, a->label, {}, {}}, a->binding ? a->binding : "");
    }
    {
        auto host = [&](NdsHostAction action, const char* id, const char* label,
                        const char* binding) {
            actions.add({NdsInputAction::Host, static_cast<int>(action), id, "System",
                         label, {}, {}}, binding);
        };
        host(NdsHostAction::Menu, "menu", "This menu (also Esc)", "||back|");
        host(NdsHostAction::PointerClick, "pointer_click", "Pad pointer: click",
             "||a|righttrigger");
        host(NdsHostAction::PointerToggle, "pointer", "Pad pointer: show / hide",
             "||rightstick|");
        host(NdsHostAction::Blow, "blow", "Blow into the microphone (hold)", "M|||");
        host(NdsHostAction::Lid, "lid", "Close the lid (hold)", "End|||");
        host(NdsHostAction::Screenshot, "screenshot", "Screenshot", "Insert|||");
        host(NdsHostAction::Turbo, "turbo", "Fast forward (hold)",
             options.tab_turbo ? "Tab|||" : "");
        for (size_t row = 0; row < kNdsButtonNames.size(); ++row) {
            NdsInputAction a;
            a.kind = NdsInputAction::DsButton;
            while (!(kNdsButtonMasks[row] >> a.index & 1u)) ++a.index;
            a.id = binding_name_lower(kNdsButtonNames[row]);
            a.section = "DS buttons";
            a.label = kNdsButtonNames[row];
            // The pad's View button opens the menu: Select goes to a stick.
            const int pad = row == 11 ? 8 : kNdsDefaultPad[row];
            actions.add(a, std::string(SDL_GetScancodeName(
                               static_cast<SDL_Scancode>(kNdsDefaultKeys[row]))) +
                               "||" + nds_pad_code_name(pad) + "|");
        }
        auto apply = [&](const auto& bindings, bool as_default) {
            for (const auto& [id, text] : bindings) {
                const int at = actions.find(id);
                if (text.empty()) continue;  // back to the default
                if (at < 0 || !actions.parse(at, text, as_default))
                    std::fprintf(stderr, "[sdl] ignored binding %s = %s\n",
                                 id.c_str(), text.c_str());
            }
        };
        apply(options.control_defaults, true);
        apply(options.control_bindings, false);
        // A launcher's own table (--keyboard-bindings, --gamepad-bindings).
        for (size_t row = 0; row < kNdsButtonNames.size(); ++row) {
            const int at = actions.find(binding_name_lower(kNdsButtonNames[row]));
            if (options.keyboard_bindings != kNdsDefaultKeys) {
                actions.bind(at, 1, 0);
                actions.bind(at, 0, options.keyboard_bindings[row]);
            }
            if (options.custom_gamepad_bindings) {
                actions.bind(at, 3, 0);
                actions.bind(at, 2, options.gamepad_bindings[row]);
            }
        }
    }
    bool pad_in_use = false;       // the last input came from the pad
    bool lid_held = false, blow_held = false, pointer_toggle_held = false;
    bool pointer_flip = false;     // the player turned the pointer on or off
    int pointer_wanted = 0;
    uint64_t pointer_called = 0;   // when the right stick last asked for it
    std::array<bool, NdsInputActions::kPadCodes> pad_axis_held{};
    uint64_t pointer_ticks = 0;
    auto publish_keys = [&]() {
        uint16_t pressed = static_cast<uint16_t>(
            keyboard_pressed | controller_pressed | mouse_pressed |
            mph_prime_pressed | stick_pressed);
        const uint16_t screen_dpad = pressed;
        // In a book layout the D-pad turns with the console: every source
        // (keys, pad D-pad, stick) means a direction on the turned screen.
        if (presentation.book)
            pressed = nds_book_turn_dpad(presentation.book_left_handed,
                                         pressed);
        nds_set_key_mask(static_cast<uint16_t>(0x0FFFu & ~pressed));
        nds_set_screen_dpad(screen_dpad);
    };
    publish_keys();
    nds_set_touch(0, 0, false);
    bool running = true;
    RuntimeMenuState runtime_menu_state{&options, &running};
    // Indexed by NdsScreenLayout.
    static const char* const runtime_layout_choices[] = {
        "Stacked", "Separate windows", "Picture in picture", "Book",
        "Book (left-handed)"};
    static const char* const runtime_texture_filter_choices[] = {
        "Original", "Smooth"};
    static const char* const runtime_off_on_choices[] = {"Off", "On"};
    static const char* const runtime_pad_symbols_choices[] = {
        "Automatic", "Xbox", "PlayStation", "Nintendo"};
    static const char* const runtime_texture_sampling_choices[] = {
        "Nearest", "Filtered"};
    static const char* const runtime_resolution_choices[] = {
        "1x (DS)", "2x", "3x", "4x", "5x", "6x", "8x", "10x", "12x"};
    static const int runtime_resolution_values[] = {1, 2, 3, 4, 5, 6, 8, 10, 12};
    // -1: off, 0: only when closing, else minutes.
    static const char* const runtime_autosave_choices[] = {
        "Off", "When closing", "Every 2 minutes", "Every 5 minutes", "Every 10 minutes",
        "Every 15 minutes"};
    static const int runtime_autosave_values[] = {-1, 0, 2, 5, 10, 15};
    static const RecompRuntimeUiItem runtime_own_items[] = {
        {kRuntimeScreenLayoutKey, "Display", "Screen layout",
         "Book turns screens for sideways play.",
         RECOMP_RUNTIME_UI_CHOICE, 0, 4, 1, runtime_layout_choices, 5,
         nullptr},
        {kRuntimeTextureFilterKey, "Display", "Textures",
         "Original keeps the DS texels sharp; Smooth filters them (xBR).",
         RECOMP_RUNTIME_UI_CHOICE, 0, 1, 1, runtime_texture_filter_choices, 2,
         nullptr},
        {kRuntimeTexturePackKey, "Display", "Texture pack",
         "Replacement textures from the texture pack folder.",
         RECOMP_RUNTIME_UI_CHOICE, 0, 1, 1, runtime_off_on_choices, 2,
         nullptr},
        {kRuntimeTextureSamplingKey, "Display", "Texture sampling",
         "Nearest is the DS's own; Filtered is smoother.",
         RECOMP_RUNTIME_UI_CHOICE, 0, 1, 1, runtime_texture_sampling_choices,
         2, nullptr},
#if !defined(NDS_PLATFORM_EXTENSION)
        {kRuntimeMouseSensitivityKey, "Input", "Mouse sensitivity",
         "Relative-mouse stylus and aim speed.",
         RECOMP_RUNTIME_UI_INT, 10, 400, 1, nullptr, 0, nullptr},
#endif
        {kRuntimePadSymbolsKey, "Input", "Button symbols",
         "Automatic follows the controller in hand.",
         RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, runtime_pad_symbols_choices, 4,
         nullptr},
        {kRuntimeScreenGapKey, "Display", "Gap between screens",
         "Black space for the hinge.",
         RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeScreenGapSizeKey, "Display", "Gap size",
         "Lines, 1 to 192. The console's: 88.",
         RECOMP_RUNTIME_UI_INT, nds_screen_gap_size(0), nds_screen_gap_size(1000), 1, nullptr, 0, nullptr},
        {kRuntimeFullscreenKey, "Display", "Fullscreen",
         "Alt+Enter switches it too.",
         RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeResolutionKey, "Display", "3D resolution",
         "Times the DS's own. Higher is sharper and slower.",
         RECOMP_RUNTIME_UI_CHOICE, 1, 12, 1, runtime_resolution_choices, 9,
         runtime_resolution_values},
        {kRuntimeVolumeKey, "Sound", "Volume", "",
         RECOMP_RUNTIME_UI_INT, 0, 100, 5, nullptr, 0, nullptr},
        {kRuntimeAutosaveKey, "Game", "Autosave",
         "While playing, in new places and when closing. Load state > Autosave goes back.",
         RECOMP_RUNTIME_UI_CHOICE, -1, 15, 1, runtime_autosave_choices, 6,
         runtime_autosave_values},
        {kRuntimeResumeKey, "System", "Resume game",
         "Close settings and return to the game.",
         RECOMP_RUNTIME_UI_ACTION, 0, 0, 0, nullptr, 0, nullptr},
        {kRuntimeQuitKey, "System", "Quit",
         "Close the game.",
         RECOMP_RUNTIME_UI_ACTION, 0, 0, 0, nullptr, 0, nullptr},
    };
    // The title plugin's options join them.
    std::vector<RecompRuntimeUiItem> runtime_menu_items(
        std::begin(runtime_own_items), std::end(runtime_own_items));
    std::vector<std::string> runtime_plugin_keys(
        static_cast<size_t>(nds_title_plugin_option_count()));
    for (int i = 0; i < nds_title_plugin_option_count(); ++i) {
        const NdsTitleOption* o = nds_title_plugin_option(i);
        runtime_plugin_keys[i] = std::string(kRuntimePluginPrefix) + o->key;
        runtime_menu_items.push_back(
            {runtime_plugin_keys[i].c_str(), o->section, o->label,
             o->description, RECOMP_RUNTIME_UI_CHOICE, 0, o->count - 1, 1,
             o->choices, static_cast<size_t>(o->count), nullptr});
    }
    RecompRuntimeUiConfig runtime_menu_config{};
#if defined(NDS_PLATFORM_EXTENSION)
    runtime_menu_config.title = "Settings";
#else
    runtime_menu_config.title = options.game_title.empty()
        ? "Nintendo DS" : options.game_title.c_str();
#endif
    runtime_menu_config.subtitle = "Runtime Settings";
    runtime_menu_config.items = runtime_menu_items.data();
    runtime_menu_config.item_count = runtime_menu_items.size();
    runtime_menu_config.callbacks.context = &runtime_menu_state;
    runtime_menu_config.callbacks.get_value = runtime_menu_get_value;
    runtime_menu_config.callbacks.set_value = runtime_menu_set_value;
    runtime_menu_config.callbacks.run_action = runtime_menu_run_action;
    runtime_menu_config.callbacks.is_enabled = runtime_menu_is_enabled;
    runtime_menu_config.callbacks.save = runtime_menu_save;
    runtime_menu_config.theme = "nds";
    runtime_menu_config.accept_label = "A / Enter";
    runtime_menu_config.back_label = "B / Backspace";
    RecompRuntimeUi* runtime_ui =
        recomp_runtime_ui_create(&runtime_menu_config);
    if (!runtime_ui) {
        std::fprintf(stderr, "[sdl] runtime menu unavailable\n");
    }
    bool compute_failed = false;
    bool mouse_down = false;
    bool touch_release_pending = false;
    uint32_t touch_frames_held = 0;
    int64_t relative_delta_x = 0;
    int64_t relative_delta_y = 0;
    uint64_t relative_direct_writes = 0;
    uint64_t mph_prime_key_downs = 0;
    uint64_t mph_prime_mouse_downs = 0;
    NdsRelativeMouseTouch relative_mouse;
    std::array<bool, static_cast<size_t>(MphPrimeAction::Count)>
        mph_prime_held{};
    MphTouchSequence mph_touch_sequence{};
    float mph_virtual_x = 128.0f;
    float mph_virtual_y = 96.0f;
    // ── Gamepad dual-stick state ──────────────────────────────────────────
    // Right stick + triggers drive Prime Controls camera aim and fire,
    // engaging while used and idling back out so the touchscreen and menus
    // keep working when the sticks rest.
    bool mph_prime_pad_engaged = false;
    bool virtual_stylus_pointer_held = false;
    bool virtual_stylus_pad_held = false;
    bool virtual_stylus_tap_held = false;
    bool virtual_stylus_capture_owned = false;
    float virtual_stylus_pad_rem_x = 0.0f;
    float virtual_stylus_pad_rem_y = 0.0f;
    bool virtual_stylus_pad_trigger_left_held = false;
    bool virtual_stylus_pad_trigger_right_held = false;
    int mph_pad_idle_frames = 0;
    float mph_pad_aim_rem_x = 0.0f;
    float mph_pad_aim_rem_y = 0.0f;
    int32_t mph_pad_frame_x = 0;
    int32_t mph_pad_frame_y = 0;
    bool mph_pad_trigger_left_held = false;
    bool mph_pad_trigger_right_held = false;
    uint64_t mph_pad_aim_writes = 0;
    bool runtime_stick_held = false;
    RecompRuntimeUiInput runtime_stick_input =
        RECOMP_RUNTIME_UI_INPUT_DOWN;
    uint32_t runtime_stick_frames = 0;
    auto mph_prime_active = [&]() {
        return mph_prime_controls_available &&
               (relative_mouse.captured() || mph_prime_pad_engaged);
    };
    auto virtual_stylus_active = [&]() {
        return virtual_stylus_available &&
               (virtual_stylus_pointer_held || virtual_stylus_pad_held);
    };
    auto update_mph_prime_pressed = [&]() {
        uint16_t mask = 0;
        const bool virtual_stylus =
            mph_prime_held[static_cast<size_t>(
                MphPrimeAction::VirtualStylus)];
        for (size_t i = 0; i < mph_prime_held.size(); ++i) {
            if (!mph_prime_held[i]) continue;
            const auto action = static_cast<MphPrimeAction>(i);
            if (virtual_stylus &&
                (action == MphPrimeAction::Shoot ||
                 action == MphPrimeAction::ScanShoot)) {
                continue;
            }
            mask |= mph_prime_hold_mask(action);
        }
        mph_prime_pressed = mask;
        publish_keys();
    };
    auto clear_mph_prime_controls = [&]() {
        mph_prime_held.fill(false);
        mph_prime_pressed = 0;
        mph_touch_sequence = {};
    };
    auto is_presentation_window = [&](uint32_t window_id) {
        return window_id == presentation.window_ids[0] ||
               window_id == presentation.window_ids[1];
    };
    auto presentation_window_focus_index = [&](uint32_t window_id) {
        if (window_id == presentation.window_ids[0]) return 0;
        if (presentation.separate &&
            window_id == presentation.window_ids[1]) {
            return 1;
        }
        return -1;
    };
    auto set_mph_prime_action = [&](MphPrimeAction action, bool down,
                                    bool repeat) {
        const size_t index = static_cast<size_t>(action);
        const uint16_t mask = mph_prime_hold_mask(action);
        if (mask != 0 ||
            action == MphPrimeAction::VirtualStylus) {
            mph_prime_held[index] = down;
            update_mph_prime_pressed();
            return true;
        }
        if (down && !repeat)
            start_mph_touch_action(action, mph_touch_sequence);
        return true;
    };
    auto process_mph_prime_key = [&](SDL_Scancode key, bool down,
                                     bool repeat) {
        if (!mph_prime_controls_available) return false;
        bool consumed = false;
        for (size_t i = 0; i < mph_prime_bindings.bindings.size(); ++i) {
            if (!binding_matches_key(mph_prime_bindings.bindings[i], key))
                continue;
            consumed = true;
            set_mph_prime_action(static_cast<MphPrimeAction>(i), down,
                                 repeat);
        }
        if (consumed && down && !repeat)
            ++mph_prime_key_downs;
        return consumed;
    };
    // Pad buttons bound to Prime actions are consumed here (never also sent
    // as raw DS buttons). Unlike the keyboard path this gates on
    // availability, not on active capture: pressing a bound button is
    // itself the pad's engage gesture.
    auto process_mph_prime_pad = [&](MphPadInputKind kind,
                                     SDL_GameControllerButton button,
                                     bool down) {
        if (!mph_prime_controls_available) return false;
        bool consumed = false;
        for (size_t i = 0; i < mph_pad_bindings.bindings.size(); ++i) {
            const MphPadBinding& binding = mph_pad_bindings.bindings[i];
            if (binding.kind != kind) continue;
            if (kind == MphPadInputKind::Button &&
                binding.button != button) {
                continue;
            }
            consumed = true;
            if (down) {
                mph_prime_pad_engaged = true;
                mph_pad_idle_frames = 0;
            }
            set_mph_prime_action(static_cast<MphPrimeAction>(i), down,
                                 false);
        }
        return consumed;
    };
    auto process_mph_prime_mouse = [&](uint8_t button, bool down,
                                       bool repeat) {
        if (!mph_prime_active()) return false;
        bool consumed = false;
        for (size_t i = 0; i < mph_prime_bindings.bindings.size(); ++i) {
            if (!binding_matches_mouse(mph_prime_bindings.bindings[i],
                                       button)) {
                continue;
            }
            consumed = true;
            set_mph_prime_action(static_cast<MphPrimeAction>(i), down,
                                 repeat);
        }
        if (consumed && down && !repeat)
            ++mph_prime_mouse_downs;
        return consumed;
    };
    auto release_virtual_stylus_capture = [&]() {
        if (!virtual_stylus_capture_owned) return;
        if (!relative_mouse.captured()) {
            sdl_set_relative_mouse_mode(presentation.windows[0], false);
            SDL_CaptureMouse(SDL_FALSE);
        }
        virtual_stylus_capture_owned = false;
    };
    auto clear_virtual_stylus = [&]() {
        virtual_stylus_pointer_held = false;
        virtual_stylus_pad_held = false;
        virtual_stylus_tap_held = false;
        virtual_stylus_pad_rem_x = 0.0f;
        virtual_stylus_pad_rem_y = 0.0f;
        nds_set_touch(0, 0, false);
        release_virtual_stylus_capture();
    };
    auto capture_virtual_stylus_mouse = [&]() {
        if (!virtual_stylus_available || virtual_stylus_capture_owned ||
            relative_mouse.captured()) {
            return;
        }
        if (!sdl_set_relative_mouse_mode(presentation.windows[0], true)) {
            std::fprintf(stderr,
                         "[sdl] Virtual Stylus capture failed: %s\n",
                         SDL_GetError());
            return;
        }
        SDL_CaptureMouse(SDL_TRUE);
        SDL_GetRelativeMouseState(nullptr, nullptr);
        virtual_stylus_capture_owned = true;
    };
    auto set_virtual_stylus_pointer_hold = [&](bool down) {
        if (!virtual_stylus_available) return false;
        virtual_stylus_pointer_held = down;
        if (down)
            capture_virtual_stylus_mouse();
        else if (!virtual_stylus_pad_held) {
            virtual_stylus_tap_held = false;
            release_virtual_stylus_capture();
            nds_set_touch(0, 0, false);
        }
        return true;
    };
    auto set_virtual_stylus_pad_hold = [&](bool down) {
        if (!virtual_stylus_available) return false;
        virtual_stylus_pad_held = down;
        if (!down && !virtual_stylus_pointer_held) {
            virtual_stylus_tap_held = false;
            nds_set_touch(0, 0, false);
        }
        return true;
    };
    auto process_virtual_stylus_key = [&](SDL_Scancode key, bool down) {
        if (binding_matches_key(virtual_stylus_binding, key))
            return set_virtual_stylus_pointer_hold(down);
        if (binding_matches_key(virtual_stylus_tap_binding, key)) {
            if (down) {
                if (!virtual_stylus_active()) return true;
                virtual_stylus_tap_held = true;
            } else {
                virtual_stylus_tap_held = false;
            }
            return true;
        }
        return false;
    };
    auto process_virtual_stylus_mouse_hold = [&](uint8_t button, bool down) {
        return binding_matches_mouse(virtual_stylus_binding, button) &&
               set_virtual_stylus_pointer_hold(down);
    };
    auto process_virtual_stylus_mouse_tap = [&](uint8_t button, bool down) {
        if (!binding_matches_mouse(virtual_stylus_tap_binding, button))
            return false;
        if (down) {
            if (!virtual_stylus_active()) return true;
            virtual_stylus_tap_held = true;
        } else {
            virtual_stylus_tap_held = false;
        }
        return true;
    };
    auto process_virtual_stylus_pad = [&](MphPadInputKind kind,
                                          SDL_GameControllerButton button,
                                          bool down) {
        if (pad_binding_matches(virtual_stylus_pad_hold, kind, button))
            return set_virtual_stylus_pad_hold(down);
        if (virtual_stylus_active() &&
            pad_binding_matches(virtual_stylus_pad_tap, kind, button)) {
            virtual_stylus_tap_held = down;
            return true;
        }
        return false;
    };
    auto release_relative_mouse = [&]() {
        if (relative_mouse.captured()) {
            sdl_set_relative_mouse_mode(presentation.windows[0], false);
            SDL_CaptureMouse(SDL_FALSE);
            relative_mouse.release();
            nds_set_touch(0, 0, false);
            std::fprintf(stderr, "[sdl] relative mouse released\n");
        }
        if (mouse_pressed != 0) {
            mouse_pressed = 0;
            publish_keys();
        }
        clear_mph_prime_controls();
        clear_virtual_stylus();
        publish_keys();
        relative_delta_x = 0;
        relative_delta_y = 0;
    };
    auto capture_relative_mouse = [&]() {
        if (!options.relative_mouse_touch || relative_mouse.captured())
            return;
        if (!sdl_set_relative_mouse_mode(presentation.windows[0], true)) {
            std::fprintf(stderr,
                         "[sdl] relative mouse capture failed: %s\n",
                         SDL_GetError());
            return;
        }
        SDL_CaptureMouse(SDL_TRUE);
        SDL_GetRelativeMouseState(nullptr, nullptr);
        relative_mouse.capture(options.relative_mouse_sensitivity,
                               options.relative_mouse_invert_y);
        if (mph_prime_controls_available && keyboard_pressed != 0) {
            keyboard_pressed = 0;
            publish_keys();
        }
        nds_set_touch(relative_mouse.x(), relative_mouse.y(), true);
        std::fprintf(stderr, "[sdl] relative mouse captured\n");
    };
    uint64_t shown_frames = 0;
    uint64_t synthetic_presents = 0;
    FrameBlendCache blend_cache{};
    uint64_t fps_frames = 0;
    uint64_t fps_start = SDL_GetPerformanceCounter();
    const uint64_t frequency = SDL_GetPerformanceFrequency();
    uint64_t savestate_notice_until = 0;
    // Host cadence wherever no audio queue paces the loop: paused re-presents
    // and sessions without an audio device. One DS frame is
    // kSystemCyclesPerFrame cycles of the system clock, kept as an exact ratio.
    RetroFramePacer host_pacer{};
    if (!retro_frame_pacer_init_ratio(&host_pacer, frequency,
            static_cast<uint32_t>(kSystemCyclesPerFrame), kSystemClockHz))
        std::fprintf(stderr, "[sdl] host frame pacer unavailable at %llu Hz\n",
                     static_cast<unsigned long long>(frequency));
    auto wait_host_frame = [&] {
        const uint64_t deadline =
            retro_frame_pacer_deadline(&host_pacer, SDL_GetPerformanceCounter());
        for (uint64_t now = SDL_GetPerformanceCounter(); now < deadline;
             now = SDL_GetPerformanceCounter()) {
            const uint64_t ms = (deadline - now) * 1000u / frequency;
            SDL_Delay(static_cast<uint32_t>(ms > 1u ? ms - 1u : 1u));
        }
    };
    const uint64_t soak_frames = environment_u64("NDS_FRONTEND_MAX_FRAMES");
    const bool print_stats = std::getenv("NDS_FRONTEND_STATS") != nullptr;
    const bool require_audio =
        std::getenv("NDS_FRONTEND_REQUIRE_AUDIO") != nullptr;
    const bool selftest_menu =
        std::getenv("NDS_FRONTEND_SELFTEST_MENU") != nullptr;
    const bool selftest_relative_mouse =
        std::getenv("NDS_FRONTEND_SELFTEST_RELATIVE_MOUSE") != nullptr;
    const uint64_t relative_mouse_selftest_start_vblank =
        environment_u64("NDS_FRONTEND_SELFTEST_RELATIVE_MOUSE_VBLANK");
    bool audio_started = false;
    uint32_t audio_start_threshold = kAudioStartFrames;
    bool audio_queue_error = false;
    uint64_t audio_presentation_epoch = nds_spu_presentation_epoch();
    bool turbo_pressed = false;
    bool turbo_active = false;
    bool focus_release_pending = false;
    bool presentation_window_focused[2] = {
        (SDL_GetWindowFlags(presentation.windows[0]) &
         SDL_WINDOW_INPUT_FOCUS) != 0,
        presentation.separate &&
            (SDL_GetWindowFlags(presentation.windows[1]) &
             SDL_WINDOW_INPUT_FOCUS) != 0,
    };
    auto any_presentation_window_focused = [&]() {
        return presentation_window_focused[0] ||
               (presentation.separate && presentation_window_focused[1]);
    };
    auto clear_tab_turbo = [&]() {
        if (options.tab_turbo) turbo_pressed = false;
    };
    {
        const char* base = SDL_GetBasePath();
        const std::string fonts = std::string(base ? base : "") + "fonts/";
#if !defined(NDS_HAVE_SDL3)
        SDL_free(const_cast<char*>(base));
#endif
        g_host_menu = std::make_unique<HostMenu>();
        if (!g_host_menu->init(&runtime_menu_config, fonts + "LatoLatin-Regular.ttf",
                               fonts + "LatoLatin-Bold.ttf") &&
            !g_host_menu->init(&runtime_menu_config, "C:\\Windows\\Fonts\\segoeui.ttf",
                               "C:\\Windows\\Fonts\\segoeuib.ttf")) {
            g_host_menu.reset();
            std::fprintf(stderr, "[sdl] no menu font; using the built-in menu\n");
        } else {
            g_host_menu->enable_states(!options.savestate_directory.empty());
            g_host_menu->enable_chapters(nds_title_plugin_has_chapters());
        }
    }
    // The window menu where it can be drawn, else the shared one.
    auto host_menu_open = [&]() { return g_host_menu && g_host_menu->is_open(); };
    auto runtime_menu_open = [&]() {
        return host_menu_open() ||
               (runtime_ui && recomp_runtime_ui_is_open(runtime_ui));
    };
    auto runtime_menu_input = [&](RecompRuntimeUiInput input, bool pressed,
                                  bool repeat) {
        if (host_menu_open() || (host_menu_usable(presentation) &&
                                 !recomp_runtime_ui_is_open(runtime_ui)))
            return g_host_menu->input(input, pressed, repeat);
        return runtime_ui && recomp_runtime_ui_handle_input(
                                 runtime_ui, input, pressed, repeat) != 0;
    };
    // Which pad is in hand, for what the hints call its buttons.
    auto pad_style = [&]() {
        if (options.pad_symbols)
            return static_cast<NdsPadStyle>(options.pad_symbols - 1);
        if (!controller) return NdsPadStyle::Xbox;
#if defined(NDS_HAVE_SDL3)
        switch (SDL_GetGamepadType(controller)) {
        case SDL_GAMEPAD_TYPE_PS3:
        case SDL_GAMEPAD_TYPE_PS4:
        case SDL_GAMEPAD_TYPE_PS5: return NdsPadStyle::PlayStation;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: return NdsPadStyle::Nintendo;
        default: return NdsPadStyle::Xbox;
        }
#else
        switch (SDL_GameControllerGetType(controller)) {
        case SDL_CONTROLLER_TYPE_PS3:
        case SDL_CONTROLLER_TYPE_PS4:
        case SDL_CONTROLLER_TYPE_PS5: return NdsPadStyle::PlayStation;
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return NdsPadStyle::Nintendo;
        default: return NdsPadStyle::Xbox;
        }
#endif
    };
    // `symbol`: a pad's button as its picture (pad_symbols.h), for the menu.
    auto binding_label = [&](const NdsInputAction& a, int column,
                             bool symbol = false) -> std::string {
        const int code = a.bind[column];
        if (!code) return {};
        if (column >= NdsInputActions::kKeyColumns)
            return symbol ? nds_pad_symbol_text(code, pad_style())
                          : nds_pad_code_label(code, pad_style());
        const char* name = SDL_GetScancodeName(static_cast<SDL_Scancode>(code));
        return name && *name ? name : "Key " + std::to_string(code);
    };
    auto refresh_action_labels = [&]() {
        std::vector<std::string> labels(
            static_cast<size_t>(nds_title_plugin_action_count()));
        for (const NdsInputAction& a : actions.all()) {
            int first = pad_in_use ? 2 : 0;
            if (a.kind != NdsInputAction::Plugin) {
                if (!a.bind[first] && !a.bind[first + 1]) first = 0;
                nds_title_plugin_set_control_label(
                    a.id, binding_label(a, a.bind[first] ? first : first + 1), first == 2);
                continue;
            }
            labels[a.index] = binding_label(a, a.bind[first] ? first : first + 1);
        }
        nds_title_plugin_set_action_labels(std::move(labels), pad_in_use);
        nds_title_plugin_set_pad_style(pad_style());
    };
    NdsPadStyle shown_pad_style = pad_style();
    auto refresh_bindings = [&]() {
        shown_pad_style = pad_style();
        refresh_action_labels();
        if (!g_host_menu) return;
        g_host_menu->set_pad_style(shown_pad_style);
        std::vector<HostMenuBinding> lines;
        for (const NdsInputAction& a : actions.all()) {
            HostMenuBinding line{a.section, a.label, {}};
            for (int c = 0; c < NdsInputActions::kColumns; ++c)
                line.cells[c] = binding_label(a, c, true);
            lines.push_back(std::move(line));
        }
        g_host_menu->set_bindings(std::move(lines));
    };
    refresh_bindings();
    auto set_pad_in_use = [&](bool pad) {
        if (pad == pad_in_use) return;
        pad_in_use = pad;
        refresh_action_labels();
#if defined(NDS_HAVE_SDL3)
        if (pad) SDL_HideCursor();
        else SDL_ShowCursor();
#else
        SDL_ShowCursor(pad ? SDL_DISABLE : SDL_ENABLE);
#endif
    };
    bool screenshot_held = false, screenshot_wanted = false;
    // What is held, to everything that acts on it.
    auto sync_actions = [&]() {
        keyboard_pressed = mph_prime_active() ? 0 : actions.ds_keys(false);
        controller_pressed = actions.ds_keys(true);
        nds_title_plugin_latch_actions(actions.plugin_held());
        const bool lid = actions.host_held(NdsHostAction::Lid);
        if (lid != lid_held) nds_set_lid_closed(lid);
        lid_held = lid;
        const bool blow = actions.host_held(NdsHostAction::Blow);
        if (blow != blow_held) nds_mic_set_blow(blow);
        blow_held = blow;
        turbo_pressed = actions.host_held(NdsHostAction::Turbo);
        const bool screenshot = actions.host_held(NdsHostAction::Screenshot);
        if (screenshot && !screenshot_held) screenshot_wanted = true;
        screenshot_held = screenshot;
        const bool toggle = actions.host_held(NdsHostAction::PointerToggle);
        if (toggle && !pointer_toggle_held) pointer_flip = !pointer_flip;
        pointer_toggle_held = toggle;
        publish_keys();
    };
    // The cell the Controls page waits for. False: not for this device.
    uint64_t capture_until = 0;
    unsigned capture_row = 0;
    int capture_column = 0;
    auto end_capture = [&]() {
        if (g_host_menu) g_host_menu->set_capturing(false);
        capture_until = 0;
    };
    auto save_binding = [&](int action) {
        runtime_menu_state.unsaved.emplace_back(
            "bind." + actions.all()[action].id,
            actions.is_default(action) ? "" : actions.format(action));
    };
    auto capture_input = [&](int code, bool pad) {
        if (!g_host_menu || !g_host_menu->capturing() || !code ||
            pad != (capture_column >= NdsInputActions::kKeyColumns))
            return false;
        const int lost = actions.bind(static_cast<int>(capture_row), capture_column, code);
        save_binding(static_cast<int>(capture_row));
        if (lost >= 0) {
            save_binding(lost);
            g_host_menu->set_toast("Taken from: " + actions.all()[lost].label);
            savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 4u;
        }
        runtime_menu_save(&runtime_menu_state);
        end_capture();
        refresh_bindings();
        return true;
    };
    auto clear_gameplay_input_for_runtime_menu = [&]() {
        release_relative_mouse();
        actions.release_keys();
        actions.release_pad();
        pad_axis_held.fill(false);
        sync_actions();
        stick_pressed = 0;
        mouse_pressed = 0;
        mph_prime_pressed = 0;
        mph_prime_pad_engaged = false;
        mph_pad_trigger_left_held = false;
        mph_pad_trigger_right_held = false;
        virtual_stylus_pad_trigger_left_held = false;
        virtual_stylus_pad_trigger_right_held = false;
        turbo_pressed = false;
        clear_mph_prime_controls();
        clear_virtual_stylus();
        nds_set_touch(0, 0, false);
        publish_keys();
    };
    // The layout the open presentation was built for; the runtime menu edits
    // options.screen_layout, and a failed rebuild restores it from here.
    NdsScreenLayout presented_layout = options.screen_layout;
    auto apply_screen_layout = [&]() {
        if (options.screen_layout == presented_layout) return;
        if (presentation.gl_top) {
            // The direct OpenGL top screen owns window 0's GL context, which
            // the compute renderer keeps using; it is never torn down live.
            std::fprintf(stderr,
                         "[sdl] screen layout %s applies at the next launch\n",
                         nds_screen_layout_name(options.screen_layout));
            return;
        }
        release_relative_mouse();
        mouse_down = false;
        touch_release_pending = false;
        nds_set_touch(0, 0, false);
        FrontendPresentation rebuilt{};
        if (!create_presentation(options, rebuilt, false)) {
            std::fprintf(stderr, "[sdl] screen layout %s failed: %s\n",
                         nds_screen_layout_name(options.screen_layout),
                         SDL_GetError());
            options.screen_layout = presented_layout;
            return;
        }
        destroy_presentation(presentation);
        presentation = rebuilt;
        presented_layout = options.screen_layout;
        refresh_layout_geometry();
        std::fprintf(stderr, "[sdl] layout=%s\n",
                     nds_screen_layout_name(options.screen_layout));
    };
    // What the savestate pages show, read from the slots' files.
    NdsChapterReplay replay(options.savestate_directory);
    auto refresh_state_slots = [&]() {
        if (!g_host_menu || options.savestate_directory.empty()) return;
        std::vector<HostMenuSlot> slots;
        auto add = [&](unsigned slot, const std::string& name, bool target) {
            HostMenuSlot s;
            s.slot = slot;
            s.name = name;
            s.save_target = target;
            const NdsSavestateSlotMetadata meta =
                nds_savestate_slot_metadata(options.savestate_directory, slot);
            s.exists = meta.exists;
            if (s.exists) {
                const NdsSavestateSlotLabel label = nds_savestate_slot_read_label(
                    options.savestate_directory, slot);
                s.title = label.title;
                const std::time_t when =
                    static_cast<std::time_t>(meta.modified_unix_seconds);
                char text[32] = {};
                if (const std::tm* local = std::localtime(&when))
                    std::strftime(text, sizeof(text), "%b %d %H:%M", local);
                s.detail = text;
                if (!label.build_id.empty() &&
                    label.build_id != options.savestate_build_id)
                    s.detail += "  (older version)";
                s.picture = ui::read_picture(
                    nds_savestate_slot_picture_path(options.savestate_directory, slot),
                    &s.picture_w, &s.picture_h);
            }
            slots.push_back(std::move(s));
        };
        add(NDS_SAVESTATE_SLOT_AUTO, "Autosave", false);
        add(NDS_SAVESTATE_SLOT_AUTO_PREVIOUS, "Earlier autosave", false);
        add(NDS_SAVESTATE_SLOT_UNDO, "Before loading", false);
        if (nds_title_plugin_has_chapters()) {
            if (replay.can_return()) {
                add(NDS_SAVESTATE_SLOT_RETURN, "Your place", false);
                slots.back().chapter = slots.back().own_line = true;
            }
            for (unsigned n = 1; n <= NDS_SAVESTATE_CHAPTER_COUNT; ++n) {
                const unsigned slot = NDS_SAVESTATE_SLOT_CHAPTERS + n;
                if (!nds_savestate_slot_metadata(options.savestate_directory, slot).exists)
                    continue;
                add(slot, "Kept", false);
                slots.back().chapter = true;
            }
        }
        for (unsigned slot = 1; slot <= NDS_SAVESTATE_SLOT_COUNT; ++slot)
            add(slot, "Slot " + std::to_string(slot), true);
        g_host_menu->set_slots(std::move(slots));
    };
    auto refresh_achievements = [&]() {
        if (!g_host_menu) return;
        std::vector<HostMenuAchievement> list;
        for (const NdsTitleAchievement& a : nds_title_plugin_achievements()) {
            char when[32] = {};
            const std::time_t at = static_cast<std::time_t>(a.earned_at);
            if (at > 0)
                if (const std::tm* local = std::localtime(&at))
                    std::strftime(when, sizeof(when), "%b %d, %Y", local);
            list.push_back({a.title, a.detail, a.earned != 0, when, a.have, a.need});
        }
        g_host_menu->set_achievements(std::move(list));
    };
#if defined(NDS_RA_CLIENT_NAME)
    // RetroAchievements (docs/retro_achievements.md): for a player's own
    // session, not one opened at a captured scene.
    std::unique_ptr<RetroAchievements> retro;
    unsigned retro_shown = 0;
    if (RaAccount account; !options.retro_achievements_path.empty() &&
                           options.startup_state_path.empty() && !options.rom_path.empty() &&
                           ra_read_account(options.retro_achievements_path, &account)) {
        retro = std::make_unique<RetroAchievements>();
        // Their DS memory: the main memory, and the data TCM at 0x1000000.
        retro->start(account, options.rom_path, [](uint32_t address, uint8_t* out, uint32_t size) {
            const bool tcm = address >= 0x1000000u;
            BusRegion region{};
            if (!bus_get_region(tcm ? "dtcm" : "mainram", &region)) return 0u;
            const uint32_t at = tcm ? address - 0x1000000u : address;
            const uint32_t length = std::min(region.len, tcm ? 0x4000u : 0x400000u);
            if (at >= length) return 0u;
            size = std::min(size, length - at);
            std::memcpy(out, region.ptr + at, size);
            return size;
        });
    }
    auto refresh_retro = [&]() {
        if (!retro || !g_host_menu || retro->revision() == retro_shown) return;
        retro_shown = retro->revision();
        std::vector<HostMenuAchievement> list;
        for (const RaAchievement& a : retro->earned()) {
            char when[32] = {};
            const std::time_t at = static_cast<std::time_t>(a.earned_at);
            if (at > 0)
                if (const std::tm* local = std::localtime(&at))
                    std::strftime(when, sizeof(when), "%b %d, %Y", local);
            list.push_back({a.title, a.detail, true, when, 0, 0});
        }
        g_host_menu->set_account("RetroAchievements", retro->status(), std::move(list));
    };
#endif
    auto finish_runtime_menu_input = [&](bool was_open) {
        if (runtime_menu_state.close_requested) {
            runtime_menu_state.close_requested = false;
            if (runtime_ui) recomp_runtime_ui_close(runtime_ui);
            if (g_host_menu) g_host_menu->close();
        }
        if (runtime_menu_state.fullscreen_changed) {
            runtime_menu_state.fullscreen_changed = false;
            if (!set_window_fullscreen(presentation.windows[0], options.fullscreen))
                std::fprintf(stderr, "[sdl] fullscreen failed: %s\n", SDL_GetError());
        }
        if (runtime_menu_state.volume_changed) {
            runtime_menu_state.volume_changed = false;
            set_audio_volume(audio, audio_queue, options.volume);
        }
        if (runtime_menu_state.resolution_changed) {
            runtime_menu_state.resolution_changed = false;
            if (!nds_gpu3d_change_internal_scale(options.internal_resolution)) {
                std::fprintf(stderr, "[sdl] 3D resolution %ux failed\n",
                             static_cast<unsigned>(options.internal_resolution));
                options.internal_resolution = nds_gpu3d_internal_scale();
            }
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            nds_gpu2d_set_hd_capture(nds_gpu3d_compute_output_texture_hires() != 0u);
#endif
        }
        if (runtime_menu_state.textures_changed) {
            runtime_menu_state.textures_changed = false;
            // A fresh 3D renderer builds a new texture cache with the new
            // filter, factor and pack (a short hitch).
            nds_frontend_apply_texture_options(options);
            if (!nds_gpu3d_rebuild_renderer())
                std::fprintf(stderr, "[sdl] texture change failed\n");
        }
        if (runtime_menu_state.layout_changed) {
            runtime_menu_state.layout_changed = false;
            apply_screen_layout();
        }
        if (!was_open && runtime_menu_open()) {
            clear_gameplay_input_for_runtime_menu();
            nds_title_plugin_release_keys();
            if (host_menu_open()) {
                runtime_menu_state.preview_frames = 0;
                // The card picture of a state saved from here.
                g_window_shot.wanted = true;
                refresh_state_slots();
                refresh_achievements();
            }
        }
    };
    uint32_t audio_pace_floor = kAudioQueueFrames;
    uint32_t audio_min_queue = std::numeric_limits<uint32_t>::max();
    uint32_t audio_max_queue = 0;
    uint64_t host_key_presses = 0;
    uint64_t host_touch_presses = 0;
    int last_touch_event_x = -1;
    int last_touch_event_y = -1;
    bool selftest_key_down = false;
    bool selftest_key_up = false;
    bool selftest_touch_down = false;
    bool selftest_touch_up = false;
    bool selftest_event_error = false;
    unsigned relative_mouse_selftest_stage = 0;
    bool relative_mouse_selftest_error = false;
    uint64_t phase_emu_ticks = 0;
    uint64_t phase_present_ticks = 0;
    uint64_t phase_adaptive_ticks = 0;
    uint64_t phase_upload_ticks = 0;
    uint64_t phase_draw_ticks = 0;
    uint64_t phase_swap_ticks = 0;
    uint64_t phase_drain_ticks = 0;
    NdsGpu3dProfile initial_gpu3d_profile{};
    nds_gpu3d_profile(&initial_gpu3d_profile);
    uint64_t last_compute_readback_ns =
        initial_gpu3d_profile.compute_readback_ns;
    g_live_stats = {};
    g_live_stats.active = 1;
    g_live_stats.freq = frequency;
    g_black_band = {};
    g_input_debug = {};
    nds_diagnostics_start_performance_log(options);
    auto publish_input_debug = [&]() {
        g_input_debug.active = 1;
        g_input_debug.mph_prime_controls_available =
            mph_prime_controls_available ? 1 : 0;
        g_input_debug.mph_prime_controls_active =
            mph_prime_active() ? 1 : 0;
        g_input_debug.virtual_stylus_available =
            virtual_stylus_available ? 1 : 0;
        g_input_debug.virtual_stylus_active =
            virtual_stylus_active() ? 1 : 0;
        g_input_debug.virtual_stylus_tap_held =
            virtual_stylus_tap_held ? 1 : 0;
        g_input_debug.relative_mouse_captured =
            relative_mouse.captured() ? 1 : 0;
        g_input_debug.keyboard_pressed = keyboard_pressed;
        g_input_debug.mouse_pressed = mouse_pressed;
        g_input_debug.mph_prime_pressed = mph_prime_pressed;
        g_input_debug.stick_pressed = stick_pressed;
        g_input_debug.pad_engaged = mph_prime_pad_engaged ? 1 : 0;
        g_input_debug.pad_aim_writes = mph_pad_aim_writes;
        g_input_debug.published_key_mask = static_cast<uint16_t>(
            0x0FFFu & ~(keyboard_pressed | controller_pressed |
                        mouse_pressed | mph_prime_pressed |
                        stick_pressed));
        g_input_debug.relative_direct_writes = relative_direct_writes;
        g_input_debug.mph_prime_key_downs = mph_prime_key_downs;
        g_input_debug.mph_prime_mouse_downs = mph_prime_mouse_downs;
        g_input_debug.virtual_stylus_x =
            static_cast<int>(std::lround(mph_virtual_x));
        g_input_debug.virtual_stylus_y =
            static_cast<int>(std::lround(mph_virtual_y));
        g_input_debug.top_window_id = presentation.window_ids[0];
        g_input_debug.bottom_window_id = presentation.window_ids[1];
        g_input_debug.bottom_content_left = bottom_content_left;
        g_input_debug.separate = presentation.separate ? 1 : 0;
        g_input_debug.pip = presentation.pip ? 1 : 0;
        g_input_debug.bottom_touch = bottom_touch_rect;
        g_input_debug.bottom_canvas_width = presentation.canvases[1].width;
        g_input_debug.bottom_canvas_height = presentation.canvases[1].height;
        g_input_debug.bottom_canvas_integer =
            presentation.canvases[1].fit == NdsCanvasFit::Integer ? 1 : 0;
    };
    publish_input_debug();
    // The menu changes the gap. The window keeps the size of its picture unless
    // the display is too low, and the scale it had for when the gap shrinks.
    double gap_window_scale = 0;
    int gap_window_height = 0;
    auto set_screen_gap = [&](int gap) {
        const int before = presentation.canvas_height;
        presentation.gap = gap;
        presentation.canvas_height = kScreenHeight * 2 + gap;
        for (auto& canvas : presentation.canvases) canvas.height = presentation.canvas_height;
        refresh_layout_geometry();
        const auto flags = SDL_GetWindowFlags(presentation.windows[0]);
        if (!(flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED))) {
            int width = 0, height = 0;
            SDL_GetWindowSize(presentation.windows[0], &width, &height);
            if (height != gap_window_height) gap_window_scale = double(height) / before;
            gap_window_height = static_cast<int>(std::lround(gap_window_scale * presentation.canvas_height));
            SDL_Rect usable{};
#if defined(NDS_HAVE_SDL3)
            SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(presentation.windows[0]), &usable);
#else
            SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(presentation.windows[0]), &usable);
#endif
            if (usable.h > 80) gap_window_height = std::min(gap_window_height, std::max(height, usable.h - 80));
            SDL_SetWindowSize(presentation.windows[0], width, gap_window_height);
        }
        publish_input_debug();
    };
    uint64_t max_emu_ticks = 0;
    uint64_t max_emu_frame = 0;
    uint64_t slow_frames_32ms = 0;
    uint64_t last_underruns_seen = 0;
    uint64_t first_underrun_frame = 0;
    uint64_t last_underrun_frame = 0;
    const uint64_t soak_start = SDL_GetPerformanceCounter();
    std::string savestate_notice;

    // After a savestate load (F-key slot or --load-state): caches and
    // live input come back to the host.
    auto host_input_after_load = [&]() {
        blend_cache.valid = false;
        // A load re-primes the machine, so it also opens a new
        // digest epoch: it is the only alignment point two
        // independently launched processes share, since
        // shown_frames at load time is wall-clock dependent.
        ++g_frame_digest_epoch;
        // Guest input registers came from historical state;
        // the live host controls become authoritative again
        // before the restored machine executes a round.
        publish_keys();
        if (mouse_down) {
            set_touch_from_mouse(
                static_cast<float>(last_touch_event_x),
                static_cast<float>(last_touch_event_y),
                true, touch_mapping);
        } else {
            nds_set_touch(0, 0, false);
        }
    };
    auto after_state_load = [&]() {
        host_input_after_load();
        nds_savestate_forget_moments();
        nds_title_plugin_note_restored(NDS_RESTORED_STATE);
#if defined(NDS_RA_CLIENT_NAME)
        if (retro) retro->restored();
#endif
    };
    // The moments a title plugin keeps and goes back to.
    auto serve_moments = [&]() {
        const NdsSavestateIdentity identity{options.savestate_build_id,
                                            options.savestate_rom_sha1};
        const uint64_t begin = SDL_GetPerformanceCounter();
        auto ms = [&] {
            return 1000.0 * static_cast<double>(SDL_GetPerformanceCounter() - begin) /
                   static_cast<double>(frequency);
        };
        std::string error;
        const uint32_t keep = nds_title_plugin_take_keep_moment();
        if (const uint32_t id = nds_title_plugin_take_go_back()) {
            const bool ok = nds_savestate_return_to_moment(id, identity, &error);
            if (ok) {
                nds_savestate_reset_host_history();
                host_input_after_load();
                nds_title_plugin_note_restored(id);
#if defined(NDS_RA_CLIENT_NAME)
                if (retro) retro->restored();
#endif
            }
            std::fprintf(stderr, "[savestate] back to moment %u: %s (%.1f ms)\n", id,
                         ok ? "done" : error.c_str(), ms());
        } else if (keep) {
            const bool ok = nds_savestate_keep_moment(keep, identity, &error);
            if (!ok || std::getenv("NDS_DEBUG_MOMENTS"))
                std::fprintf(stderr, "[savestate] moment %u: %s (%.1f ms, %.1f MB kept)\n",
                             keep, ok ? "kept" : error.c_str(), ms(),
                             static_cast<double>(nds_savestate_moment_bytes()) / 1048576.0);
        }
    };
    if (!options.startup_state_path.empty()) {
        std::string error;
        const bool loaded =
            nds_savestate_check_eligibility(&error) &&
            nds_savestate_load_core(
                options.startup_state_path,
                {options.savestate_build_id, options.savestate_rom_sha1}, &error);
        std::fprintf(stderr, "[savestate] %s %s%s%s\n",
                     loaded ? "loaded" : "could not load",
                     options.startup_state_path.c_str(), loaded ? "" : ": ",
                     loaded ? "" : error.c_str());
        if (loaded) {
            nds_savestate_reset_host_history();
            after_state_load();
        }
    }
    // A state without a picture (an older program's, or put there by hand)
    // gets one, and the title plugin's words, once it has run a little.
    std::filesystem::path bare_state;
    int bare_frames = 0;
    auto note_bare_state = [&](const std::filesystem::path& state) {
        std::error_code ec;
        bare_state.clear();
        if (std::filesystem::exists(std::filesystem::path(state).replace_extension(".png"), ec))
            return;
        bare_state = state;
        bare_frames = 45;
    };
    auto slot_file = [&](unsigned slot) {
        std::string ignored;
        return nds_savestate_slot_path(options.savestate_directory, slot, &ignored);
    };
    if (!options.continue_state_path.empty() && options.startup_state_path.empty()) {
        // As from the menu on the title screen: what the next autosaves would
        // replace is kept first.
        const std::string& directory = options.savestate_directory;
        const unsigned slot = nds_savestate_slot_of(directory, options.continue_state_path);
        std::string error;
        bool ok = true;
        if (nds_savestate_slot_is_chapter(slot)) ok = replay.keep_autosave();
        else if (slot != NDS_SAVESTATE_SLOT_AUTO && slot != NDS_SAVESTATE_SLOT_UNDO &&
                 !directory.empty())
            ok = nds_savestate_slot_leave_autosave(directory);
        if (!ok) error = "the autosave could not be kept";
        ok = ok && nds_savestate_check_eligibility(&error) &&
             nds_savestate_load_core(options.continue_state_path,
                                     {options.savestate_build_id, options.savestate_rom_sha1},
                                     &error, {true, true});
        std::fprintf(stderr, "[savestate] continue from %s: %s\n",
                     options.continue_state_path.c_str(), ok ? "done" : error.c_str());
        if (ok) {
            nds_savestate_reset_host_history();
            if (slot) replay.loaded(slot);
            note_bare_state(options.continue_state_path);
            after_state_load();
        } else if (host_menu_usable(presentation)) {
            g_host_menu->set_toast("The savestate could not be loaded: started from the title");
            savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 8u;
        }
    } else if (options.continue_autosave && options.startup_state_path.empty() &&
        !options.savestate_directory.empty()) {
        // The earlier one when the newest is missing or cannot be read.
        bool tried = false, loaded = false;
        for (const unsigned slot : {NDS_SAVESTATE_SLOT_AUTO, NDS_SAVESTATE_SLOT_AUTO_PREVIOUS}) {
            if (loaded ||
                !nds_savestate_slot_metadata(options.savestate_directory, slot).exists)
                continue;
            tried = true;
            const NdsSavestateSlotResult result = nds_savestate_slot_execute(
                options.savestate_directory,
                {options.savestate_build_id, options.savestate_rom_sha1},
                {NdsSavestateSlotAction::Load, slot, {true, true}});
            std::fprintf(stderr, "[savestate] continue: %s\n", result.message.c_str());
            loaded = result.success;
            if (loaded) replay.loaded(slot);
        }
        if (loaded) after_state_load();
        else if (tried && host_menu_usable(presentation)) {
            g_host_menu->set_toast("The autosave could not be loaded: started from the title");
            savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 8u;
        }
    }
    auto show_savestate_result = [&](const NdsSavestateSlotResult& result) {
        savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 4u;
        if (host_menu_usable(presentation)) g_host_menu->set_toast(result.message);
        else savestate_notice = result.message;
        std::fprintf(stderr, "[savestate] %s\n", result.message.c_str());
        // A queued capture is not reported as a successfully committed save.
        if (!result.pending) nds_diagnostics_note_savestate(
            result.command.action == NdsSavestateSlotAction::Save ? "save" : "load",
            result.command.slot, result.success);
    };
    auto finish_pending_save = [&](bool wait) {
        if (wait) nds_savestate_wait_for_pending_save();
        NdsSavestateSlotResult completed{};
        if (!nds_savestate_slot_poll_save(&completed)) return;
        // An autosave during play says nothing unless it failed.
        if ((completed.command.slot == NDS_SAVESTATE_SLOT_AUTO ||
             nds_savestate_slot_is_chapter(completed.command.slot)) && completed.success)
            std::fprintf(stderr, "[savestate] %s\n", completed.message.c_str());
        else show_savestate_result(completed);
    };

#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // Captured producer data must outlive the handoff's exception-path drain.
    std::array<OwnedPresentationFrame,2> owned_frames;
    bool producer_priority_initialized=false;
#endif
    std::unique_ptr<NdsCpuRenderHandoff> cpu_handoff;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    int completed_slot=-1;
    uint64_t produced_jobs=0;
    const char* handoff_setting=std::getenv("NDS_CPU_RENDER_HANDOFF");
    const bool handoff_requested=handoff_setting && std::strcmp(handoff_setting,"1")==0;
    bool handoff_title_supported=false;
#if defined(NDS_MKDS_PERFORMANCE)
    handoff_title_supported=options.savestate_rom_sha1=="691e00d9a5dd80b04f80cc7559503e8b06848785";
#endif
    const std::string backend=nds_gpu3d_compiled_accelerated_backend();
    if (handoff_requested && handoff_title_supported && presentation.gl_top && backend=="compute" &&
        !interpolation_active &&
        !selftest_menu && !selftest_relative_mouse &&
        !std::getenv("NDS_GUEST_JOB_PROFILE_OUTPUT")) {
        nds_hostprof_unregister_current_thread();
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_RENDER);
        cpu_handoff=std::make_unique<NdsCpuRenderHandoff>(SDL_GetPerformanceCounter,[] {
            if (!nds_compute_host_make_current())
                throw std::runtime_error("main GL context unavailable during native borrow");
        });
        std::fprintf(stderr,"[sdl] CPU/render handoff: elective MKDS profile; worker simulation+PCM, main SDL/GL; one completed-frame presentation/PCM latency\n");
    } else if (handoff_requested) {
        std::fprintf(stderr,"[sdl] CPU/render handoff unavailable for selected title/renderer/features; serial fallback\n");
    }
#endif
    bool presented_virtual_stylus=false;
    auto present_current = [&]() {
        uint16_t widths[2] = {256,256};const uint32_t *pixels[2]{};
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        const auto *survivors=nds_survivor_host_enabled()?nds_gpu2d_survivor_current():nullptr;
        if(survivors){
            for(unsigned screen=0;screen<2;++screen){widths[screen]=survivors->widths[screen];pixels[screen]=survivors->native_base[screen];}
        }else
#endif
        {
            for(unsigned screen=0;screen<2;++screen){
                pixels[screen]=nds_gpu2d_framebuffer(screen);
                if(options.adaptive_screens&(1u<<screen))pixels[screen]=nds_gpu2d_adaptive_framebuffer(screen,&widths[screen]);
            }
        }
        return present_screens(presentation,pixels[0],widths[0],pixels[1],widths[1],runtime_ui,
            presented_virtual_stylus,mph_virtual_x,mph_virtual_y,
            savestate_notice.empty()?nullptr:savestate_notice.c_str()).ok;
    };
    g_frontend_paused = options.start_paused;
#if NDS_STANDARD_REVIEW
    auto review_capture=[&](const char *path,const char *view,char *error,size_t size){
        struct CaptureScope {CaptureScope(){review_capture_requested=true;}~CaptureScope(){review_capture_requested=false;}} scope;
        review_images[0]={};review_images[1]={};
        // Re-present the joined current scene to observe SDL before swap. No
        // guest execution, input injection or desktop capture occurs here.
        if(!present_current()){std::snprintf(error,size,"Current scene could not be presented");return false;}
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if(presentation.gl_top){
            std::vector<uint32_t> argb;auto &image=review_images[0];
            if(!nds_compute_host_read_presented_window(argb,image.width,image.height)){
                std::snprintf(error,size,"Presented GPU window could not be read");return false;
            }
            image.rgba.resize(argb.size()*4);
            for(size_t i=0;i<argb.size();++i){
                image.rgba[i*4]=uint8_t(argb[i]>>16);image.rgba[i*4+1]=uint8_t(argb[i]>>8);
                image.rgba[i*4+2]=uint8_t(argb[i]);image.rgba[i*4+3]=255;
            }
        }
#endif
        if(!review_images[0].valid()||(presentation.separate&&!review_images[1].valid())){
            std::snprintf(error,size,"Presented screen readback is unavailable");return false;
        }
        ReviewImage joined;const ReviewImage *image=&review_images[0];
        if(!std::strcmp(view,"bottom"))image=&review_images[1];
        else if(!std::strcmp(view,"presented")&&presentation.separate){
            joined.width=std::max(review_images[0].width,review_images[1].width);
            joined.height=review_images[0].height+review_images[1].height;
            if(uint64_t(joined.width)*joined.height>16000000u){std::snprintf(error,size,"Joined picture is too large");return false;}
            joined.rgba.assign(size_t(joined.width)*joined.height*4,0);
            for(size_t i=3;i<joined.rgba.size();i+=4)joined.rgba[i]=255;
            unsigned y=0;
            for(const auto &screen:review_images){
                unsigned x=(joined.width-screen.width)/2;
                for(unsigned row=0;row<screen.height;++row)std::memcpy(joined.rgba.data()+(size_t(y+row)*joined.width+x)*4,
                    screen.rgba.data()+size_t(row)*screen.width*4,size_t(screen.width)*4);
                y+=screen.height;
            }
            image=&joined;
        }
        // Pictures hold the two screens as the machine made them, without the gap.
        if(!presentation.separate&&presentation.gap){
            auto &shown=review_images[0];const auto &canvas=presentation.canvases[0];
            const auto r=nds_canvas_rect_to_device(nds_canvas_layout(canvas,int(shown.width),int(shown.height)),canvas,
                {0,kScreenHeight,presentation.canvas_width,presentation.gap});
            const size_t row=size_t(shown.width)*4;
            shown.rgba.erase(shown.rgba.begin()+size_t(r.y)*row,shown.rgba.begin()+size_t(r.y+r.h)*row);
            shown.height-=unsigned(r.h);
        }
        return recomp_review_write_png_rgba(path,image->width,image->height,image->rgba.data(),size_t(image->width)*4,error,size);
    };
    NdsStandardReview standard_review(g_frontend_paused,running,
        {options.savestate_build_id,options.savestate_rom_sha1},[&]{
            if(g_capture.opt.enabled)g_capture.finish(static_cast<long>(shown_frames));
            g_capture.opt.enabled=false;options.capture.enabled=false;
            clear_gameplay_input_for_runtime_menu();mouse_down=false;touch_release_pending=false;touch_frames_held=0;
        },review_capture,[&]{return g_capture.opt.enabled;},presentation.separate);
#endif
    NdsAutosaveClock autosave_clock;
    // Time played, in 60ths of a second, whatever the frame rate.
    double played = 0.0;
    uint64_t played_counter = SDL_GetPerformanceCounter(), autosave_looked = 0,
             replay_looked = 0;
    auto played_ticks = [&] { return static_cast<uint64_t>(played); };
    std::string picture_file;  // the next shot goes there
    std::future<void> picture_job;
    NdsTitleChapter chapter_due;  // to be kept as soon as a state may be
    unsigned chapter_kept = 0;    // the slot its picture still goes to
    // Label and picture for a state just written: the menu's picture was
    // taken as it opened; without a menu, one more present takes it.
    auto annotate_state = [&](unsigned slot) {
        if (!host_menu_usable(presentation)) return;
        nds_savestate_slot_write_label(
            options.savestate_directory, slot,
            {nds_title_plugin_describe(), options.savestate_build_id, replay.active()});
        if (!host_menu_open()) {
            g_window_shot.wanted = true;
            present_current();
        }
        const std::string path =
            nds_savestate_slot_picture_path(options.savestate_directory, slot);
        std::error_code ec;
        std::filesystem::remove(path, ec);
        if (!g_window_shot.pixels.empty())
            nds_capture_write_png(path, g_window_shot.pixels.data(),
                                  g_window_shot.w, g_window_shot.h);
    };
    auto autosave_allowed = [&]() {
        return options.autosave && !g_capture.opt.enabled &&
               host_menu_usable(presentation) && nds_title_plugin_describes() &&
               !options.savestate_directory.empty();
    };
    // An autosave during play. The machine is copied here, between frames;
    // its file is written by the savestate worker, and its picture, taken
    // from the next frame presented anyway, by a thread of its own.
    auto autosave_now = [&](const std::string& place) {
        std::string error;
        if (nds_savestate_check_eligibility(&error)) {
            const uint64_t begin = SDL_GetPerformanceCounter();
            nds_savestate_slot_keep_autosave(options.savestate_directory);
            const NdsSavestateSlotResult result = nds_savestate_slot_request_save(
                options.savestate_directory,
                {options.savestate_build_id, options.savestate_rom_sha1},
                {NdsSavestateSlotAction::Save, NDS_SAVESTATE_SLOT_AUTO, {}});
            if (result.success) {
                nds_savestate_slot_write_label(options.savestate_directory,
                                               NDS_SAVESTATE_SLOT_AUTO,
                                               {place, options.savestate_build_id, replay.active()});
                g_window_shot.wanted = true;
                picture_file = nds_savestate_slot_picture_path(options.savestate_directory,
                                                               NDS_SAVESTATE_SLOT_AUTO);
                autosave_clock.restart(played_ticks(), place);
                std::fprintf(stderr, "[savestate] autosave: %s (%.1f ms)\n", place.c_str(),
                             1000.0 * static_cast<double>(SDL_GetPerformanceCounter() - begin) /
                                 static_cast<double>(frequency));
                return;
            }
            error = result.message;
        }
        std::fprintf(stderr, "[savestate] autosave put off: %s\n", error.c_str());
        autosave_clock.postpone(played_ticks());
    };
    auto write_slot_picture = [&]() {
        const std::string file = std::exchange(picture_file, {});
        if (g_window_shot.pixels.empty()) return;
        picture_job = std::async(
            std::launch::async,
            [path = file, pixels = g_window_shot.pixels, w = g_window_shot.w, h = g_window_shot.h] {
                nds_capture_write_png(path, pixels.data(), w, h);
            });
    };
    // The start of a chapter, when the title plugin says the game is at one:
    // copied and written as an autosave is.
    auto serve_chapters = [&]() {
        NdsTitleChapter asked;
        if (nds_title_plugin_take_chapter(&asked)) {
            if (!asked.title.empty()) chapter_due = asked, chapter_kept = 0;
            else if (chapter_kept == NDS_SAVESTATE_SLOT_CHAPTERS + asked.number && picture_file.empty()) {
                g_window_shot.wanted = true;
                picture_file = nds_savestate_slot_picture_path(options.savestate_directory,
                                                               chapter_kept);
            }
        }
        if (!chapter_due.number || g_capture.opt.enabled || options.savestate_directory.empty() ||
            !host_menu_usable(presentation) || !nds_savestate_check_eligibility(nullptr))
            return;
        const NdsTitleChapter chapter = std::exchange(chapter_due, {});
        if (!replay.reached(chapter.number)) return;
        finish_pending_save(true);
        const unsigned slot = NDS_SAVESTATE_SLOT_CHAPTERS + chapter.number;
        const NdsSavestateSlotResult result = nds_savestate_slot_request_save(
            options.savestate_directory, {options.savestate_build_id, options.savestate_rom_sha1},
            {NdsSavestateSlotAction::Save, slot, {}});
        if (!result.success) {
            std::fprintf(stderr, "[savestate] %s\n", result.message.c_str());
            return;
        }
        nds_savestate_slot_write_label(options.savestate_directory, slot,
                                       {chapter.title, options.savestate_build_id});
        std::error_code ec;
        std::filesystem::remove(nds_savestate_slot_picture_path(options.savestate_directory, slot), ec);
        chapter_kept = slot;
    };
    // The window as shown, at its own size, into the player's folder.
    auto take_screenshot = [&]() {
        const std::string& settings = options.runtime_settings_path;
        std::filesystem::path dir = options.screenshot_dir;
        if (dir.empty())
            dir = std::filesystem::path(settings).parent_path() / "screenshots";
        if (g_host_menu) g_host_menu->set_toast("");
        g_window_shot.wanted = g_window_shot.whole = true;
        present_current();
        g_window_shot.whole = false;
        const std::time_t now = std::time(nullptr);
        char name[40];
        std::strftime(name, sizeof(name), "%Y%m%d-%H%M%S", std::localtime(&now));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::filesystem::path file = dir / (std::string(name) + ".png");
        for (int n = 2; std::filesystem::exists(file, ec); ++n)
            file = dir / (std::string(name) + "-" + std::to_string(n) + ".png");
        const bool saved = !g_window_shot.pixels.empty() &&
            nds_capture_write_png(file.string(), g_window_shot.pixels.data(),
                                  g_window_shot.w, g_window_shot.h);
        std::fprintf(stderr, "[sdl] screenshot %s %s\n", saved ? "saved" : "failed:",
                     file.string().c_str());
        if (g_host_menu) {
            g_host_menu->set_toast(saved ? "Screenshot saved" : "The screenshot could not be saved");
            savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 2u;
        }
    };
    // A player's save or load, from an F-key or the menu. A load keeps the
    // moment it leaves, so it can be undone, and the console's save memory.
    auto run_state_command = [&](NdsSavestateSlotCommand command) {
        const NdsSavestateIdentity identity{options.savestate_build_id,
                                            options.savestate_rom_sha1};
        const std::string& directory = options.savestate_directory;
        NdsSavestateSlotResult result{};
        if (command.action == NdsSavestateSlotAction::Load) {
            finish_pending_save(true);
            command.policy = {true, true};
            // Opening a chapter keeps the place it is opened from.
            if (nds_savestate_slot_is_chapter(command.slot) && !replay.active()) {
                bool kept = false;
                if (nds_title_plugin_describe().empty()) {
                    kept = replay.keep_autosave();
                } else {
                    result = nds_savestate_slot_execute(
                        directory, identity,
                        {NdsSavestateSlotAction::Save, NDS_SAVESTATE_SLOT_RETURN, {}});
                    kept = result.success;
                    if (kept) annotate_state(NDS_SAVESTATE_SLOT_RETURN);
                }
                if (!kept) {
                    std::fprintf(stderr, "[savestate] %s\n", result.message.c_str());
                    result = {};
                    result.command = command;
                    result.message = "Your place could not be kept: the chapter was not opened";
                    show_savestate_result(result);
                    return false;
                }
            }
            if (command.slot != NDS_SAVESTATE_SLOT_UNDO &&
                nds_savestate_slot_metadata(directory, command.slot).exists) {
                const NdsSavestateSlotResult kept = nds_savestate_slot_execute(
                    directory, identity,
                    {NdsSavestateSlotAction::Save, NDS_SAVESTATE_SLOT_UNDO, {}});
                if (kept.success) annotate_state(NDS_SAVESTATE_SLOT_UNDO);
                else std::fprintf(stderr, "[savestate] %s\n", kept.message.c_str());
            }
            result = nds_savestate_slot_execute(directory, identity, command);
        } else {
            if (autosave_clock.saved_since(played_ticks(), 120)) finish_pending_save(true);
            bare_state.clear();  // it may be this slot's
            result = nds_savestate_slot_request_save(directory, identity, command);
            if (result.success) annotate_state(command.slot);
        }
        if (result.success && nds_savestate_slot_is_chapter(command.slot))
            result.message += ". Back to your place: menu > Chapters";
        show_savestate_result(result);
        if (result.success && command.action == NdsSavestateSlotAction::Load) {
            after_state_load();
            replay.loaded(command.slot);
            note_bare_state(slot_file(command.slot));
            replay_looked = played_ticks();  // the plugin sees it a frame later
            chapter_due = {};
            chapter_kept = 0;
            autosave_clock.restart(played_ticks(), nds_title_plugin_describe());
        }
        return result.success;
    };
    auto run_menu_request = [&]() {
        if (!g_host_menu) return;
        const HostMenuRequest request = g_host_menu->take_request();
        if (request.kind == HostMenuRequest::None) return;
        if (request.kind == HostMenuRequest::Bind) {
            capture_row = request.slot;
            capture_column = request.column;
            capture_until = SDL_GetPerformanceCounter() + frequency * 6u;
            g_host_menu->set_capturing(true);
            return;
        }
        if (request.kind == HostMenuRequest::Unbind ||
            request.kind == HostMenuRequest::ResetBindings) {
            if (request.kind == HostMenuRequest::Unbind) {
                actions.bind(static_cast<int>(request.slot), request.column, 0);
                save_binding(static_cast<int>(request.slot));
            } else {
                std::vector<int> changed;
                for (size_t i = 0; i < actions.all().size(); ++i)
                    if (!actions.is_default(static_cast<int>(i)))
                        changed.push_back(static_cast<int>(i));
                actions.reset();
                for (int i : changed) save_binding(i);
            }
            runtime_menu_save(&runtime_menu_state);
            refresh_bindings();
            return;
        }
        if (request.kind == HostMenuRequest::Delete) {
            finish_pending_save(true);
            nds_savestate_slot_remove(options.savestate_directory, request.slot);
        } else {
            const bool load = request.kind == HostMenuRequest::Load;
            const bool done = run_state_command(
                {load ? NdsSavestateSlotAction::Load : NdsSavestateSlotAction::Save,
                 request.slot, {}});
            if (load && done) g_host_menu->close();
            // The card shows the file, so wait for it.
            if (!load) finish_pending_save(true);
        }
        refresh_state_slots();
    };
    bool audio_review_paused = false;
    while (running) {
        if (presentation.gap != options.gap_lines()) set_screen_gap(options.gap_lines());
        finish_pending_save(false);
        const uint64_t latency_loop = latency_trace ? SDL_GetPerformanceCounter() : 0;
        const uint64_t latency_cycles_loop = latency_trace ? nds_frontend_latency::cycles() : 0;
        const uint32_t latency_queue_begin = latency_trace ? audio_queue_count(audio, audio_queue) : 0;
        const uint64_t latency_adaptive_before = phase_adaptive_ticks;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (!nds_compute_host_make_current()) {
            std::fprintf(stderr, "[gpu3d] lost compute GL context: %s\n",
                         SDL_GetError());
            compute_failed = true;
            running = false;
            break;
        }
#endif
        // Play-mode debug surface: execute any pending TCP command at this
        // between-frames safe point (no-op when no pump was started or no
        // client is connected). See debug_server.h.
        publish_input_debug();
        debug_pump();
#if NDS_STANDARD_REVIEW
        standard_review.poll();
#endif
        serve_moments();
        // The window menu holds the game, except for a few frames after a
        // change so that it shows.
        const bool held = g_frontend_paused || host_menu_open();
        if (!picture_file.empty() && !g_window_shot.wanted) write_slot_picture();
        if (!bare_state.empty() && !held && picture_file.empty() &&
            host_menu_usable(presentation) && --bare_frames <= 0) {
            std::filesystem::path file = std::exchange(bare_state, {});
            const std::string place = nds_title_plugin_describe();
            std::error_code ec;
            if (!place.empty() && !std::filesystem::exists(file.replace_extension(".txt"), ec))
                nds_savestate_write_label(file, {place, {}, replay.active()});
            picture_file = file.replace_extension(".png").string();
            g_window_shot.wanted = true;
        }
        serve_chapters();
#if defined(NDS_RA_CLIENT_NAME)
        // Nothing is earned in a chapter played again: it may be from
        // someone else's game.
        if (retro) {
            if (held || replay.active()) retro->idle();
            else retro->frame();
            refresh_retro();
        }
#endif
        {
            const uint64_t now = SDL_GetPerformanceCounter();
            const double seconds = static_cast<double>(now - played_counter) /
                                   static_cast<double>(frequency);
            played_counter = now;
            if (!held) played += std::min(seconds, 0.25) * 60.0;
        }
        if (!held && played_ticks() - replay_looked >= 30) {
            replay_looked = played_ticks();
            if (replay.active() && nds_title_plugin_describe().empty()) replay.left();
        }
        if (!held && played_ticks() - autosave_looked >= 30 && autosave_allowed()) {
            autosave_looked = played_ticks();
            // The sticks press DS buttons without an event of their own here.
            if (actions.ds_keys(true) || actions.plugin_held()) autosave_clock.input();
            const std::string place = nds_title_plugin_describe();
            if (autosave_clock.due(played_ticks(), place, options.autosave_minutes))
                autosave_now(place);
        }
        if (g_host_menu && SDL_GetPerformanceCounter() >= savestate_notice_until) {
            // The plugin's notices one by one, once the one on is over.
            NdsTitleNotice notice;
            if (nds_title_plugin_take_notice(&notice)) {
                g_host_menu->set_toast(notice.title, notice.detail);
                savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 5u;
#if defined(NDS_RA_CLIENT_NAME)
            } else if (retro && retro->take_notice(&notice.title, &notice.detail)) {
                g_host_menu->set_toast(notice.title, notice.detail);
                savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 5u;
#endif
            } else {
                g_host_menu->set_toast("");
            }
        }
        if (host_menu_open() && audio_queue_count(audio, audio_queue) > 0)
            clear_audio_queue(audio, audio_queue);
        if (held != audio_review_paused) {
            // Every previous producer was joined before this safe point.
            // Drop wall-clock audio backlog, then resume through the ordinary
            // short prebuffer rather than playing catch-up after a long pause.
            pause_audio(audio, true);
            clear_audio_queue(audio, audio_queue);
            audio_queue.started.store(false, std::memory_order_relaxed);
            audio_started = false;
            audio_start_threshold = kAudioQueueFrames;
            audio_pace_floor = kAudioQueueFrames;
            audio_review_paused = held;
            fps_frames = 0;
            fps_start = SDL_GetPerformanceCounter();
            g_pacing_previous_counter = 0;
        }
        const uint64_t current_audio_epoch = nds_spu_presentation_epoch();
        if (current_audio_epoch != audio_presentation_epoch) {
            // A state load abandoned the samples already buffered in SDL.
            // Pause the callback/stream before clearing it, then use the normal
            // short steady-state prebuffer to restart from restored guest time.
            pause_audio(audio, true);
            clear_audio_queue(audio, audio_queue);
            audio_queue.started.store(false, std::memory_order_relaxed);
            audio_started = false;
            audio_start_threshold = kAudioQueueFrames;
            audio_pace_floor = kAudioQueueFrames;
            audio_presentation_epoch = current_audio_epoch;
        }
        if (selftest_menu) {
            const NdsEventCounts& counts = nds_event_counts();
            SDL_Event injected{};
            if (!selftest_key_down && counts.vblank9 >= 10) {
                injected.type = SDL_KEYDOWN;
                sdl_set_event_scancode(injected, SDL_SCANCODE_Q);
                injected.key.repeat = 0;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_key_down = true;
            } else if (selftest_key_down && !selftest_key_up &&
                       counts.vblank9 >= 12) {
                injected.type = SDL_KEYUP;
                sdl_set_event_scancode(injected, SDL_SCANCODE_Q);
                injected.key.repeat = 0;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_key_up = true;
            }
            if (!selftest_touch_down && g_insn_count[0] >= 42300000) {
                injected = {};
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[1];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                // Synthetic events use window pixels; the SDL3 frontend path
                // converts absolute mouse positions into logical DS-space.
                injected.button.x =
                    (bottom_content_left + 127) * kWindowScale;
                injected.button.y = (presentation.separate
                    ? 180 : kScreenHeight + presentation.gap + 180) * kWindowScale;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_touch_down = true;
            } else if (selftest_touch_down && !selftest_touch_up &&
                       counts.vblank9 >= 116) {
                injected = {};
                injected.type = SDL_MOUSEBUTTONUP;
                injected.button.windowID = presentation.window_ids[1];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, false);
                injected.button.x =
                    (bottom_content_left + 127) * kWindowScale;
                injected.button.y = (presentation.separate
                    ? 180 : kScreenHeight + presentation.gap + 180) * kWindowScale;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_touch_up = true;
            }
        }
        if (selftest_relative_mouse) {
            SDL_Event injected{};
            if (relative_mouse_selftest_stage == 0 && shown_frames >= 2 &&
                (relative_mouse_selftest_start_vblank == 0 ||
                 nds_event_counts().vblank9 >=
                     relative_mouse_selftest_start_vblank)) {
                std::fprintf(stderr,
                    "[sdl] relative mouse self-test starting at VBlank %llu\n",
                    static_cast<unsigned long long>(
                        nds_event_counts().vblank9));
                relative_mouse_selftest_error |=
                    !options.relative_mouse_touch ||
                    options.relative_mouse_fire_mask == 0;
                SDL_RaiseWindow(presentation.windows[0]);
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                // Stacked first verifies that the bottom logical screen
                // remains touch-only. Separate verifies the traditional
                // top-window capture path.
                injected.button.x = presentation.separate
                    ? 127 * kWindowScale
                    : (bottom_content_left + 127) * kWindowScale;
                injected.button.y = presentation.separate
                    ? 96 * kWindowScale
                    : (kScreenHeight + presentation.gap + 96) * kWindowScale;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 1;
            } else if (relative_mouse_selftest_stage == 1 &&
                       shown_frames >= 3) {
                if (presentation.separate) {
                    relative_mouse_selftest_error |= !relative_mouse.captured();
                    injected.type = SDL_MOUSEMOTION;
                    injected.motion.windowID = presentation.window_ids[0];
                    injected.motion.xrel = 20;
                    injected.motion.yrel = -10;
                    relative_mouse_selftest_stage = 3;
                } else {
                    relative_mouse_selftest_error |= relative_mouse.captured() ||
                        !mouse_down;
                    injected.type = SDL_MOUSEBUTTONUP;
                    injected.button.windowID = presentation.window_ids[0];
                    injected.button.button = SDL_BUTTON_LEFT;
                    sdl_set_mouse_button_state(injected, false);
                    injected.button.x =
                        (bottom_content_left + 127) * kWindowScale;
                    injected.button.y =
                        (kScreenHeight + presentation.gap + 96) * kWindowScale;
                    relative_mouse_selftest_stage = 2;
                }
                relative_mouse_selftest_error |= !sdl_push_event(injected);
            } else if (relative_mouse_selftest_stage == 2 &&
                       shown_frames >= 4) {
                relative_mouse_selftest_error |= mouse_down;
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                injected.button.x =
                    (top_content_left + 127) * kWindowScale;
                injected.button.y = 96 * kWindowScale;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 3;
            } else if (relative_mouse_selftest_stage == 3 &&
                       shown_frames >= 5) {
                relative_mouse_selftest_error |= !relative_mouse.captured();
                injected.type = SDL_MOUSEMOTION;
                injected.motion.windowID = presentation.window_ids[0];
                injected.motion.xrel = 20;
                injected.motion.yrel = -10;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 4;
            } else if (relative_mouse_selftest_stage == 4 &&
                       shown_frames >= 6) {
                relative_mouse_selftest_error |=
                    options.relative_mouse_direct_aim
                        ? relative_direct_writes == 0
                        : (relative_mouse.x() == 128 &&
                           relative_mouse.y() == 96);
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 5;
            } else if (relative_mouse_selftest_stage == 5 &&
                       shown_frames >= 7) {
                relative_mouse_selftest_error |=
                    mouse_pressed != options.relative_mouse_fire_mask;
                std::fprintf(stderr,
                    "[sdl] relative mouse fire asserted at VBlank %llu\n",
                    static_cast<unsigned long long>(
                        nds_event_counts().vblank9));
                injected.type = SDL_MOUSEBUTTONUP;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, false);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 6;
            } else if (relative_mouse_selftest_stage == 6 &&
                       shown_frames >= 8) {
                relative_mouse_selftest_error |= mouse_pressed != 0;
                injected.type = SDL_KEYDOWN;
                sdl_set_event_scancode(injected, SDL_SCANCODE_ESCAPE);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 7;
            } else if (relative_mouse_selftest_stage == 7 &&
                       shown_frames >= 9) {
                relative_mouse_selftest_error |=
                    relative_mouse.captured() || mouse_pressed != 0;
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                injected.button.x =
                    (top_content_left + 127) * kWindowScale;
                injected.button.y = 96 * kWindowScale;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 8;
            } else if (relative_mouse_selftest_stage == 8 &&
                       shown_frames >= 10) {
                relative_mouse_selftest_error |= !relative_mouse.captured();
                sdl_make_window_event(
                    injected, SDL_EVENT_WINDOW_FOCUS_LOST,
                    presentation.window_ids[0]);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 9;
            } else if (relative_mouse_selftest_stage == 9 &&
                       shown_frames >= 11) {
                relative_mouse_selftest_error |=
                    relative_mouse.captured() || mouse_pressed != 0;
                relative_mouse_selftest_stage = 10;
            }
        }
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_KEYDOWN || event.type == SDL_MOUSEBUTTONDOWN ||
                event.type == SDL_CONTROLLERBUTTONDOWN)
                autosave_clock.input();
#if defined(NDS_HAVE_COMPUTE_RENDERER) && defined(NDS_HAVE_SDL3)
            // SDL's D3D9 watcher marks resize pending; the next renderer call
            // executes its reset. Release all shared native references first,
            // even if the fitted viewport's dimensions happen not to change.
            const bool bottom_resize=event.type==SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED&&
                event.window.windowID==presentation.window_ids[1];
            const bool bottom_reset=(event.type==SDL_EVENT_RENDER_TARGETS_RESET||
                event.type==SDL_EVENT_RENDER_DEVICE_RESET)&&
                event.render.windowID==presentation.window_ids[1];
            if((bottom_resize||bottom_reset)&&!nds_survivor_host_reset_bottom()) {
                compute_failed=true;running=false;break;
            }
#endif
            if ((event.type == SDL_MOUSEMOTION && event.motion.which != kPadPointerMouse) ||
                (event.type == SDL_MOUSEBUTTONDOWN && event.button.which != kPadPointerMouse))
                set_pad_in_use(false);
            if (host_menu_open()) {
                // The menu has the mouse, in the window's pixels.
                const bool button = event.type == SDL_MOUSEBUTTONDOWN ||
                                    event.type == SDL_MOUSEBUTTONUP;
                if (event.type == SDL_MOUSEBUTTONDOWN && g_host_menu->capturing()) {
                    end_capture();
                    continue;
                }
                if (button || event.type == SDL_MOUSEMOTION) {
                    int ww = 0, wh = 0, pw = 0, ph = 0;
                    SDL_GetWindowSize(presentation.windows[0], &ww, &wh);
                    if (window_pixel_size(presentation, 0, &pw, &ph) && ww > 0 && wh > 0) {
                        const float x = static_cast<float>(button ? event.button.x : event.motion.x);
                        const float y = static_cast<float>(button ? event.button.y : event.motion.y);
                        g_host_menu->pointer_move(x * pw / ww, y * ph / wh);
                    }
                    if (button && event.button.button == SDL_BUTTON_LEFT)
                        g_host_menu->pointer_button(event.type == SDL_MOUSEBUTTONDOWN);
                } else if (event.type == SDL_MOUSEWHEEL) {
                    g_host_menu->wheel(sdl_event_wheel_y(event));
                }
                if (button || event.type == SDL_MOUSEMOTION ||
                    event.type == SDL_MOUSEWHEEL) {
                    run_menu_request();
                    finish_runtime_menu_input(true);
                    continue;
                }
            }
            convert_mouse_event_to_logical_coordinates(event, presentation);
            if (event.type == SDL_QUIT) {
                release_relative_mouse();
                if (player_may_leave()) running = false;
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_CLOSE_REQUESTED)) {
                release_relative_mouse();
                if (player_may_leave()) running = false;
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_FOCUS_LOST) &&
                is_presentation_window(event.window.windowID)) {
                const int index =
                    presentation_window_focus_index(event.window.windowID);
                if (index >= 0)
                    presentation_window_focused[index] = false;
                if (mph_prime_unified_window_focus)
                    focus_release_pending = true;
                else {
                    release_relative_mouse();
                    clear_tab_turbo();
                }
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_FOCUS_GAINED) &&
                is_presentation_window(event.window.windowID)) {
                const int index =
                    presentation_window_focus_index(event.window.windowID);
                if (index >= 0)
                    presentation_window_focused[index] = true;
                focus_release_pending = false;
            }
            // NDS_DEBUG_KEYEV=1: trace every polled keyboard event to stderr.
            // Exists because an injected key that vanishes between
            // SDL_PushEvent (debug pump, counted) and this loop is otherwise
            // undiagnosable -- the 2026-08-31 A/B session lost an evening leg
            // to exactly that.
            static const bool debug_keyev = [] {
                const char* v = std::getenv("NDS_DEBUG_KEYEV");
                return v && v[0] == '1';
            }();
            if (debug_keyev &&
                (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)) {
                std::fprintf(stderr, "[keyev] type=%u scancode=%d repeat=%d\n",
                             (unsigned)event.type,
                             (int)sdl_event_scancode(event),
                             (int)event.key.repeat);
            }
            if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) {
                RecompRuntimeUiInput menu_input{};
                const SDL_Scancode scancode = sdl_event_scancode(event);
                const bool was_open = runtime_menu_open();
                if (event.type == SDL_KEYDOWN && !event.key.repeat &&
                    scancode == SDL_SCANCODE_RETURN && sdl_event_alt(event) &&
                    !presentation.separate) {
                    options.fullscreen = options.fullscreen == NdsFullscreenMode::Off
                        ? NdsFullscreenMode::Borderless : NdsFullscreenMode::Off;
                    runtime_menu_state.fullscreen_changed = true;
                    runtime_menu_state.unsaved.emplace_back(
                        "fullscreen",
                        options.fullscreen == NdsFullscreenMode::Off ? "off" : "on");
                    runtime_menu_save(&runtime_menu_state);
                    finish_runtime_menu_input(was_open);
                    continue;
                }
                if (event.type == SDL_KEYDOWN) set_pad_in_use(false);
                if (host_menu_open() && g_host_menu->capturing()) {
                    if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                        if (scancode == SDL_SCANCODE_ESCAPE) end_capture();
                        else if (savestate_function_key(scancode)) {
                            g_host_menu->set_toast("F1 to F12 load and save states");
                            savestate_notice_until =
                                SDL_GetPerformanceCounter() + frequency * 4u;
                        } else capture_input(static_cast<int>(scancode), false);
                    }
                    continue;
                }
                if (host_menu_open()) {
                    g_host_menu->set_pad(false);
                    if (event.type == SDL_KEYDOWN) {
                        if (scancode == SDL_SCANCODE_PAGEUP) g_host_menu->page(-1);
                        if (scancode == SDL_SCANCODE_PAGEDOWN) g_host_menu->page(1);
                        if (scancode == SDL_SCANCODE_DELETE && !event.key.repeat)
                            g_host_menu->remove();
                    }
                }
                bool known = runtime_menu_key_input(scancode, &menu_input);
                if (!was_open && event.type == SDL_KEYDOWN &&
                    actions.bound(NdsHostAction::Menu, static_cast<int>(scancode), false)) {
                    known = true;
                    menu_input = RECOMP_RUNTIME_UI_INPUT_TOGGLE;
                }
                if (known && runtime_menu_input(menu_input,
                                                event.type == SDL_KEYDOWN,
                                                event.key.repeat != 0)) {
                    run_menu_request();
                    finish_runtime_menu_input(was_open);
                    // The menu has the keyboard now: nothing stays held
                    // for a title plugin.
                    if (runtime_menu_open()) nds_title_plugin_release_keys();
                    continue;
                }
                if (was_open) {
                    run_menu_request();
                    finish_runtime_menu_input(was_open);
                    continue;
                }
                // Title plugins see the keyboard as such (their own keys,
                // next to the DS buttons mapped below).
                if (nds_title_plugin_active())
                    nds_title_plugin_latch_key(static_cast<int>(scancode),
                                               event.type == SDL_KEYDOWN);
            }
            if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                const SDL_Scancode scancode = sdl_event_scancode(event);
                NdsSavestateSlotCommand state_command{};
                const unsigned function_key = savestate_function_key(scancode);
                const bool state_shortcut = nds_savestate_slot_shortcut(
                    function_key, sdl_event_shift(event), false,
                    &state_command);
                if (state_shortcut) {
                    run_state_command(state_command);
                } else if (scancode == SDL_SCANCODE_ESCAPE) {
                    if (relative_mouse.captured() || virtual_stylus_active())
                        release_relative_mouse();
                    else if (player_may_leave())
                        running = false;
                } else if (process_virtual_stylus_key(scancode, true)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_key(
                               scancode, true, false)) {
                    // Consumed by the MPH-specific keyboard/mouse layer.
                } else if (actions.key(static_cast<int>(scancode), true)) {
                    ++host_key_presses;
                    sync_actions();
                }
            }
            if (event.type == SDL_KEYUP && !event.key.repeat) {
                const SDL_Scancode scancode = sdl_event_scancode(event);
                if (process_virtual_stylus_key(scancode, false)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_key(
                        scancode, false, false)) {
                    // Consumed by the MPH-specific keyboard/mouse layer.
                } else if (actions.key(static_cast<int>(scancode), false)) {
                    sync_actions();
                }
            }
#if defined(NDS_HAVE_SDL3)
            // Every pad is open; the one touched last is the player's.
            if (event.type == SDL_CONTROLLERDEVICEADDED && controller)
                SDL_OpenGamepad(event.gdevice.which);
            if (event.type == SDL_CONTROLLERBUTTONDOWN && controller &&
                event.gbutton.which && event.gbutton.which != controller_id) {
                if (SDL_Gamepad* other = SDL_GetGamepadFromID(event.gbutton.which)) {
                    controller = other;
                    controller_id = event.gbutton.which;
                    actions.release_pad();
                    pad_axis_held.fill(false);
                    sync_actions();
                    refresh_bindings();
                }
            }
#endif
            if (event.type == SDL_CONTROLLERDEVICEADDED && !controller) {
                controller =
                    SDL_GameControllerOpen(sdl_controller_device_id(event));
                if (controller) {
                    controller_id = sdl_controller_id(controller);
                    std::fprintf(stderr,
                                 "[sdl] Player 1 controller: %s\n",
                                 SDL_GameControllerName(controller));
                    refresh_bindings();
                }
            }
            if (event.type == SDL_CONTROLLERDEVICEREMOVED &&
                controller && sdl_controller_device_id(event) == controller_id) {
                SDL_GameControllerClose(controller);
                controller = nullptr;
                controller_id = -1;
                actions.release_pad();
                pad_axis_held.fill(false);
                sync_actions();
                set_pad_in_use(false);
                // Another one plugged in takes its place.
                controller = open_first_controller();
                if (controller) controller_id = sdl_controller_id(controller);
                refresh_bindings();
                // Pad-held Prime actions must not survive the device; the
                // keyboard/mouse can re-press theirs on the next event.
                clear_mph_prime_controls();
                clear_virtual_stylus();
                publish_keys();
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN ||
                event.type == SDL_CONTROLLERBUTTONUP) {
                RecompRuntimeUiInput menu_input{};
                const bool was_open = runtime_menu_open();
                const auto button = static_cast<SDL_GameControllerButton>(
                    sdl_controller_button(event));
                const int code = static_cast<int>(button) + 1;
                if (event.type == SDL_CONTROLLERBUTTONDOWN) set_pad_in_use(true);
                if (host_menu_open() && g_host_menu->capturing()) {
                    if (event.type == SDL_CONTROLLERBUTTONDOWN &&
                        !capture_input(code, true))
                        end_capture();
                    continue;
                }
                if (host_menu_open()) {
                    g_host_menu->set_pad(true);
                    if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                        if (button == SDL_CONTROLLER_BUTTON_LEFTSHOULDER)
                            g_host_menu->page(-1);
                        if (button == SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)
                            g_host_menu->page(1);
                        if (button == SDL_CONTROLLER_BUTTON_X) g_host_menu->remove();
                    }
                }
                // Closed, the menu has one button; open, that one closes it.
                bool known = was_open &&
                             runtime_menu_controller_input(button, &menu_input);
                if (actions.bound(NdsHostAction::Menu, code, true)) {
                    known = true;
                    menu_input = RECOMP_RUNTIME_UI_INPUT_TOGGLE;
                }
                if (known &&
                    runtime_menu_input(menu_input,
                                       event.type == SDL_CONTROLLERBUTTONDOWN,
                                       false)) {
                    run_menu_request();
                    finish_runtime_menu_input(was_open);
                    continue;
                }
                if (was_open) {
                    run_menu_request();
                    finish_runtime_menu_input(was_open);
                    continue;
                }
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                const auto button = static_cast<SDL_GameControllerButton>(
                    sdl_controller_button(event));
                if (process_virtual_stylus_pad(MphPadInputKind::Button,
                                               button, true)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_pad(MphPadInputKind::Button, button,
                                          true)) {
                    // Consumed by Prime Controls.
                } else if (actions.pad(static_cast<int>(button) + 1, true)) {
                    sync_actions();
                }
            }
            if (event.type == SDL_CONTROLLERBUTTONUP) {
                const auto button = static_cast<SDL_GameControllerButton>(
                    sdl_controller_button(event));
                if (process_virtual_stylus_pad(MphPadInputKind::Button,
                                               button, false)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_pad(MphPadInputKind::Button, button,
                                          false)) {
                    // Consumed by Prime Controls.
                } else if (actions.pad(static_cast<int>(button) + 1, false)) {
                    sync_actions();
                }
            }
            if (runtime_menu_open() &&
                (event.type == SDL_MOUSEBUTTONDOWN ||
                 event.type == SDL_MOUSEBUTTONUP ||
                 event.type == SDL_MOUSEMOTION ||
                 event.type == SDL_MOUSEWHEEL)) {
                continue;
            }
            // Title plugins see the mouse as such too (camera turns), next
            // to the stylus mapping below.
            if (nds_title_plugin_active()) {
                if (event.type == SDL_MOUSEMOTION) {
                    nds_title_plugin_latch_mouse(
                        static_cast<float>(event.motion.xrel),
                        static_cast<float>(event.motion.yrel),
                        plugin_mouse_buttons);
                    if (event.motion.windowID == presentation.window_ids[0])
                        nds_title_plugin_latch_pointer(
                            static_cast<float>(event.motion.x),
                            static_cast<float>(event.motion.y), true);
                } else if (event.type == SDL_MOUSEWHEEL) {
                    nds_title_plugin_latch_wheel(sdl_event_wheel_y(event));
                } else if (sdl_window_event_is(event,
                                               SDL_EVENT_WINDOW_MOUSE_LEAVE) &&
                           event.window.windowID ==
                               presentation.window_ids[0]) {
                    nds_title_plugin_latch_pointer(0.0f, 0.0f, false);
                } else if (event.type == SDL_MOUSEBUTTONDOWN ||
                           event.type == SDL_MOUSEBUTTONUP) {
                    const uint8_t bit =
                        event.button.button == SDL_BUTTON_LEFT ? NDS_MOUSE_LEFT
                        : event.button.button == SDL_BUTTON_RIGHT
                            ? NDS_MOUSE_RIGHT
                        : event.button.button == SDL_BUTTON_MIDDLE
                            ? NDS_MOUSE_MIDDLE
                            : 0;
                    if (event.type == SDL_MOUSEBUTTONDOWN)
                        plugin_mouse_buttons |= bit;
                    else
                        plugin_mouse_buttons &= static_cast<uint8_t>(~bit);
                    nds_title_plugin_latch_mouse(0.0f, 0.0f,
                                                 plugin_mouse_buttons);
                }
            }
            const bool primary_left_down =
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == presentation.window_ids[0];
            const bool bottom_left_down =
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                presentation.separate &&
                event.button.windowID == presentation.window_ids[1];
            const bool relative_left_down =
                primary_left_down ||
                (bottom_left_down && mph_prime_unified_window_focus);
            // A plugin-drawn frame has no frontend screen rectangles: every
            // click is the plugin's to map (title_plugin pointer()).
            const NdsStackedRelativeMouseRoute stacked_left_route =
                primary_left_down && !presentation.separate &&
                        nds_title_plugin_presented()
                    ? NdsStackedRelativeMouseRoute::Touchscreen
                : primary_left_down && !presentation.separate
                    ? (presentation.pip && !relative_mouse.captured() &&
                       nds_screen_touch_position(touch_placement,presentation.screen_widths[1],event.button.x,event.button.y,nullptr,nullptr)
                        ? NdsStackedRelativeMouseRoute::Touchscreen : nds_route_stacked_relative_mouse_button(
                        options.relative_mouse_touch,
                        relative_mouse.captured(), stacked_top_screen,
                        stacked_bottom_touch, event.button.x, event.button.y))
                    : NdsStackedRelativeMouseRoute::None;
            bool virtual_stylus_mouse_consumed = false;
            if (event.type == SDL_MOUSEBUTTONDOWN &&
                is_presentation_window(event.button.windowID)) {
                if (process_virtual_stylus_mouse_hold(
                        event.button.button, true)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (process_virtual_stylus_mouse_tap(
                               event.button.button, true)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (event.button.button == SDL_BUTTON_LEFT &&
                           virtual_stylus_active()) {
                    virtual_stylus_tap_held = true;
                    virtual_stylus_mouse_consumed = true;
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                relative_left_down && options.relative_mouse_touch &&
                (presentation.separate ||
                 stacked_left_route ==
                     NdsStackedRelativeMouseRoute::AcquireRelative ||
                 stacked_left_route ==
                     NdsStackedRelativeMouseRoute::CapturedButton)) {
                if (!relative_mouse.captured()) {
                    // The acquisition click only captures; the next click is
                    // the first guest fire press, avoiding an accidental shot.
                    capture_relative_mouse();
                } else if (process_mph_prime_mouse(
                               event.button.button, true, false)) {
                    // Consumed by Prime Controls.
                } else if (options.relative_mouse_fire_mask != 0) {
                    mouse_pressed |= options.relative_mouse_fire_mask;
                    publish_keys();
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button != SDL_BUTTON_LEFT &&
                (event.button.windowID == presentation.window_ids[0] ||
                 (mph_prime_unified_window_focus &&
                  is_presentation_window(event.button.windowID))) &&
                process_mph_prime_mouse(event.button.button, true, false)) {
                // Consumed by Prime Controls.
            }
            if (event.type == SDL_MOUSEBUTTONUP &&
                is_presentation_window(event.button.windowID)) {
                if (process_virtual_stylus_mouse_hold(
                        event.button.button, false)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (process_virtual_stylus_mouse_tap(
                               event.button.button, false)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (event.button.button == SDL_BUTTON_LEFT &&
                           virtual_stylus_tap_held) {
                    virtual_stylus_tap_held = false;
                    virtual_stylus_mouse_consumed = true;
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONUP &&
                (event.button.windowID == presentation.window_ids[0] ||
                 (mph_prime_unified_window_focus &&
                  is_presentation_window(event.button.windowID))) &&
                relative_mouse.captured()) {
                if (process_mph_prime_mouse(
                        event.button.button, false, false)) {
                    // Consumed by Prime Controls.
                } else if (event.button.button == SDL_BUTTON_LEFT &&
                           mouse_pressed != 0) {
                    mouse_pressed &= static_cast<uint16_t>(
                        ~options.relative_mouse_fire_mask);
                    publish_keys();
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == presentation.window_ids[1] &&
                !(mph_prime_unified_window_focus &&
                  relative_mouse.captured()) &&
                (presentation.separate
                    ? event.button.x >= bottom_content_left &&
                          event.button.x < bottom_content_left + kScreenWidth
                    : stacked_left_route ==
                          NdsStackedRelativeMouseRoute::Touchscreen)) {
                mouse_down = true;
                ++host_touch_presses;
                last_touch_event_x = event.button.x;
                last_touch_event_y = event.button.y;
                touch_release_pending = false;
                touch_frames_held = 0;
                set_touch_from_mouse(event.button.x, event.button.y, true,
                                     touch_mapping);
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONUP &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == presentation.window_ids[1] &&
                mouse_down) {
                mouse_down = false;
                // A host click can begin and end while the emulation thread is
                // rendering one slow frame. Keep such a click asserted long
                // enough for the ARM7 touchscreen polling path to observe it.
                if (touch_frames_held < 2)
                    touch_release_pending = true;
                else
                    set_touch_from_mouse(event.button.x, event.button.y, false,
                                         touch_mapping);
            }
            if (event.type == SDL_MOUSEMOTION && mouse_down &&
                event.motion.windowID == presentation.window_ids[1])
                set_touch_from_mouse(event.motion.x, event.motion.y, true,
                                     touch_mapping);
            if (event.type == SDL_MOUSEMOTION &&
                virtual_stylus_active() &&
                (event.motion.windowID == presentation.window_ids[0] ||
                 is_presentation_window(event.motion.windowID) ||
                 event.motion.windowID == 0)) {
                float stylus_dx = static_cast<float>(event.motion.xrel);
                float stylus_dy = static_cast<float>(event.motion.yrel);
                turn_stylus_delta(stylus_dx, stylus_dy);
                mph_virtual_x +=
                    stylus_dx * options.virtual_stylus.sensitivity * 0.01f;
                mph_virtual_y +=
                    stylus_dy * (256.0f / 192.0f) *
                    options.virtual_stylus.sensitivity * 0.01f;
                mph_virtual_x = std::clamp(mph_virtual_x, 0.0f, 255.0f);
                mph_virtual_y = std::clamp(mph_virtual_y, 0.0f, 191.0f);
            } else if (event.type == SDL_MOUSEMOTION &&
                relative_mouse.captured() &&
                (event.motion.windowID == presentation.window_ids[0] ||
                 (mph_prime_unified_window_focus &&
                  is_presentation_window(event.motion.windowID)) ||
                 event.motion.windowID == 0)) {
                const bool prime_virtual_stylus = mph_prime_active() &&
                    mph_prime_held[static_cast<size_t>(
                        MphPrimeAction::VirtualStylus)];
                if (prime_virtual_stylus) {
                    float stylus_dx = static_cast<float>(event.motion.xrel);
                    float stylus_dy = static_cast<float>(event.motion.yrel);
                    turn_stylus_delta(stylus_dx, stylus_dy);
                    mph_virtual_x += stylus_dx *
                        options.mph_virtual_stylus_sensitivity * 0.01f;
                    mph_virtual_y += stylus_dy * (256.0f / 192.0f) *
                        options.mph_virtual_stylus_sensitivity * 0.01f;
                    mph_virtual_x = std::clamp(mph_virtual_x, 0.0f, 255.0f);
                    mph_virtual_y = std::clamp(mph_virtual_y, 0.0f, 191.0f);
                } else if (options.relative_mouse_direct_aim) {
                    relative_delta_x += event.motion.xrel;
                    relative_delta_y += event.motion.yrel;
                } else {
                    float touch_dx = static_cast<float>(event.motion.xrel);
                    float touch_dy = static_cast<float>(event.motion.yrel);
                    turn_stylus_delta(touch_dx, touch_dy);
                    if (relative_mouse.move(static_cast<int32_t>(touch_dx),
                                            static_cast<int32_t>(touch_dy)))
                        nds_set_touch(relative_mouse.x(), relative_mouse.y(),
                                      true);
                }
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_MOUSE_LEAVE) &&
                mouse_down &&
                event.window.windowID == presentation.window_ids[1]) {
                mouse_down = false;
                if (touch_frames_held < 2)
                    touch_release_pending = true;
                else
                    nds_set_touch(0, 0, false);
            }
        }
        if (focus_release_pending) {
            if (!any_presentation_window_focused()) {
                release_relative_mouse();
                clear_tab_turbo();
            }
            focus_release_pending = false;
        }

        // ── Gamepad dual-stick poll (once per shown frame) ───────────────
        mph_pad_frame_x = 0;
        mph_pad_frame_y = 0;
        if (capture_until && SDL_GetPerformanceCounter() >= capture_until) end_capture();
        if (pad_style() != shown_pad_style) refresh_bindings();
        if (screenshot_wanted) {
            screenshot_wanted = false;
            if (!runtime_menu_open()) take_screenshot();
        }
        if (controller || g_debug_pad.used) {
            auto axis = [&](int index) {
                const float debug = g_debug_pad.axis[index];
                return debug != 0.0f || !controller
                    ? debug
                    : SDL_GameControllerGetAxis(
                          controller,
                          static_cast<decltype(SDL_CONTROLLER_AXIS_LEFTX)>(index)) / 32767.0f;
            };
            // Left stick -> D-pad, with hysteresis so a stick resting near
            // a threshold never flickers a direction.
            float lx = axis(0), ly = axis(1);
            const bool menu_open = runtime_menu_open();
            // Triggers and stick directions as buttons (the left stick is
            // the D-pad's unless something is bound to it).
            bool axis_changed = false;
            for (int code = 100; code < NdsInputActions::kPadCodes; ++code) {
                const float value = axis((code - 100) / 2) * ((code & 1) ? 1.0f : -1.0f);
                const bool now = value > (pad_axis_held[code] ? 0.35f : 0.5f);
                if (now == pad_axis_held[code]) continue;
                pad_axis_held[code] = now;
                if (now) set_pad_in_use(true);
                if (menu_open) {
                    if (now && code >= 104) capture_input(code, true);
                    continue;
                }
                if (virtual_stylus_active() || mph_prime_controls_available) continue;
                axis_changed |= actions.pad(code, now);
            }
            if (axis_changed) sync_actions();

            // The pointer: where the title is played with the stylus, or as
            // the player asks.
            const int wanted = nds_title_plugin_pad_pointer();
            if (wanted != pointer_wanted) {
                pointer_flip = false;
                pointer_called = 0;
            }
            pointer_wanted = wanted;
            bool pointer_due = wanted != NDS_POINTER_NONE;
            if (wanted == NDS_POINTER_ON_DEMAND) {
                const uint64_t now = SDL_GetPerformanceCounter();
                if (std::hypot(axis(2), axis(3)) > 0.3f) pointer_called = now;
                else if (std::hypot(lx, ly) > 0.5f ||
                         (actions.ds_keys(true) & 0xF0u) ||
                         now - pointer_called > 5 * frequency)
                    pointer_called = 0;
                pointer_due = pointer_called != 0;
            }
            const bool pointer = pad_in_use && !menu_open && !presentation.separate &&
                                 !virtual_stylus_active() && !mph_prime_controls_available &&
                                 pointer_due != pointer_flip;
            const uint64_t ticks = SDL_GetPerformanceCounter();
            const float seconds = std::min(
                0.05f, static_cast<float>(ticks - pointer_ticks) / static_cast<float>(frequency));
            pointer_ticks = ticks;
            PadPointer& pp = g_pad_pointer;
            if (pointer != pp.on) {
                pp.on = pointer;
                // It starts in the middle of the touch screen.
                if (pointer) pp.x = pp.y = -1.0f;
                actions.set_pad_pointer(pointer);
                if (!pointer && pp.down) {
                    push_pointer(presentation.window_ids[0], pp.x, pp.y, 0, true);
                    pp.down = false;
                }
                sync_actions();
            }
            if (pointer) {
                int ww = 0, wh = 0;
                render_output_size(presentation.renderers[0], &ww, &wh);
                float px = axis(2), py = axis(3);
                if (wanted == NDS_POINTER_BOTH_STICKS) {
                    px += lx;
                    py += ly;
                    // The D-pad too, slower: to settle on something small.
                    if (lx == 0.0f && ly == 0.0f) {
                        const uint16_t dpad = controller_pressed;
                        px += 0.45f * ((dpad >> 4 & 1) - (dpad >> 5 & 1));
                        py += 0.45f * ((dpad >> 7 & 1) - (dpad >> 6 & 1));
                    }
                    lx = ly = 0.0f;
                }
                const float m = std::min(1.0f, std::sqrt(px * px + py * py));
                const bool placed = pp.x >= 0 && pp.x < ww && pp.y >= 0 && pp.y < wh;
                if (!placed) {
                    const bool own = nds_title_plugin_presented();
                    float sum_x = 0.0f, sum_y = 0.0f;
                    int hits = 0;
                    for (int gy = 0; gy < 24; ++gy)
                        for (int gx = 0; gx < 32; ++gx) {
                            const float wx = (gx + 0.5f) * ww / 32, wy = (gy + 0.5f) * wh / 24;
                            float cx = wx, cy = wy;
                            uint16_t tx = 0, ty = 0;
                            if (!own)
                                nds_window_point_to_canvas(presentation.canvases[0], ww, wh, ww,
                                                           wh, wx, wy, &cx, &cy);
                            if (!canvas_to_touch(cx, cy, touch_mapping, &tx, &ty)) continue;
                            sum_x += wx;
                            sum_y += wy;
                            ++hits;
                        }
                    pp.x = hits ? sum_x / hits : ww * 0.5f;
                    pp.y = hits ? sum_y / hits : wh * 0.5f;
                }
                if (m > 0.18f || !placed) {
                    if (m > 0.18f) {
                        const float t = (m - 0.18f) / 0.82f;
                        const float rate = (0.25f * t + 0.75f * t * t * t) * wh * seconds /
                                           std::sqrt(px * px + py * py);
                        pp.x = std::clamp(pp.x + px * rate, 0.0f, ww - 1.0f);
                        pp.y = std::clamp(pp.y + py * rate, 0.0f, wh - 1.0f);
                    }
                    push_pointer(presentation.window_ids[0], pp.x, pp.y, -1, true);
                }
                const bool click = actions.host_held(NdsHostAction::PointerClick);
                if (click != pp.down) {
                    pp.down = click;
                    push_pointer(presentation.window_ids[0], pp.x, pp.y, click ? 1 : 0, true);
                }
            }
            if (menu_open) {
                if (stick_pressed != 0) {
                    stick_pressed = 0;
                    publish_keys();
                }
                bool have_stick_input = false;
                RecompRuntimeUiInput stick_input =
                    RECOMP_RUNTIME_UI_INPUT_DOWN;
                const float ax = std::fabs(lx);
                const float ay = std::fabs(ly);
                if (std::max(ax, ay) > 0.5f) {
                    have_stick_input = true;
                    if (ax > ay)
                        stick_input = lx > 0.0f
                            ? RECOMP_RUNTIME_UI_INPUT_RIGHT
                            : RECOMP_RUNTIME_UI_INPUT_LEFT;
                    else
                        stick_input = ly > 0.0f
                            ? RECOMP_RUNTIME_UI_INPUT_DOWN
                            : RECOMP_RUNTIME_UI_INPUT_UP;
                }
                if (have_stick_input) {
                    const bool same = runtime_stick_held &&
                                      runtime_stick_input == stick_input;
                    if (!same) {
                        runtime_stick_held = true;
                        runtime_stick_input = stick_input;
                        runtime_stick_frames = 0;
                        if (host_menu_open()) g_host_menu->set_pad(true);
                        runtime_menu_input(stick_input, true, false);
                        finish_runtime_menu_input(true);
                    } else if (++runtime_stick_frames >= 18 &&
                               ((runtime_stick_frames - 18) % 5) == 0) {
                        runtime_menu_input(stick_input, true, true);
                        finish_runtime_menu_input(true);
                    }
                } else {
                    runtime_stick_held = false;
                    runtime_stick_frames = 0;
                }
            } else {
                runtime_stick_held = false;
                runtime_stick_frames = 0;
                auto stick_dir = [&](float value, uint16_t bit, bool positive) {
                    const float v = positive ? value : -value;
                    const bool held = (stick_pressed & bit) != 0;
                    const bool next = v > (held ? 0.35f : 0.5f);
                    if (next != held) {
                        if (next) stick_pressed |= bit;
                        else stick_pressed &= static_cast<uint16_t>(~bit);
                        publish_keys();
                    }
                };
                stick_dir(lx, 1u << 4, true);    // Right
                stick_dir(lx, 1u << 5, false);   // Left
                stick_dir(ly, 1u << 6, false);   // Up (SDL Y axis points down)
                stick_dir(ly, 1u << 7, true);    // Down
            }
            if (nds_title_plugin_active()) {
                // Both sticks as vectors: a radial dead zone, rescaled so
                // the live range starts at 0.
                auto dead_zone = [](float x, float y, float* ox, float* oy) {
                    constexpr float kDead = 0.2f;
                    const float m = std::sqrt(x * x + y * y);
                    if (m <= kDead) {
                        *ox = *oy = 0.0f;
                        return;
                    }
                    const float scale =
                        std::min(1.0f, (m - kDead) / (1.0f - kDead)) / m;
                    *ox = x * scale;
                    *oy = y * scale;
                };
                float sx[2] = {}, sy[2] = {};
                if (!menu_open) {
                    dead_zone(lx, ly, &sx[0], &sy[0]);
                    if (!g_pad_pointer.on) dead_zone(axis(2), axis(3), &sx[1], &sy[1]);
                }
                nds_title_plugin_latch_sticks(sx[0], sy[0], sx[1], sy[1]);
            }

            if (!menu_open && virtual_stylus_available) {
                const float rx = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f;
                const float ry = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
                const bool trigger_right = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 9830;
                const bool trigger_left = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 9830;
                if (trigger_right != virtual_stylus_pad_trigger_right_held) {
                    virtual_stylus_pad_trigger_right_held = trigger_right;
                    process_virtual_stylus_pad(MphPadInputKind::TriggerRight,
                                              SDL_CONTROLLER_BUTTON_INVALID,
                                              trigger_right);
                }
                if (trigger_left != virtual_stylus_pad_trigger_left_held) {
                    virtual_stylus_pad_trigger_left_held = trigger_left;
                    process_virtual_stylus_pad(MphPadInputKind::TriggerLeft,
                                              SDL_CONTROLLER_BUTTON_INVALID,
                                              trigger_left);
                }
                const float mag = std::sqrt(rx * rx + ry * ry);
                constexpr float kVirtualStylusDeadzone = 0.25f;
                if (virtual_stylus_active() && mag > kVirtualStylusDeadzone) {
                    const float curved =
                        (mag - kVirtualStylusDeadzone) /
                        (1.0f - kVirtualStylusDeadzone);
                    const float rate = curved * curved * 5.0f *
                        (options.virtual_stylus.pad_sensitivity / 100.0f) /
                        mag;
                    float stick_dx = rx * rate;
                    float stick_dy = ry * rate;
                    turn_stylus_delta(stick_dx, stick_dy);
                    virtual_stylus_pad_rem_x += stick_dx;
                    virtual_stylus_pad_rem_y += stick_dy * (256.0f / 192.0f);
                    const int32_t pad_x =
                        static_cast<int32_t>(virtual_stylus_pad_rem_x);
                    const int32_t pad_y =
                        static_cast<int32_t>(virtual_stylus_pad_rem_y);
                    virtual_stylus_pad_rem_x -= static_cast<float>(pad_x);
                    virtual_stylus_pad_rem_y -= static_cast<float>(pad_y);
                    mph_virtual_x = std::clamp(
                        mph_virtual_x + static_cast<float>(pad_x),
                        0.0f, 255.0f);
                    mph_virtual_y = std::clamp(
                        mph_virtual_y + static_cast<float>(pad_y),
                        0.0f, 191.0f);
                }
            }

            if (!menu_open && mph_prime_controls_available) {
                // Right stick -> camera aim; triggers act as bindable
                // pseudo-buttons (defaults: RT shoot, LT scan-fire).
                const float rx = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f;
                const float ry = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
                const bool trigger_right = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 9830;
                const bool trigger_left = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 9830;
                if (trigger_right != mph_pad_trigger_right_held) {
                    mph_pad_trigger_right_held = trigger_right;
                    process_mph_prime_pad(MphPadInputKind::TriggerRight,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          trigger_right);
                }
                if (trigger_left != mph_pad_trigger_left_held) {
                    mph_pad_trigger_left_held = trigger_left;
                    process_mph_prime_pad(MphPadInputKind::TriggerLeft,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          trigger_left);
                }
                const float mag = std::sqrt(rx * rx + ry * ry);
                constexpr float kDeadzone = 0.25f;
                const bool aiming = mag > kDeadzone;
                if (aiming || trigger_right || trigger_left) {
                    mph_pad_idle_frames = 0;
                    if (!mph_prime_pad_engaged) {
                        mph_prime_pad_engaged = true;
                        std::fprintf(stderr,
                            "[sdl] MPH pad aim engaged (right stick / "
                            "triggers); idles out when released\n");
                    }
                } else if (mph_prime_pad_engaged &&
                           !relative_mouse.captured() &&
                           ++mph_pad_idle_frames > 45) {
                    mph_prime_pad_engaged = false;
                    nds_set_touch(0, 0, false);
                }
                if (aiming && mph_prime_pad_engaged) {
                    // Square-law response: fine aim near center, a full
                    // deflection turns at the built-in rate scaled by the
                    // pad sensitivity. Y keeps the mouse path's 150% scale
                    // and follows the same invert option.
                    const float curved =
                        (mag - kDeadzone) / (1.0f - kDeadzone);
                    const float rate = curved * curved * 5.0f *
                        (options.mph_pad_aim_sensitivity / 100.0f) / mag;
                    mph_pad_aim_rem_x += rx * rate;
                    mph_pad_aim_rem_y += ry * rate * 1.5f *
                        (options.relative_mouse_invert_y ? -1.0f : 1.0f);
                    mph_pad_frame_x =
                        static_cast<int32_t>(mph_pad_aim_rem_x);
                    mph_pad_frame_y =
                        static_cast<int32_t>(mph_pad_aim_rem_y);
                    mph_pad_aim_rem_x -= static_cast<float>(mph_pad_frame_x);
                    mph_pad_aim_rem_y -= static_cast<float>(mph_pad_frame_y);
                }
            }
        } else {
            runtime_stick_held = false;
            runtime_stick_frames = 0;
            if (stick_pressed != 0) {
                stick_pressed = 0;
                publish_keys();
            }
            if (mph_pad_trigger_right_held) {
                mph_pad_trigger_right_held = false;
                process_mph_prime_pad(MphPadInputKind::TriggerRight,
                                      SDL_CONTROLLER_BUTTON_INVALID, false);
            }
            if (mph_pad_trigger_left_held) {
                mph_pad_trigger_left_held = false;
                process_mph_prime_pad(MphPadInputKind::TriggerLeft,
                                      SDL_CONTROLLER_BUTTON_INVALID, false);
            }
            if (virtual_stylus_pad_trigger_right_held) {
                virtual_stylus_pad_trigger_right_held = false;
                process_virtual_stylus_pad(MphPadInputKind::TriggerRight,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          false);
            }
            if (virtual_stylus_pad_trigger_left_held) {
                virtual_stylus_pad_trigger_left_held = false;
                process_virtual_stylus_pad(MphPadInputKind::TriggerLeft,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          false);
            }
            if (mph_prime_pad_engaged) {
                mph_prime_pad_engaged = false;
                if (!relative_mouse.captured()) nds_set_touch(0, 0, false);
            }
            if (virtual_stylus_pad_held) clear_virtual_stylus();
        }

        const bool mph_prime_is_active = mph_prime_active();
        const bool mph_prime_virtual_stylus = mph_prime_is_active &&
            mph_prime_held[static_cast<size_t>(
                MphPrimeAction::VirtualStylus)];
        const bool generic_virtual_stylus = virtual_stylus_active();

        const bool turbo_want = turbo_pressed || nds_debug_turbo() ||
                                nds_title_plugin_fast_forward();
        if (turbo_want != turbo_active) {
            turbo_active = turbo_want;
            if (audio) {
                pause_audio(audio, true);
                clear_audio_queue(audio, audio_queue);
                audio_queue.started.store(false, std::memory_order_relaxed);
            }
            audio_started = false;
            audio_start_threshold = kAudioQueueFrames;
            audio_pace_floor = audio_start_threshold;
            audio_min_queue = std::numeric_limits<uint32_t>::max();
            audio_max_queue = 0;
            std::fprintf(stderr, "[sdl] turbo %s\n",
                         turbo_active ? "on" : "off");
        }

        if ((relative_mouse.captured() || mph_prime_pad_engaged) &&
            options.relative_mouse_direct_aim &&
            !mph_prime_virtual_stylus &&
            (relative_delta_x != 0 || relative_delta_y != 0 ||
             mph_pad_frame_x != 0 || mph_pad_frame_y != 0)) {
            // AMHE0 consumes signed per-frame aim deltas. Keep the native
            // stylus held at center, but feed motion through those title-owned
            // fields so turning never stops at a virtual touchscreen edge.
            // The pad's right-stick contribution is pre-scaled and merges
            // with the mouse counts here because the title fields are
            // OVERWRITTEN per frame, not accumulated.
            const NdsRelativeMouseDelta delta =
                nds_scale_relative_mouse_delta(
                    relative_delta_x, relative_delta_y,
                    options.relative_mouse_sensitivity,
                    options.relative_mouse_invert_y, 150);
            const int32_t final_x = delta.x + mph_pad_frame_x;
            const int32_t final_y = delta.y + mph_pad_frame_y;
            if (nds_title_patches_apply_mph_mouse_delta(final_x, final_y)) {
                ++relative_direct_writes;
                if (mph_pad_frame_x != 0 || mph_pad_frame_y != 0)
                    ++mph_pad_aim_writes;
            }
            relative_delta_x = 0;
            relative_delta_y = 0;
        }
        if (generic_virtual_stylus) {
            nds_set_touch(static_cast<uint16_t>(std::lround(mph_virtual_x)),
                          static_cast<uint16_t>(std::lround(mph_virtual_y)),
                          virtual_stylus_tap_held);
        } else if (mph_prime_is_active) {
            if (mph_touch_sequence.active()) {
                mph_touch_sequence.tick();
            } else if (mph_prime_virtual_stylus) {
                const bool touch_down =
                    mph_prime_held[static_cast<size_t>(
                        MphPrimeAction::Shoot)] ||
                    mph_prime_held[static_cast<size_t>(
                        MphPrimeAction::ScanShoot)];
                nds_set_touch(
                    static_cast<uint16_t>(std::lround(mph_virtual_x)),
                    static_cast<uint16_t>(std::lround(mph_virtual_y)),
                    touch_down);
            } else {
                if (nds_title_patches_mph_should_release_touch_for_morph_boost(
                        mph_prime_held[static_cast<size_t>(
                            MphPrimeAction::BoostZoom)]))
                    nds_set_touch(0, 0, false);
                else
                    nds_set_touch(128, 96, true);
            }
        }
        if (g_capture.opt.enabled) {
            // Scripted input only: replaces whatever the (absent) desktop sent.
            g_capture_frame = static_cast<long>(shown_frames) + 1;
            const NdsCapture::Input scripted = g_capture.input_for(g_capture_frame);
            nds_set_key_mask(static_cast<uint16_t>(0x0FFFu & ~scripted.keys));
            nds_set_touch(static_cast<uint16_t>(scripted.tx),
                          static_cast<uint16_t>(scripted.ty), scripted.touch);
            if (scripted.aim_x || scripted.aim_y)
                nds_title_patches_apply_mph_mouse_delta(scripted.aim_x, scripted.aim_y);
        }
        publish_input_debug();

        presented_virtual_stylus=mph_prime_virtual_stylus||generic_virtual_stylus;
        // Quit/control requests are resolved while the producer is joined.
        // Never start another guest transaction after SDL_QUIT/window close.
        if (!running) break;
        const bool menu_preview = host_menu_open() && !g_frontend_paused &&
                                  runtime_menu_state.preview_frames > 0;
        if (menu_preview) --runtime_menu_state.preview_frames;
        if (g_frontend_paused || (host_menu_open() && !menu_preview)) {
            // SDL events (including F-slot load/save) and the TCP pump remain
            // active. Re-present the joined current image so resize/expose and
            // state loads work while both guest CPUs/device clocks are frozen.
            if(!present_current()){compute_failed=true;break;}
#if NDS_STANDARD_REVIEW
            standard_review.presented();
#endif
            wait_host_frame();
            continue;
        }
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if(nds_survivor_host_enabled()) {
            nds_gpu2d_set_survivor_widths(
                presentation.screen_widths[0],presentation.screen_widths[1]);
        }
#endif
        const uint64_t phase0 = SDL_GetPerformanceCounter();
        uint64_t latency_cycles_emu = latency_trace ? nds_frontend_latency::cycles() : 0;
        uint64_t worker_emu_begin=phase0, worker_emu_end=phase0;
        uint64_t frame_work_ticks=0;
        bool producer_pending=false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        OwnedPresentationFrame* presented=nullptr;
        int building_slot=-1;
        if (cpu_handoff) {
            if (completed_slot>=0 &&
                (owned_frames[completed_slot].audio_epoch!=nds_spu_presentation_epoch() ||
                 owned_frames[completed_slot].digest_epoch!=g_frame_digest_epoch ||
                 owned_frames[completed_slot].gl.scale!=nds_gpu3d_internal_scale()))
                completed_slot=-1;
            building_slot=completed_slot<0 ? 0 : 1-completed_slot;
            auto& packet=owned_frames[building_slot];
            packet.job=++produced_jobs; packet.digest_epoch=g_frame_digest_epoch;
            cpu_handoff->Start([&,building_slot] {
                // SDL changes the CALLING thread's priority. Do not assume the
                // main thread's existing HIGH setting is inherited by pthreads.
                if (!producer_priority_initialized) {
                    if (!sdl_set_thread_priority_high())
                        std::fprintf(stderr,"[sdl] CPU producer priority unchanged: %s\n",SDL_GetError());
                    producer_priority_initialized=true;
                }
                auto& output=owned_frames[building_slot];
                output.emu_begin=SDL_GetPerformanceCounter();
                output.cycles_begin=latency_trace ? nds_frontend_latency::cycles() : 0;
                const uint64_t now=scheduler_system_timestamp();
                const uint64_t end=(now/kSystemCyclesPerFrame+1u)*kSystemCyclesPerFrame;
                while (scheduler_system_timestamp()<end &&
                       !(scheduler_cpu_terminal_halted(0) && scheduler_cpu_terminal_halted(1)))
                    scheduler_run_round();
                output.cycles_end=latency_trace ? nds_frontend_latency::cycles() : 0;
                nds_headroom_stage(NDS_HEADROOM_OTHER);
                output.emu_end=SDL_GetPerformanceCounter();
                output.Capture(options,presentation.gl_top);
            });
            producer_pending=true;
            if (completed_slot<0) {
                try { cpu_handoff->Join(); }
                catch (const std::exception& e) {
                    std::fprintf(stderr,"[sdl] CPU producer failed: %s\n",e.what());
                    compute_failed=true; running=false; break;
                }
                producer_pending=false; completed_slot=building_slot;
                // Prime one completed packet without displaying it twice. The
                // next loop samples controls for the next CPU frame, then
                // presents this completed job while that producer runs.
                if (!packet.valid) {
                    compute_failed=!packet.powered_off; running=false; break;
                }
                if (mouse_down || touch_release_pending) ++touch_frames_held;
                if (touch_release_pending && touch_frames_held>=2) {
                    nds_set_touch(0,0,false); touch_release_pending=false;
                }
                continue;
            }
            presented=&owned_frames[completed_slot];
            if (!presented->valid) {
                compute_failed=!presented->powered_off; running=false; break;
            }
        } else
#endif
        {
            const uint64_t now = scheduler_system_timestamp();
            const uint64_t next_frame =
                (now / kSystemCyclesPerFrame + 1u) * kSystemCyclesPerFrame;
            while (running && scheduler_system_timestamp() < next_frame &&
                   !(scheduler_cpu_terminal_halted(0) && scheduler_cpu_terminal_halted(1)))
                scheduler_run_round();
            nds_headroom_stage(NDS_HEADROOM_OTHER);
        }
        // A real DS power-off is an application lifecycle request, not a
        // debuggable terminal halt. Leave before presenting the powered-down
        // black framebuffer; main() performs durable state flushes.
        if (!cpu_handoff && nds_powered_off()) {
            std::fprintf(stderr,
                         "[sdl] guest requested power-off; closing\n");
            running = false;
            break;
        }
        uint64_t frame_emu_ticks = 0;
        {
            frame_emu_ticks = cpu_handoff ? 0 : SDL_GetPerformanceCounter() - phase0;
            phase_emu_ticks += frame_emu_ticks;
            if (frame_emu_ticks > max_emu_ticks) {
                max_emu_ticks = frame_emu_ticks;
                max_emu_frame = shown_frames;
            }
            if (frame_emu_ticks * 1000u > frequency * 32u)
                ++slow_frames_32ms;
        }
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (!cpu_handoff && nds_gpu3d_compute_runtime_failed()) {
            compute_failed = true;
            running = false;
            break;
        }
#endif
        {
            const uint64_t seen =
                audio_queue.underruns.load(std::memory_order_relaxed);
            if (seen != last_underruns_seen) {
                if (!last_underruns_seen) first_underrun_frame = shown_frames;
                last_underrun_frame = shown_frames;
                last_underruns_seen = seen;
            }
        }

        if (mouse_down || touch_release_pending)
            ++touch_frames_held;
        if (!cpu_handoff && touch_release_pending && touch_frames_held >= 2) {
            nds_set_touch(0, 0, false);
            touch_release_pending = false;
        }

        const uint64_t phase1 = SDL_GetPerformanceCounter();
        uint64_t latency_cycles_present = latency_trace ? nds_frontend_latency::cycles() : 0;
        const uint32_t* native_top=nullptr;
        const uint32_t* top_pixels=nullptr;
        const uint32_t* bottom_pixels=nullptr;
        uint16_t top_width=256,bottom_width=256;
        const uint64_t adaptive_start=SDL_GetPerformanceCounter();
        bool direct_present=false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        const auto* survivor_frame=cpu_handoff?presented->gl.survivors:
            nds_survivor_host_enabled()?nds_gpu2d_survivor_current():nullptr;
        if(survivor_frame) {
            native_top=survivor_frame->native_base[0];top_pixels=native_top;
            bottom_pixels=survivor_frame->native_base[1];
            top_width=survivor_frame->widths[0];bottom_width=survivor_frame->widths[1];
            direct_present=true;
            if(frame_digest_enabled()||g_black_band.enabled) {
                native_top=nds_survivor_host_read(survivor_frame,0,false,nullptr);
                if(frame_digest_enabled()) {
                    top_pixels=native_top;
                    bottom_pixels=nds_survivor_host_read(survivor_frame,1,true,&bottom_width);
                }
                observe_top_black_bands(native_top,shown_frames,
                    cpu_handoff?presented->system_timestamp:scheduler_system_timestamp());
            }
            phase_adaptive_ticks+=SDL_GetPerformanceCounter()-adaptive_start;
        } else if (cpu_handoff) {
            native_top=presented->native_top.data();
            top_pixels=presented->pixels[0].data(); bottom_pixels=presented->pixels[1].data();
            top_width=presented->widths[0]; bottom_width=presented->widths[1];
            direct_present=presented->direct;
            phase_adaptive_ticks+=presented->adaptive_ticks;
            observe_top_black_bands(native_top,shown_frames,presented->system_timestamp);
        } else
#endif
        {
            native_top=nds_gpu2d_framebuffer(0);
            top_pixels=native_top; bottom_pixels=nds_gpu2d_framebuffer(1);
            nds_gpu2d_invalidate_hd_frame();
            const bool native_hd=presentation.gl_top && nds_gpu3d_internal_scale()>1u &&
                                 nds_gpu3d_output_width()==256u;
            direct_present=nds_gpu2d_direct_present_frame_active();
            if (((options.adaptive_screens & NDS_ADAPTIVE_TOP) || native_hd) && !direct_present)
                top_pixels=nds_gpu2d_adaptive_framebuffer(0,&top_width);
            else if (direct_present) top_width=nds_gpu3d_output_width();
            if (options.adaptive_screens & NDS_ADAPTIVE_BOTTOM)
                bottom_pixels=nds_gpu2d_adaptive_framebuffer(1,&bottom_width);
            phase_adaptive_ticks+=SDL_GetPerformanceCounter()-adaptive_start;
            observe_top_black_bands(native_top,shown_frames);
        }
        // At most ONE synthetic frame, presented ahead of the real one, so
        // the visible order stays real(N-1), blend(N-1,N), real(N). No
        // scheduler round, no input sampling, no audio production happens
        // here: this only re-presents pixels that already exist. The direct
        // presenter is excluded above; direct-present frames are excluded
        // again per frame because their top surface lives on the GPU.
        if (interpolation_active && blend_cache.valid && !turbo_active &&
            !direct_present &&
            blend_cache.widths[0] == top_width &&
            blend_cache.widths[1] == bottom_width && audio_started &&
            audio_queue_count(audio, audio_queue) >
                kInterpolationAudioFloorFrames) {
            blend_half(blend_cache.previous[0].data(), top_pixels,
                       blend_cache.blended[0].data(),
                       blend_cache.previous[0].size());
            blend_half(blend_cache.previous[1].data(), bottom_pixels,
                       blend_cache.blended[1].data(),
                       blend_cache.previous[1].size());
            const PresentationTicks synthetic_ticks = present_screens(
                presentation, blend_cache.blended[0].data(), top_width,
                blend_cache.blended[1].data(), bottom_width,
                runtime_ui,
                mph_prime_virtual_stylus || generic_virtual_stylus,
                mph_virtual_x, mph_virtual_y,
                savestate_notice.empty() ? nullptr : savestate_notice.c_str());
            if (!synthetic_ticks.ok) {
                compute_failed = true;
                running = false;
                break;
            }
            phase_upload_ticks += synthetic_ticks.upload;
            phase_draw_ticks += synthetic_ticks.draw;
            phase_swap_ticks += synthetic_ticks.swap;
            // phase_present_ticks is measured from phase1, which already
            // encloses this block; only the sub-counters need folding in.
            ++synthetic_presents;
            // Events are still consumed at exactly one point, the top of the
            // loop, so input keeps its DS-frame sampling cadence. Pumping
            // here only keeps the OS message queue from backing up across the
            // extra present.
            SDL_PumpEvents();
        }
        const PresentationTicks presentation_ticks = present_screens(
            presentation, top_pixels, top_width,
            bottom_pixels, bottom_width,
            runtime_ui,
            mph_prime_virtual_stylus || generic_virtual_stylus,
            mph_virtual_x, mph_virtual_y,
            savestate_notice.empty() ? nullptr : savestate_notice.c_str()
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            ,cpu_handoff ? &presented->gl : nullptr
#endif
            );
        const uint64_t presentation_end=SDL_GetPerformanceCounter();
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (cpu_handoff) {
            if (producer_pending) {
                try { cpu_handoff->Join(); }
                catch (const std::exception& e) {
                    std::fprintf(stderr,"[sdl] CPU producer failed: %s\n",e.what());
                    compute_failed=true; running=false; break;
                }
                producer_pending=false; completed_slot=building_slot;
            }
            const auto& produced=owned_frames[building_slot];
            const auto& handoff_timing=cpu_handoff->LastTiming();
            frame_work_ticks=std::max(presentation_end,handoff_timing.end)-phase0;
            const auto overlap_begin=std::max(phase1,handoff_timing.begin);
            const auto prefix_end=handoff_timing.first_request
                ? handoff_timing.first_request : handoff_timing.end;
            const auto overlap_end=std::min(presentation_end,prefix_end);
            const auto overlap=overlap_end>overlap_begin ? overlap_end-overlap_begin : 0;
            g_live_stats.cpu_render_handoff=1;
            g_live_stats.cpu_frames_produced=produced.job;
            g_live_stats.presented_job=presented->job;
            g_live_stats.presented_system_timestamp=presented->system_timestamp;
            g_live_stats.cpu_worker_cycles+=handoff_timing.cycles_end-handoff_timing.cycles_begin;
            g_live_stats.cpu_main_requests+=handoff_timing.main_requests;
            g_live_stats.cpu_overlap_ticks+=overlap;
            if (overlap) ++g_live_stats.cpu_overlap_frames;
            g_live_stats.cpu_prefix_cycles+=(handoff_timing.first_request
                ? handoff_timing.cycles_first_request : handoff_timing.cycles_end)
                -handoff_timing.cycles_begin;
            worker_emu_begin=produced.emu_begin; worker_emu_end=produced.emu_end;
            latency_cycles_emu=produced.cycles_begin; latency_cycles_present=produced.cycles_end;
            frame_emu_ticks=worker_emu_end-worker_emu_begin;
            phase_emu_ticks+=frame_emu_ticks;
            if (frame_emu_ticks>max_emu_ticks) { max_emu_ticks=frame_emu_ticks; max_emu_frame=shown_frames; }
            if (frame_emu_ticks*1000u>frequency*32u) ++slow_frames_32ms;
            if (!produced.valid || nds_gpu3d_compute_runtime_failed()) {
                compute_failed=!produced.powered_off; running=false; break;
            }
            if (touch_release_pending && touch_frames_held>=2) {
                nds_set_touch(0,0,false); touch_release_pending=false;
            }
        }
#endif
        if (!presentation_ticks.ok) {
            std::fprintf(stderr,"[sdl] screen presentation failed\n");
            compute_failed = true;
            running = false;
            break;
        }
        if (g_capture.opt.enabled)
            g_capture.frame(g_capture_frame, top_pixels, top_width,
                            bottom_pixels, bottom_width);
        phase_upload_ticks += presentation_ticks.upload;
        phase_draw_ticks += presentation_ticks.draw;
        phase_swap_ticks += presentation_ticks.swap;
        // Digest the exact surfaces the presenter was handed, after the
        // present so the hash cost is never inside a measured present phase.
        record_frame_digest(shown_frames, top_pixels, top_width,
                            bottom_pixels, bottom_width,
                            direct_present
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                            ,cpu_handoff && presented->gl.has_hd ? &presented->gl.hd : nullptr,
                            bool(cpu_handoff)
#endif
                            );
        if (interpolation_active &&
            !direct_present) {
            cache_presented_frame(blend_cache, 0, top_pixels, top_width);
            cache_presented_frame(blend_cache, 1, bottom_pixels, bottom_width);
            blend_cache.valid = true;
        } else {
            blend_cache.valid = false;
        }
        phase_present_ticks += presentation_end - phase1;
        if (audio && audio_started) {
            const uint32_t queued = audio_queue_count(audio, audio_queue);
            audio_min_queue = std::min(audio_min_queue, queued);
        }
        const uint64_t phase2 = SDL_GetPerformanceCounter();
        const uint64_t latency_cycles_drain = latency_trace ? nds_frontend_latency::cycles() : 0;
        // Glide: after the prebuffered start, the pacing allowance decays a
        // fixed step per frame from the prebuffer level down to the steady
        // 63 ms target, shedding the extra startup latency over a couple of
        // seconds without ever forcing the queue down during a slow stretch.
        constexpr uint32_t kGlideStepFrames = 300;
        if (audio_pace_floor > kAudioQueueFrames + kGlideStepFrames)
            audio_pace_floor -= kGlideStepFrames;
        else
            audio_pace_floor = kAudioQueueFrames;
        uint32_t queued = audio_queue_count(audio, audio_queue);
        const uint32_t latency_queue_before_drain = queued;
        if (turbo_active && !g_capture.opt.enabled) {
            if (!cpu_handoff) discard_spu_output();
        } else {
            queued = drain_audio(
                audio, audio_queue, audio_started, audio_pace_floor,
                audio_queue_error
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                ,cpu_handoff ? &presented->pcm : nullptr
#endif
                );
        }
        feed_host_mic(host_mic);
        const uint64_t frame_drain_ticks =
            SDL_GetPerformanceCounter() - phase2;
        phase_drain_ticks += frame_drain_ticks;
        audio_max_queue = std::max(audio_max_queue, queued);
        if (audio && !audio_started && !turbo_active &&
            queued >= audio_start_threshold) {
            // Opening paused and prebuffering avoids the guaranteed startup
            // underrun produced by unpausing an empty SDL queue.
            audio_queue.started.store(true, std::memory_order_relaxed);
            pause_audio(audio, false);
            audio_started = true;
            audio_min_queue = queued;
            audio_pace_floor = audio_start_threshold;
        }

        const uint64_t current_underruns =
            audio_queue.underruns.load(std::memory_order_relaxed);
        NdsGpu3dProfile current_gpu3d_profile{};
        nds_gpu3d_profile(&current_gpu3d_profile);
        // compute_readback_ns, not compute_map_ns: the latter only accumulates
        // under NDS_PROFILE_GPU, so it read zero in every normal run.
        const uint64_t frame_compute_map_ns =
            current_gpu3d_profile.compute_readback_ns >=
                    last_compute_readback_ns
                ? current_gpu3d_profile.compute_readback_ns -
                      last_compute_readback_ns
                : 0u;
        last_compute_readback_ns =
            current_gpu3d_profile.compute_readback_ns;

        ++shown_frames;
        if (g_capture.failed() ||
            (g_capture.opt.enabled && g_capture.opt.exit_at > 0 &&
             static_cast<long>(shown_frames) >= g_capture.opt.exit_at))
            running = false;
        ++fps_frames;
        g_live_stats.frames = shown_frames;
        g_live_stats.emu_ticks = phase_emu_ticks;
        g_live_stats.present_ticks = phase_present_ticks;
        g_live_stats.adaptive_ticks = phase_adaptive_ticks;
        g_live_stats.upload_ticks = phase_upload_ticks;
        g_live_stats.draw_ticks = phase_draw_ticks;
        g_live_stats.swap_ticks = phase_swap_ticks;
        g_live_stats.drain_ticks = phase_drain_ticks;
        g_live_stats.underruns = current_underruns;
        g_live_stats.real_presents = shown_frames;
        g_live_stats.synthetic_presents = synthetic_presents;
        const uint64_t counter = SDL_GetPerformanceCounter();
        if (latency_trace)
            nds_frontend_latency::frame({shown_frames, latency_loop,
                cpu_handoff ? worker_emu_begin : phase0,
                cpu_handoff ? worker_emu_end : phase0 + frame_emu_ticks, phase1, presentation_end,
                phase2 + frame_drain_ticks, counter, latency_cycles_loop,
                latency_cycles_emu, latency_cycles_present, latency_cycles_drain,
                nds_frontend_latency::cycles(), latency_queue_begin,
                latency_queue_before_drain, queued, current_underruns,
                phase_adaptive_ticks - latency_adaptive_before,
                presentation_ticks.upload, presentation_ticks.draw,
                presentation_ticks.swap, frame_compute_map_ns,
                audio_started ? 1u : 0u, presentation_ticks.pool_wait,
                presentation_ticks.gl_setup, presentation_ticks.gl_error,
                presentation_ticks.overlay, adaptive_start - phase1,
                keyboard_pressed, g_input_debug.published_key_mask,
                scheduler_system_timestamp(),g_live_stats.cpu_render_handoff,
                g_live_stats.cpu_frames_produced,g_live_stats.presented_job,
                g_live_stats.presented_system_timestamp,g_live_stats.cpu_overlap_ticks,
                g_live_stats.cpu_worker_cycles});
        record_frontend_pacing(counter, frame_emu_ticks, presentation_end - phase1,
                               frequency,frame_work_ticks);
        nds_headroom_field(shown_frames,1000.0*(counter-phase0)/frequency,
            1000.0*(cpu_handoff?worker_emu_end-worker_emu_begin:frame_emu_ticks)/frequency,
            1000.0*(presentation_end-phase1)/frequency,
            1000.0*std::max(frame_work_ticks,presentation_end-phase0)/frequency);
        if (!savestate_notice.empty() && counter >= savestate_notice_until)
            savestate_notice.clear();
        g_live_stats.now_ticks = counter;
        g_live_stats.freq = frequency;
        nds_diagnostics_maybe_write_performance_sample(g_live_stats);
        if (counter - fps_start >= frequency) {
            const double seconds = static_cast<double>(counter - fps_start) /
                                   static_cast<double>(frequency);
            const double fps = static_cast<double>(fps_frames) / seconds;
            const std::string fps_text =
                std::to_string(fps).substr(0, 4) + " FPS";
            const std::string top_title = !savestate_notice.empty()
                ? "ndsrecomp - " + savestate_notice
                : presentation.separate
                ? "ndsrecomp - Top Screen - " + fps_text
                : "ndsrecomp firmware preview - " + fps_text;
            SDL_SetWindowTitle(presentation.windows[0],
                               top_title.c_str());
            if (presentation.separate) {
                const std::string bottom_title =
                    "ndsrecomp - Bottom Screen - " + fps_text;
                SDL_SetWindowTitle(presentation.windows[1],
                                   bottom_title.c_str());
            }
            fps_frames = 0;
            fps_start = counter;
        }

        if (soak_frames && shown_frames >= soak_frames)
            running = false;
        if (selftest_menu && selftest_touch_up &&
            nds_event_counts().vblank9 >= 600)
            running = false;
        if (selftest_relative_mouse && relative_mouse_selftest_stage == 10)
            running = false;

        if (!audio && !turbo_active && !g_capture.opt.enabled)
            wait_host_frame();
        else if (scheduler_cpu_terminal_halted(0) &&
                 scheduler_cpu_terminal_halted(1))
            SDL_Delay(8);
    }

    if (cpu_handoff) {
        cpu_handoff.reset(); // drain/pump before SDL/GL teardown or durable flush
        nds_hostprof_unregister_current_thread();
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_EMU);
    }
    if (audio) pause_audio(audio, true);
    finish_pending_save(true);
    release_relative_mouse();
    if (!presentation.separate && !presentation.pip && !g_capture.opt.enabled &&
        !options.runtime_settings_path.empty() &&
        options.fullscreen == NdsFullscreenMode::Off) {
        int width = 0, height = 0;
        SDL_GetWindowSize(presentation.windows[0], &width, &height);
        const auto flags = SDL_GetWindowFlags(presentation.windows[0]);
        if (!(flags & SDL_WINDOW_MINIMIZED))
            save_runtime_setting(options.runtime_settings_path, "window",
                                 flags & SDL_WINDOW_MAXIMIZED
                                     ? "max"
                                     : std::to_string(width) + "x" + std::to_string(height));
    }
    nds_set_touch(0, 0, false);
    nds_set_key_mask(0x0FFFu);
    if (picture_job.valid()) picture_job.wait();
    if (!compute_failed && autosave_allowed() && !nds_title_plugin_describe().empty()) {
        finish_pending_save(true);
        nds_savestate_slot_keep_autosave(options.savestate_directory);
        const NdsSavestateSlotResult saved = nds_savestate_slot_execute(
            options.savestate_directory,
            {options.savestate_build_id, options.savestate_rom_sha1},
            {NdsSavestateSlotAction::Save, NDS_SAVESTATE_SLOT_AUTO, {}});
        std::fprintf(stderr, "[savestate] %s\n", saved.message.c_str());
        if (saved.success) annotate_state(NDS_SAVESTATE_SLOT_AUTO);
    }
    if (!options.exit_state_path.empty()) {
        std::string error;
        const bool saved =
            nds_savestate_check_eligibility(&error) &&
            nds_savestate_save_core(
                options.exit_state_path,
                {options.savestate_build_id, options.savestate_rom_sha1}, &error);
        std::fprintf(stderr, "[savestate] %s %s%s%s\n",
                     saved ? "saved" : "could not save",
                     options.exit_state_path.c_str(), saved ? "" : ": ",
                     saved ? "" : error.c_str());
    }
    g_capture.finish(static_cast<long>(shown_frames));
    nds_path_audit_frontend_closed(g_live_stats);
    g_live_stats.active = 0;
    g_input_debug.active = 0;
    nds_diagnostics_stop_performance_log();
    const double soak_seconds = static_cast<double>(
        SDL_GetPerformanceCounter() - soak_start) /
        static_cast<double>(frequency);
    const uint64_t top_hash = framebuffer_rgb_fnv(0);
    const uint64_t bottom_hash = framebuffer_rgb_fnv(1);
    if (audio) pause_audio(audio, true);
    const uint64_t audio_underruns =
        audio_queue.underruns.load(std::memory_order_relaxed);
    // close_audio() clears the handle (SDL2 zeroes the device id, SDL3 nulls
    // the stream), so whether a device was ever opened has to be latched
    // BEFORE the close. The audio_failed verdict below reads this, not
    // `audio` -- reading the closed handle made NDS_FRONTEND_REQUIRE_AUDIO=1
    // report failure on every clean run.
    const bool audio_opened = static_cast<bool>(audio);
    close_audio(audio);
    close_host_mic(host_mic);
    NdsGpu2dHdCaptureStats hd_capture{};
    nds_gpu2d_hd_capture_stats(&hd_capture);
    if (hd_capture.frames) {
        std::fprintf(stderr,
            "[gpu2d] HD capture: %llu frames matched, %llu presented HD, "
            "%llu shown while not capturing (%llu drawn), "
            "%llu native-model resets, %llu readback failures, "
            "%.2f ms/frame on the emulation thread (readback %.2f), "
            "%.2f ms/frame off-thread\n",
            static_cast<unsigned long long>(hd_capture.frames),
            static_cast<unsigned long long>(hd_capture.presented),
            static_cast<unsigned long long>(hd_capture.display_only),
            static_cast<unsigned long long>(hd_capture.taken),
            static_cast<unsigned long long>(hd_capture.model_mismatch),
            static_cast<unsigned long long>(hd_capture.readback_fail),
            hd_capture.update_ns / 1e6 / static_cast<double>(hd_capture.frames),
            hd_capture.readback_ns / 1e6 /
                static_cast<double>(hd_capture.frames),
            hd_capture.async_ns / 1e6 /
                static_cast<double>(hd_capture.frames));
    }
    nds_frontend_latency::finish();
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    nds_gpu2d_set_direct_present(false);
    nds_gpu2d_set_hd_capture(false);
    nds_compute_host_stop();
#endif
    if (controller) SDL_GameControllerClose(controller);
    host_menu_textures_destroy();
    g_host_menu.reset();
    if (runtime_ui) {
        g_runtime_menu_ui = nullptr;
        recomp_runtime_ui_destroy(runtime_ui);
        runtime_ui = nullptr;
    }
    destroy_presentation(presentation);
#if defined(NDS_RA_CLIENT_NAME)
    retro.reset();  // the window is gone; what was earned last still goes out
#endif
    SDL_Quit();
    std::fprintf(stderr, "[sdl] closed after %llu presented frames\n",
                 static_cast<unsigned long long>(shown_frames));
    if (print_stats || soak_frames || selftest_menu ||
        selftest_relative_mouse) {
        std::fprintf(stderr,
            "[sdl] soak: frames=%llu seconds=%.3f fps=%.3f "
            "audio_started=%u queue_errors=%u underruns=%llu "
            "min_queue_frames=%u max_queue_frames=%u "
            "key_presses=%llu touch_presses=%llu last_touch=(%d,%d) "
            "frame_fnv=(%016llx,%016llx)\n",
            static_cast<unsigned long long>(shown_frames), soak_seconds,
            soak_seconds > 0.0 ? shown_frames / soak_seconds : 0.0,
            audio_started ? 1u : 0u, audio_queue_error ? 1u : 0u,
            static_cast<unsigned long long>(audio_underruns),
            audio_min_queue == std::numeric_limits<uint32_t>::max()
                ? 0u : audio_min_queue,
            audio_max_queue,
            static_cast<unsigned long long>(host_key_presses),
            static_cast<unsigned long long>(host_touch_presses),
            last_touch_event_x, last_touch_event_y,
            static_cast<unsigned long long>(top_hash),
            static_cast<unsigned long long>(bottom_hash));
        const double tick_seconds = 1.0 / static_cast<double>(frequency);
        std::fprintf(stderr,
            "[sdl] phases: emu=%.3fs present=%.3fs drain=%.3fs other=%.3fs "
            "max_emu_ms=%.1f@f%llu slow32ms=%llu underrun_frames=[%llu,%llu]\n",
            phase_emu_ticks * tick_seconds,
            phase_present_ticks * tick_seconds,
            phase_drain_ticks * tick_seconds,
            soak_seconds - (phase_emu_ticks + phase_present_ticks +
                            phase_drain_ticks) * tick_seconds,
            max_emu_ticks * tick_seconds * 1000.0,
            static_cast<unsigned long long>(max_emu_frame),
            static_cast<unsigned long long>(slow_frames_32ms),
            static_cast<unsigned long long>(first_underrun_frame),
            static_cast<unsigned long long>(last_underrun_frame));
        std::fprintf(stderr,
            "[sdl] present detail: adaptive=%.3fs upload=%.3fs "
            "draw=%.3fs swap=%.3fs\n",
            phase_adaptive_ticks * tick_seconds,
            phase_upload_ticks * tick_seconds,
            phase_draw_ticks * tick_seconds,
            phase_swap_ticks * tick_seconds);
        std::fprintf(stderr,
            "[sdl] frame interpolation: mode=%s active=%u refresh=%dHz "
            "min_refresh=%dHz real_presents=%llu synthetic_presents=%llu\n",
            nds_frame_interpolation_name(options.frame_interpolation),
            interpolation_active ? 1u : 0u,
            interpolation_refresh_hz, interpolation_min_refresh_hz,
            static_cast<unsigned long long>(shown_frames),
            static_cast<unsigned long long>(synthetic_presents));
        nds_profile_report(stderr);
    }
    const bool audio_failed = audio_queue_error ||
        (require_audio &&
         (audio_underruns != 0 || !audio_opened || !audio_started));
    const bool menu_selftest_failed = selftest_menu &&
        (selftest_event_error || !selftest_key_up || !selftest_touch_up ||
         host_key_presses != 1 || host_touch_presses != 1 ||
         last_touch_event_x != bottom_content_left + 127 ||
         last_touch_event_y != (presentation.separate ? 180 : 372 + presentation.gap) ||
         top_hash != 0xa0f41b93e4eefa55ull ||
         bottom_hash != 0x6c43b370e9cda730ull);
    const bool relative_mouse_selftest_failed = selftest_relative_mouse &&
        (relative_mouse_selftest_error || relative_mouse_selftest_stage != 10);
    if (selftest_menu)
        std::fprintf(stderr, "[sdl] menu self-test: %s\n",
                     menu_selftest_failed ? "FAIL" : "PASS");
    if (selftest_relative_mouse)
        std::fprintf(stderr, "[sdl] relative mouse self-test: %s\n",
                     relative_mouse_selftest_failed ? "FAIL" : "PASS");
    if (g_capture.failed()) return 2;
    return (audio_failed || menu_selftest_failed ||
            relative_mouse_selftest_failed || compute_failed) ? 1 : 0;
}

#else

int nds_run_interactive_frontend(const NdsFrontendOptions&) {
    std::fprintf(stderr,
        "[sdl] this runner was built without SDL; configure NDS_SDL_BACKEND=SDL3 "
        "or SDL2 for interactive presentation\n");
    return 1;
}

#endif

bool nds_frontend_read_runtime_menu(std::vector<uint32_t>& pixels,
                                    unsigned* width, unsigned* height) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (std::this_thread::get_id() != g_frontend_thread || !g_live_stats.active ||
        !width || !height || !g_runtime_menu_ui ||
        !recomp_runtime_ui_is_open(g_runtime_menu_ui) || g_runtime_menu_surface.empty())
        return false;
    pixels = g_runtime_menu_surface;
    *width = g_runtime_menu_width;
    *height = g_runtime_menu_height;
    return true;
#else
    (void)pixels; (void)width; (void)height;
    return false;
#endif
}

bool nds_frontend_set_paused(bool paused) {
    if (!g_live_stats.active) return false;
    g_frontend_paused = paused;
    return true;
}

bool nds_frontend_paused() {
    return g_live_stats.active && g_frontend_paused;
}

bool nds_frontend_request_exit() {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_live_stats.active) return false;
    SDL_Event event{};
    event.type = SDL_QUIT;
    return sdl_push_event(event);
#else
    return false;
#endif
}

bool nds_frontend_debug_key(const char* key_name, bool down, bool shift) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active || !key_name || key_name[0] == '\0')
        return false;
    const SDL_Scancode key = scancode_from_binding_name(key_name);
    g_input_debug.debug_last_key_scancode = static_cast<uint32_t>(key);
    if (key == SDL_SCANCODE_UNKNOWN)
        return false;
    SDL_Event event{};
    event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.windowID = g_input_debug.top_window_id;
#if !defined(NDS_HAVE_SDL3)
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
#else
    event.key.down = down;
#endif
    event.key.repeat = 0;
    // Modifier state: savestate SAVE is Shift+F<slot> while LOAD is the bare
    // F-key, so an injected key that cannot carry Shift can only ever load.
#if defined(NDS_HAVE_SDL3)
    event.key.mod = shift ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE;
#else
    event.key.keysym.mod = shift ? KMOD_LSHIFT : KMOD_NONE;
#endif
    sdl_set_event_scancode(event, key);
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_key_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)key_name;
    (void)down;
    (void)shift;
    return false;
#endif
}

bool nds_frontend_debug_mouse_button(uint8_t button, bool down) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active || button == 0)
        return false;
    SDL_Event event{};
    event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    event.button.windowID = g_input_debug.top_window_id;
    event.button.button = button;
#if !defined(NDS_HAVE_SDL3)
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
#else
    event.button.down = down;
#endif
    event.button.clicks = 1;
    event.button.x = 128 * kWindowScale;
    event.button.y = 96 * kWindowScale;
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_mouse_button_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)button;
    (void)down;
    return false;
#endif
}

bool nds_frontend_debug_mouse_motion(int dx, int dy) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active)
        return false;
    SDL_Event event{};
    event.type = SDL_MOUSEMOTION;
    event.motion.windowID = g_input_debug.top_window_id;
    event.motion.x = 128 * kWindowScale;
    event.motion.y = 96 * kWindowScale;
    event.motion.xrel = dx;
    event.motion.yrel = dy;
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_mouse_motion_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)dx;
    (void)dy;
    return false;
#endif
}

bool nds_frontend_debug_pad(const char* name, bool down, int percent) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    const int code = nds_pad_code_from_name(name ? name : "");
    if (!g_input_debug.active || !code) return false;
    g_debug_pad.used = true;
    if (code >= 100) {
        g_debug_pad.axis[(code - 100) / 2] =
            down ? percent / 100.0f * ((code & 1) ? 1.0f : -1.0f) : 0.0f;
        return true;
    }
    SDL_Event event{};
    event.type = down ? SDL_CONTROLLERBUTTONDOWN : SDL_CONTROLLERBUTTONUP;
#if defined(NDS_HAVE_SDL3)
    event.gbutton.button = static_cast<uint8_t>(code - 1);
    event.gbutton.down = down;
#else
    event.cbutton.button = static_cast<uint8_t>(code - 1);
    event.cbutton.state = down ? SDL_PRESSED : SDL_RELEASED;
#endif
    return sdl_push_event(event);
#else
    (void)name; (void)down; (void)percent;
    return false;
#endif
}

bool nds_frontend_debug_pointer(int x, int y, int press) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active) return false;
    return push_pointer(g_input_debug.top_window_id, static_cast<float>(x),
                        static_cast<float>(y), press, false);
#else
    (void)x; (void)y; (void)press;
    return false;
#endif
}

bool nds_frontend_debug_touch(uint16_t x, uint16_t y, bool down) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active || x >= kScreenWidth || y >= kScreenHeight)
        return false;
    SDL_Event event{};
    event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    event.button.windowID = g_input_debug.bottom_window_id;
    event.button.button = SDL_BUTTON_LEFT;
#if !defined(NDS_HAVE_SDL3)
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
#else
    event.button.down = down;
#endif
    event.button.clicks = 1;
    const auto& touch=g_input_debug.bottom_touch;
    const float logical_x = touch.x + (float(x)+0.5f)*touch.w/256.0f;
    const float logical_y = touch.y + (float(y)+0.5f)*touch.h/192.0f;
    SDL_Window* window = SDL_GetWindowFromID(event.button.windowID);
    if (!window) return false;
    const NdsWindowCanvas canvas{g_input_debug.bottom_canvas_width,
        g_input_debug.bottom_canvas_height,
        g_input_debug.bottom_canvas_integer ? NdsCanvasFit::Integer : NdsCanvasFit::Adaptive};
    int window_width = 0, window_height = 0, pixel_width = 0, pixel_height = 0;
    SDL_GetWindowSize(window, &window_width, &window_height);
#if defined(NDS_HAVE_SDL3)
    SDL_GetWindowSizeInPixels(window, &pixel_width, &pixel_height);
#else
    if (SDL_Renderer* renderer = SDL_GetRenderer(window))
        SDL_GetRendererOutputSize(renderer, &pixel_width, &pixel_height);
    else
        SDL_GL_GetDrawableSize(window, &pixel_width, &pixel_height);
#endif
    float window_x = 0.0f, window_y = 0.0f;
    if (!nds_canvas_point_to_window(canvas, window_width, window_height,
            pixel_width, pixel_height, logical_x, logical_y, &window_x, &window_y))
        return false;
#if defined(NDS_HAVE_SDL3)
    event.button.x = window_x;
    event.button.y = window_y;
#else
    event.button.x = static_cast<int>(std::floor(window_x));
    event.button.y = static_cast<int>(std::floor(window_y));
#endif
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_touch_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)x;
    (void)y;
    (void)down;
    return false;
#endif
}

bool nds_frontend_debug_capture_mouse() {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active)
        return false;
    if (g_input_debug.relative_mouse_captured)
        return true;
    const bool pushed = nds_frontend_debug_mouse_button(SDL_BUTTON_LEFT, true);
    if (pushed) ++g_input_debug.debug_capture_events;
    return pushed;
#else
    return false;
#endif
}

bool nds_frontend_debug_release_mouse() {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active)
        return false;
    if (!g_input_debug.relative_mouse_captured)
        return true;
    SDL_Event event{};
    sdl_make_window_event(event, SDL_EVENT_WINDOW_FOCUS_LOST,
                          g_input_debug.top_window_id);
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_release_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    return false;
#endif
}

void nds_frontend_live_stats(NdsFrontendLiveStats* out) {
    if (!out) return;
    *out = g_live_stats;
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (g_live_stats.active)
        out->now_ticks = SDL_GetPerformanceCounter();
#endif
}

void nds_frontend_pacing_stats(NdsFrontendPacingStats* out, bool reset) {
    if (reset) {
        g_pacing_stats = {};
        g_pacing_stats.armed = true;
        g_pacing_stats.frequency = g_live_stats.freq;
        g_pacing_previous_counter = 0;
    }
    if (out) *out = g_pacing_stats;
}

void nds_frontend_input_debug_state(NdsFrontendInputDebugState* out) {
    if (out) *out = g_input_debug;
}

void nds_frontend_black_band_scan(bool enabled, bool reset) {
    if (reset) g_black_band = {};
    g_black_band.enabled = enabled ? 1 : 0;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    nds_gpu2d_set_direct_present(
        !enabled && nds_compute_host_has_visible_context());
#endif
}

void nds_frontend_black_band_capture(NdsFrontendBlackBandCapture* out) {
    if (out) *out = g_black_band;
}

bool nds_frontend_frame_digest_enabled() { return frame_digest_enabled(); }

uint64_t nds_frontend_frame_digest_count() {
    return g_frame_digest_count.load(std::memory_order_acquire);
}

uint32_t nds_frontend_frame_digests(uint64_t from, uint32_t max,
                                    NdsFrontendFrameDigest* out) {
    if (!out || !max) return 0;
    const uint64_t count =
        g_frame_digest_count.load(std::memory_order_acquire);
    if (from >= count) return 0;
    // The oldest sequence index still resident. A reader that asks for an
    // evicted window gets nothing rather than a torn mixture of generations.
    const uint64_t oldest =
        count > kFrameDigestRing ? count - kFrameDigestRing : 0;
    if (from < oldest) from = oldest;
    uint32_t copied = 0;
    for (uint64_t i = from; i < count && copied < max; ++i, ++copied)
        out[copied] = g_frame_digests[i % kFrameDigestRing];
    // Re-check: a wrap during the copy would have overwritten the head of the
    // window. Only possible if the caller asked for ~2 minutes of history.
    const uint64_t after =
        g_frame_digest_count.load(std::memory_order_acquire);
    if (after - from > kFrameDigestRing) return 0;
    return copied;
}

bool nds_frontend_owner_review_enabled() {
    const char* value = std::getenv("NDS_OWNER_REVIEW");
    return value && std::strcmp(value, "1") == 0;
}
bool nds_frontend_owner_review_paused() { return nds_frontend_paused(); }
void nds_frontend_owner_review_pause(bool paused) { nds_frontend_set_paused(paused); }
