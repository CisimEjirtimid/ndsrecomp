#include "savestate_slots.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

enum class CoreMode { Ok, RefuseNetwork, WrongRom, WrongBuild, Corrupt, Io };
CoreMode g_mode = CoreMode::Ok;
unsigned g_resets = 0;
bool g_async_pending = false, g_async_ready = false;
std::string g_async_path;


bool expect(bool condition, const char* message) {
    if (!condition) std::cerr << "FAIL: " << message << '\n';
    return condition;
}

bool shortcuts() {
    bool ok = true;
    NdsSavestateSlotCommand command{};
    ok &= expect(nds_savestate_slot_shortcut(1, false, false, &command),
                 "F1 is recognized");
    ok &= expect(command.slot == 1 &&
                 command.action == NdsSavestateSlotAction::Load,
                 "F1 loads slot 1");
    ok &= expect(nds_savestate_slot_shortcut(12, true, false, &command),
                 "Shift+F12 is recognized");
    ok &= expect(command.slot == 12 &&
                 command.action == NdsSavestateSlotAction::Save,
                 "Shift+F12 saves slot 12");
    ok &= expect(nds_savestate_slot_shortcut(4, false, true, &command) &&
                 command.slot == 0,
                 "key repeat is consumed without dispatch");
    ok &= expect(!nds_savestate_slot_shortcut(0, false, false, &command) &&
                 !nds_savestate_slot_shortcut(13, false, false, &command),
                 "non-slot function keys are ignored");
    return ok;
}

bool paths_and_metadata(const std::filesystem::path& root) {
    bool ok = true;
    std::string error;
    const std::filesystem::path path =
        nds_savestate_slot_path(root.string(), 7, &error);
    ok &= expect(path.parent_path() == root &&
                 path.filename() == "slot07.nss",
                 "slot path is confined beneath configured directory");
    ok &= expect(nds_savestate_slot_path(root.string(), 0, &error).empty(),
                 "slot zero is rejected");
    ok &= expect(nds_savestate_slot_path({}, 1, &error).empty() &&
                 error == "savestate directory is not configured",
                 "missing directory is explicit");

    std::filesystem::create_directories(root);
    std::ofstream(path, std::ios::binary) << "state";
    const NdsSavestateSlotMetadata metadata =
        nds_savestate_slot_metadata(root.string(), 7);
    ok &= expect(metadata.exists && metadata.size_bytes == 5 &&
                 metadata.modified_unix_seconds > 0,
                 "slot metadata reports existence size and timestamp");
    return ok;
}

bool execution(const std::filesystem::path& root) {
    bool ok = true;
    const NdsSavestateIdentity identity{
        "exact-build", "0123456789abcdef0123456789abcdef01234567"};
    NdsSavestateSlotCommand command{NdsSavestateSlotAction::Load, 1};
    std::filesystem::remove(root / "slot01.nss");
    auto result = nds_savestate_slot_execute(root.string(), identity, command);
    ok &= expect(!result.success && result.message == "State slot 1 is empty",
                 "missing slot has a precise message");

    g_mode = CoreMode::RefuseNetwork;
    result = nds_savestate_slot_execute(root.string(), identity, command);
    ok &= expect(!result.success &&
                 result.message.find("connected to a Wi-Fi network") !=
                     std::string::npos,
                 "network refusal takes precedence over an empty slot");

    command.action = NdsSavestateSlotAction::Save;
    g_mode = CoreMode::Ok;
    result = nds_savestate_slot_execute(root.string(), identity, command);
    ok &= expect(result.success && result.metadata.exists &&
                 result.message == "Saved state slot 1",
                 "successful save reports metadata");

    command.action = NdsSavestateSlotAction::Load;
    g_resets = 0;
    result = nds_savestate_slot_execute(root.string(), identity, command);
    ok &= expect(result.success && result.message == "Loaded state slot 1" &&
                 g_resets == 12,
                 "successful load resets every host history surface");

    const struct {
        CoreMode mode;
        const char* detail;
    } failures[] = {
        {CoreMode::RefuseNetwork,
         "savestate unavailable while connected to a Wi-Fi network"},
        {CoreMode::WrongRom, "savestate ROM SHA-1 mismatch"},
        {CoreMode::WrongBuild, "savestate build id mismatch"},
        {CoreMode::Corrupt, "savestate section is corrupt"},
        {CoreMode::Io, "could not read savestate file"},
    };
    for (const auto& failure : failures) {
        g_mode = failure.mode;
        g_resets = 0;
        result = nds_savestate_slot_execute(root.string(), identity, command);
        ok &= expect(!result.success &&
                     result.message.find(failure.detail) != std::string::npos &&
                     g_resets == 0,
                     "load failure preserves exact reason and skips reset");
    }
    g_mode = CoreMode::WrongBuild;
    NdsSavestateSlotCommand player = command;
    player.policy.any_build = true;
    ok &= expect(nds_savestate_slot_execute(root.string(), identity, player).success,
                 "a player's load takes another build's state");
    g_mode = CoreMode::Ok;

    // The frontend's own slots, and what a menu shows of a slot.
    player.action = NdsSavestateSlotAction::Save;
    player.slot = NDS_SAVESTATE_SLOT_AUTO;
    ok &= expect(nds_savestate_slot_execute(root.string(), identity, player).message ==
                     "Autosaved" && std::filesystem::exists(root / "auto.nss"),
                 "the autosave has a file of its own");
    ok &= expect(nds_savestate_slot_write_label(root.string(), 1, {"Chapter 1\nLobby", "b1"}),
                 "label written");
    const NdsSavestateSlotLabel label = nds_savestate_slot_read_label(root.string(), 1);
    ok &= expect(label.title == "Chapter 1 Lobby" && label.build_id == "b1",
                 "label read back on one line");
    std::ofstream(nds_savestate_slot_picture_path(root.string(), 1)) << "png";
    ok &= expect(nds_savestate_slot_remove(root.string(), 1) &&
                 !std::filesystem::exists(root / "slot01.nss") &&
                 !std::filesystem::exists(root / "slot01.txt") &&
                 !std::filesystem::exists(root / "slot01.png"),
                 "removing a state takes its label and picture");
    return ok;
}

bool chapters(const std::filesystem::path& root) {
    const std::string dir = (root / "chapters").string();
    std::filesystem::create_directories(dir);
    constexpr unsigned kFirst = NDS_SAVESTATE_SLOT_CHAPTERS + 1;
    auto put = [&](unsigned slot, const char* what, bool replayed) {
        std::ofstream(nds_savestate_slot_path(dir, slot, nullptr), std::ios::binary) << what;
        nds_savestate_slot_write_label(dir, slot, {what, "b", replayed});
    };
    auto get = [&](unsigned slot) {
        std::ifstream in(nds_savestate_slot_path(dir, slot, nullptr), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    std::string error;
    bool ok = expect(nds_savestate_slot_path(dir, kFirst - 1, &error).empty() &&
                     nds_savestate_slot_path(dir, kFirst + 32, &error).empty(),
                     "chapters 1 to 32");
    NdsChapterReplay replay(dir);
    ok &= expect(!replay.active() && replay.reached(1), "the player's game keeps its chapters");
    put(kFirst, "c1", false);
    put(kFirst + 1, "c2", false);
    put(kFirst + 3, "c4", false);
    ok &= expect(replay.reached(2), "and replaces older ones");
    ok &= expect(replay.keep_autosave(), "no autosave: nothing to keep");
    put(NDS_SAVESTATE_SLOT_AUTO, "place", false);
    ok &= expect(!replay.can_return(), "nowhere to return to");
    ok &= expect(replay.keep_autosave() && get(NDS_SAVESTATE_SLOT_RETURN) == "place",
                 "the autosave's place kept");
    ok &= expect(!replay.can_return(), "no replay, no way back");
    replay.loaded(kFirst);
    ok &= expect(replay.active() && replay.can_return(), "a chapter opened is a replay");
    ok &= expect(!replay.reached(1) && !replay.reached(2) && replay.active(),
                 "a replay replaces nothing");
    ok &= expect(replay.reached(3) && replay.active(), "it fills gaps");
    put(NDS_SAVESTATE_SLOT_AUTO, "replayed", true);
    replay.left();
    ok &= expect(!replay.active() && replay.can_return(), "the way back from the title screen");
    ok &= expect(replay.keep_autosave() && get(NDS_SAVESTATE_SLOT_RETURN) == "place",
                 "a replay's autosave never takes the place");
    replay.loaded(NDS_SAVESTATE_SLOT_AUTO);
    ok &= expect(replay.active(), "a replay goes on from its autosave");
    ok &= expect(replay.reached(5) && !replay.active(), "past the last chapter it is the game");
    replay.loaded(kFirst);
    replay.loaded(NDS_SAVESTATE_SLOT_RETURN);
    ok &= expect(!replay.active(), "back in the player's own game");
    put(NDS_SAVESTATE_SLOT_AUTO, "mine", false);
    ok &= expect(nds_savestate_slot_leave_autosave(dir) &&
                 get(NDS_SAVESTATE_SLOT_UNDO) == "mine" && get(NDS_SAVESTATE_SLOT_AUTO) == "mine",
                 "the autosave left for another state is kept");
    auto slot_of = [&](unsigned slot) {
        std::string ignored;
        return nds_savestate_slot_of(dir, nds_savestate_slot_path(dir, slot, &ignored));
    };
    ok &= expect(slot_of(NDS_SAVESTATE_SLOT_UNDO) == NDS_SAVESTATE_SLOT_UNDO &&
                 slot_of(kFirst) == kFirst && slot_of(9) == 0 && nds_savestate_slot_of(dir, "x") == 0,
                 "a slot is known by its file");
    return ok;
}

bool autosave(const std::filesystem::path& root) {
    const std::string dir = (root / "autosave").string();
    const auto put = [&](const char* name, const char* text) {
        std::filesystem::create_directories(dir);
        std::ofstream(std::filesystem::path(dir) / name) << text;
    };
    const auto get = [&](const char* name) {
        std::ifstream in(std::filesystem::path(dir) / name);
        std::string text;
        std::getline(in, text);
        return text;
    };
    nds_savestate_slot_keep_autosave(dir);
    bool ok = expect(!std::filesystem::exists(dir), "nothing to keep, nothing made");
    put("auto.nss", "one");
    put("auto.png", "p1");
    nds_savestate_slot_keep_autosave(dir);
    ok &= expect(get("auto-previous.nss") == "one" && get("auto-previous.png") == "p1" &&
                 get("auto.nss").empty(), "the first autosave is kept at once");
    put("auto.nss", "two");
    nds_savestate_slot_keep_autosave(dir);
    ok &= expect(get("auto-previous.nss") == "one" && get("auto.nss") == "two",
                 "a young autosave does not replace the earlier one");
    std::filesystem::last_write_time(std::filesystem::path(dir) / "auto.nss",
        std::filesystem::file_time_type::clock::now() - std::chrono::minutes(5));
    nds_savestate_slot_keep_autosave(dir);
    ok &= expect(get("auto-previous.nss") == "two" && get("auto-previous.png").empty(),
                 "an old one does, and the replaced one's picture goes with it");

    constexpr uint64_t kMinute = 60 * 60;
    NdsAutosaveClock clock;
    clock.input();
    ok &= expect(!clock.due(100 * kMinute, "", 5), "never on the title screen");
    ok &= expect(!clock.due(100 * kMinute, "Bar", 5), "play starts the clock");
    ok &= expect(!clock.due(105 * kMinute, "Bar", 5), "not without input");
    clock.input();
    ok &= expect(!clock.due(105 * kMinute - 1, "Bar", 5) &&
                 clock.due(105 * kMinute, "Bar", 5), "due after the minutes chosen");
    ok &= expect(!clock.due(105 * kMinute, "Bar", 0), "never during play when 0");
    clock.postpone(105 * kMinute);
    ok &= expect(!clock.due(105 * kMinute + 1, "Bar", 5) &&
                 clock.due(105 * kMinute + NdsAutosaveClock::kRetry, "Bar", 5),
                 "a refused save is tried again");
    clock.restart(200 * kMinute, "Bar");
    clock.input();
    ok &= expect(!clock.due(201 * kMinute, "Hall", 5), "a new place too soon waits");
    ok &= expect(clock.due(202 * kMinute, "Hall", 5), "then is saved");
    clock.restart(300 * kMinute, "Bar");
    clock.input();
    ok &= expect(!clock.due(303 * kMinute, "Hall", 5) &&
                 clock.due(303 * kMinute + NdsAutosaveClock::kSettled, "Hall", 5),
                 "a new place is saved once settled in");
    ok &= expect(!clock.due(303 * kMinute + NdsAutosaveClock::kSettled, "Bar", 5),
                 "back where the save was made is nothing new");
    return ok;
}

bool asynchronous_results(const std::filesystem::path& root) {
    g_mode = CoreMode::Ok;
    const NdsSavestateIdentity identity{"slots", "0123456789abcdef0123456789abcdef01234567"};
    const NdsSavestateSlotCommand command{NdsSavestateSlotAction::Save, 3};
    auto value = nds_savestate_slot_request_save(root.string(), identity, command);
    bool ok = expect(value.success && value.pending && value.message == "Saving state slot 3",
                     "accepted capture is pending, never reported Saved early");
    ok &= expect(!nds_savestate_slot_poll_save(&value), "unfinished save has no completion");
    value = nds_savestate_slot_request_save(root.string(), identity, command);
    ok &= expect(!value.success && !value.pending, "busy request is visibly rejected");
    nds_savestate_wait_for_pending_save();
    ok &= expect(nds_savestate_slot_poll_save(&value) && value.success && !value.pending &&
                 value.command.slot == 3 && value.message == "Saved state slot 3",
                 "committed save reports original slot exactly once");
    ok &= expect(!nds_savestate_slot_poll_save(&value), "slot completion is consumed once");
    g_mode = CoreMode::Io;
    value = nds_savestate_slot_request_save(root.string(), identity, command);
    ok &= expect(value.success && value.pending, "accepted save may fail at publication");
    nds_savestate_wait_for_pending_save();
    ok &= expect(nds_savestate_slot_poll_save(&value) && !value.success && !value.pending &&
                 value.message.find("Cannot save state slot 3:") == 0,
                 "publication error is not reported as Saved");
    g_mode = CoreMode::Ok;
    return ok;
}

}  // namespace

bool nds_savestate_save_core(const std::string& path,
                             const NdsSavestateIdentity&,
                             std::string* error) {
    if (g_mode == CoreMode::Io) {
        if (error) *error = "could not write savestate file";
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "state";
    if (!out) {
        if (error) *error = "could not write savestate file";
        return false;
    }
    return true;
}

// Controlled completion plumbing only; the real worker/owned snapshot is
// exercised by the existing savestate_test target instead of this SDL-free stub.
bool nds_savestate_save_core_async(const std::string& path,
    const NdsSavestateIdentity&, std::string* error) {
    if (g_async_pending) { if(error)*error="save pending"; return false; }
    if (!nds_savestate_check_eligibility(error)) return false;
    g_async_path=path;g_async_pending=true;g_async_ready=false;return true;
}
void nds_savestate_wait_for_pending_save() { if(g_async_pending)g_async_ready=true; }
bool nds_savestate_poll_save_core(NdsSavestateAsyncSaveResult* result) {
    if(!result || !g_async_pending || !g_async_ready)return false;
    *result={};result->success=nds_savestate_save_core(g_async_path,{},&result->error);
    result->size_bytes=result->success ? 5:0;
    g_async_pending=g_async_ready=false;return true;
}

bool nds_savestate_load_core(const std::string&,
                             const NdsSavestateIdentity&,
                             std::string* error,
                             const NdsSavestateLoadPolicy& policy) {
    if (g_mode == CoreMode::WrongBuild && policy.any_build) return true;
    switch (g_mode) {
        case CoreMode::Ok: return true;
        case CoreMode::RefuseNetwork:
            *error = "savestate unavailable while connected to a Wi-Fi network";
            return false;
        case CoreMode::WrongRom: *error = "savestate ROM SHA-1 mismatch"; return false;
        case CoreMode::WrongBuild: *error = "savestate build id mismatch"; return false;
        case CoreMode::Corrupt: *error = "savestate section is corrupt"; return false;
        case CoreMode::Io: *error = "could not read savestate file"; return false;
    }
    return false;
}

bool nds_savestate_check_eligibility(std::string* error) {
    if (g_mode != CoreMode::RefuseNetwork) return true;
    *error = "savestate unavailable while connected to a Wi-Fi network";
    return false;
}

void runtime_savestate_reset_host_history() { ++g_resets; }
void bus_debug_history_reset() { ++g_resets; }
void nds_io_debug_history_reset() { ++g_resets; }
void net_ring_reset() { ++g_resets; }
void scheduler_profile_reset() { ++g_resets; }
void nds_emu_profile_reset() { ++g_resets; }
void nds_gpu2d_profile_reset() { ++g_resets; }
void nds_gpu3d_debug_history_reset() { ++g_resets; }
void nds_dispatch_timing_reset() { ++g_resets; }
void tier3_reset() { ++g_resets; }
void coverage_pages_reset() { ++g_resets; }
void nds_diagnostics_reset_performance_history() { ++g_resets; }

int main() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "ndsrecomp-slots-test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const bool ok = shortcuts() && paths_and_metadata(root) && execution(root) && asynchronous_results(root) && autosave(root) && chapters(root);
    std::filesystem::remove_all(root, ec);
    return ok ? 0 : 1;
}
