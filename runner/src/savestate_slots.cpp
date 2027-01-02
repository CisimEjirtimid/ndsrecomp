#include "savestate_slots.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <utility>
#include <sstream>
#include <system_error>

#include "dispatch_timing.h"
#include "diagnostics.h"
#include "coverage_manifest.h"
#include "emu_profile.h"
#include "gpu2d.h"
#include "gpu3d.h"
#include "io.h"
#include "net/net_ring.h"
#include "scheduler.h"
#include "state.h"
#include "tier3.h"

namespace {

struct PendingSaveSlot {
    NdsSavestateSlotCommand command;
};
// Frontend/scheduler-owner only; the worker has no reference to this state.
std::optional<PendingSaveSlot> g_pending_save_slot;

std::string slot_name(unsigned slot) {
    if (slot == NDS_SAVESTATE_SLOT_AUTO) return "auto.nss";
    if (slot == NDS_SAVESTATE_SLOT_UNDO) return "undo.nss";
    if (slot == NDS_SAVESTATE_SLOT_AUTO_PREVIOUS) return "auto-previous.nss";
    std::ostringstream out;
    if (slot == NDS_SAVESTATE_SLOT_RETURN) return "return.nss";
    if (nds_savestate_slot_is_chapter(slot)) {
        out << "chapter-" << std::setw(2) << std::setfill('0')
            << slot - NDS_SAVESTATE_SLOT_CHAPTERS << ".nss";
        return out.str();
    }
    out << "slot" << std::setw(2) << std::setfill('0') << slot << ".nss";
    return out.str();
}

const char* action_verb(NdsSavestateSlotAction action) {
    return action == NdsSavestateSlotAction::Save ? "save" : "load";
}

std::string result_prefix(NdsSavestateSlotAction action, unsigned slot) {
    if (slot == NDS_SAVESTATE_SLOT_AUTO)
        return action == NdsSavestateSlotAction::Save ? "Autosaved"
                                                      : "Loaded the autosave";
    if (slot == NDS_SAVESTATE_SLOT_AUTO_PREVIOUS) return "Loaded the earlier autosave";
    if (slot == NDS_SAVESTATE_SLOT_UNDO)
        return action == NdsSavestateSlotAction::Save
            ? "Kept the moment before the load"
            : "Back to before the last load";
    if (slot == NDS_SAVESTATE_SLOT_RETURN)
        return action == NdsSavestateSlotAction::Save ? "Kept your place"
                                                      : "Back to where you were";
    std::ostringstream out;
    if (nds_savestate_slot_is_chapter(slot)) {
        out << (action == NdsSavestateSlotAction::Save ? "Kept the start of chapter "
                                                       : "The start of chapter ")
            << slot - NDS_SAVESTATE_SLOT_CHAPTERS;
        return out.str();
    }
    out << (action == NdsSavestateSlotAction::Save ? "Saved" : "Loaded")
        << " state slot " << slot;
    return out.str();
}

}  // namespace

bool nds_savestate_slot_shortcut(unsigned function_key, bool shift,
                                 bool repeat,
                                 NdsSavestateSlotCommand* command) {
    if (function_key < 1u || function_key > NDS_SAVESTATE_SLOT_COUNT)
        return false;
    if (!command) return true;
    *command = {};
    if (repeat) return true;
    command->slot = function_key;
    command->action = shift ? NdsSavestateSlotAction::Save
                            : NdsSavestateSlotAction::Load;
    return true;
}

std::string nds_savestate_slot_path(const std::string& directory,
                                    unsigned slot,
                                    std::string* error) {
    if (directory.empty()) {
        if (error) *error = "savestate directory is not configured";
        return {};
    }
    if ((slot < 1u || slot > NDS_SAVESTATE_SLOT_COUNT) &&
        slot != NDS_SAVESTATE_SLOT_AUTO && slot != NDS_SAVESTATE_SLOT_UNDO &&
        slot != NDS_SAVESTATE_SLOT_AUTO_PREVIOUS && slot != NDS_SAVESTATE_SLOT_RETURN &&
        !nds_savestate_slot_is_chapter(slot)) {
        if (error) *error = "savestate slot must be between 1 and 12";
        return {};
    }
    const std::filesystem::path root(directory);
    if (!root.has_filename() && root.empty()) {
        if (error) *error = "savestate directory is invalid";
        return {};
    }
    return (root / slot_name(slot)).string();
}

NdsSavestateSlotMetadata nds_savestate_slot_metadata(
    const std::string& directory, unsigned slot) {
    NdsSavestateSlotMetadata out{};
    std::string ignored;
    const std::string path = nds_savestate_slot_path(directory, slot, &ignored);
    if (path.empty()) return out;
    std::error_code ec;
    out.exists = std::filesystem::is_regular_file(path, ec) && !ec;
    if (!out.exists) return out;
    out.size_bytes = std::filesystem::file_size(path, ec);
    if (ec) out.size_bytes = 0;
    const auto modified = std::filesystem::last_write_time(path, ec);
    if (!ec) {
        const auto system_time = std::chrono::time_point_cast<
            std::chrono::system_clock::duration>(
                modified - std::filesystem::file_time_type::clock::now() +
                std::chrono::system_clock::now());
        out.modified_unix_seconds =
            std::chrono::duration_cast<std::chrono::seconds>(
                system_time.time_since_epoch()).count();
    }
    return out;
}

namespace {
std::filesystem::path slot_sidecar(const std::string& directory, unsigned slot,
                                   const char* extension) {
    std::string ignored;
    std::filesystem::path path(nds_savestate_slot_path(directory, slot, &ignored));
    return path.empty() ? path : path.replace_extension(extension);
}
}  // namespace

std::string nds_savestate_slot_picture_path(const std::string& directory,
                                            unsigned slot) {
    return slot_sidecar(directory, slot, ".png").string();
}

bool nds_savestate_slot_write_label(const std::string& directory, unsigned slot,
                                    const NdsSavestateSlotLabel& label) {
    const std::filesystem::path path = slot_sidecar(directory, slot, ".txt");
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    return nds_savestate_write_label(path, label);
}

bool nds_savestate_write_label(const std::filesystem::path& file,
                               const NdsSavestateSlotLabel& label) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    std::string title = label.title;
    for (char& c : title)
        if (c == '\n' || c == '\r') c = ' ';
    out << "title=" << title << "\nbuild=" << label.build_id << '\n';
    if (label.replay) out << "replay=1\n";
    return static_cast<bool>(out);
}

NdsSavestateSlotLabel nds_savestate_slot_read_label(const std::string& directory,
                                                    unsigned slot) {
    NdsSavestateSlotLabel label;
    const std::filesystem::path path = slot_sidecar(directory, slot, ".txt");
    if (path.empty()) return label;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, 6, "title=") == 0) label.title = line.substr(6);
        if (line.compare(0, 6, "build=") == 0) label.build_id = line.substr(6);
        if (line == "replay=1") label.replay = true;
    }
    return label;
}

bool nds_savestate_slot_remove(const std::string& directory, unsigned slot) {
    std::string ignored;
    const std::string path = nds_savestate_slot_path(directory, slot, &ignored);
    if (path.empty()) return false;
    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec) && !ec;
    std::filesystem::remove(slot_sidecar(directory, slot, ".txt"), ec);
    std::filesystem::remove(slot_sidecar(directory, slot, ".png"), ec);
    return removed;
}

namespace {
// A state with its label and picture, over the one there.
bool copy_slot(const std::string& directory, unsigned from, unsigned to) {
    nds_savestate_slot_remove(directory, to);
    bool kept = true;
    for (const char* extension : {".nss", ".txt", ".png"}) {
        std::error_code ec;
        std::filesystem::copy_file(slot_sidecar(directory, from, extension),
                                   slot_sidecar(directory, to, extension),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec && std::string(extension) == ".nss") kept = false;
    }
    return kept;
}
}  // namespace

unsigned nds_savestate_slot_of(const std::string& directory, const std::string& file) {
    auto is = [&](unsigned slot) {
        std::string ignored;
        std::error_code ec;
        const std::string path = nds_savestate_slot_path(directory, slot, &ignored);
        return !path.empty() && std::filesystem::equivalent(path, file, ec) && !ec;
    };
    for (unsigned n = 1; n <= NDS_SAVESTATE_SLOT_COUNT; ++n)
        if (is(n)) return n;
    for (unsigned n = NDS_SAVESTATE_SLOT_AUTO; n <= NDS_SAVESTATE_SLOT_RETURN; ++n)
        if (is(n)) return n;
    for (unsigned n = 1; n <= NDS_SAVESTATE_CHAPTER_COUNT; ++n)
        if (is(NDS_SAVESTATE_SLOT_CHAPTERS + n)) return NDS_SAVESTATE_SLOT_CHAPTERS + n;
    return 0;
}

bool nds_savestate_slot_leave_autosave(const std::string& directory) {
    return !nds_savestate_slot_metadata(directory, NDS_SAVESTATE_SLOT_AUTO).exists ||
           copy_slot(directory, NDS_SAVESTATE_SLOT_AUTO, NDS_SAVESTATE_SLOT_UNDO);
}

void nds_savestate_slot_keep_autosave(const std::string& directory) {
    const auto now = nds_savestate_slot_metadata(directory, NDS_SAVESTATE_SLOT_AUTO);
    if (!now.exists) return;
    const bool have_previous =
        nds_savestate_slot_metadata(directory, NDS_SAVESTATE_SLOT_AUTO_PREVIOUS).exists;
    const int64_t age = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() -
        now.modified_unix_seconds;
    if (have_previous && age >= 0 && age < NDS_AUTOSAVE_KEEP_AGE) return;
    nds_savestate_slot_remove(directory, NDS_SAVESTATE_SLOT_AUTO_PREVIOUS);
    for (const char* extension : {".nss", ".txt", ".png"}) {
        std::error_code ec;
        std::filesystem::rename(
            slot_sidecar(directory, NDS_SAVESTATE_SLOT_AUTO, extension),
            slot_sidecar(directory, NDS_SAVESTATE_SLOT_AUTO_PREVIOUS, extension), ec);
    }
}

void NdsChapterReplay::loaded(unsigned slot) {
    active_ = nds_savestate_slot_is_chapter(slot) ||
              nds_savestate_slot_read_label(directory_, slot).replay;
}

bool NdsChapterReplay::reached(unsigned chapter) {
    if (chapter < 1 || chapter > NDS_SAVESTATE_CHAPTER_COUNT) return false;
    if (!active_) return true;
    unsigned last = 0;
    for (unsigned n = 1; n <= NDS_SAVESTATE_CHAPTER_COUNT; ++n)
        if (nds_savestate_slot_metadata(directory_, NDS_SAVESTATE_SLOT_CHAPTERS + n).exists)
            last = n;
    if (chapter > last) active_ = false;
    return !nds_savestate_slot_metadata(directory_, NDS_SAVESTATE_SLOT_CHAPTERS + chapter).exists;
}

bool NdsChapterReplay::can_return() const {
    return nds_savestate_slot_metadata(directory_, NDS_SAVESTATE_SLOT_RETURN).exists &&
           (active_ || nds_savestate_slot_read_label(directory_, NDS_SAVESTATE_SLOT_AUTO).replay);
}

bool NdsChapterReplay::keep_autosave() const {
    if (!nds_savestate_slot_metadata(directory_, NDS_SAVESTATE_SLOT_AUTO).exists ||
        nds_savestate_slot_read_label(directory_, NDS_SAVESTATE_SLOT_AUTO).replay)
        return true;
    return copy_slot(directory_, NDS_SAVESTATE_SLOT_AUTO, NDS_SAVESTATE_SLOT_RETURN);
}

bool NdsAutosaveClock::due(uint64_t frame, const std::string& place, unsigned minutes) {
    if (place.empty()) {  // the title screen: the next game starts afresh
        started_ = false;
        return false;
    }
    if (!started_) restart(frame, place);
    if (place != place_) {
        place_ = place;
        arrived_ = frame;
    }
    if (!minutes || !input_ || frame < not_before_) return false;
    const uint64_t since = frame - saved_;
    return since >= uint64_t{minutes} * 60 * 60 ||
           (place_ != saved_place_ && frame - arrived_ >= kSettled && since >= kPlaceGap);
}

void NdsAutosaveClock::restart(uint64_t frame, const std::string& place) {
    started_ = true;
    input_ = false;
    saved_ = arrived_ = frame;
    not_before_ = 0;
    saved_place_ = place_ = place;
}

NdsSavestateSlotResult nds_savestate_slot_request_save(
    const std::string& directory, const NdsSavestateIdentity& identity,
    const NdsSavestateSlotCommand& command) {
    NdsSavestateSlotResult result{};
    result.command = command;
    std::string error;
    const std::string path = nds_savestate_slot_path(directory, command.slot, &error);
    if (command.action != NdsSavestateSlotAction::Save) error = "not a save request";
    if (g_pending_save_slot) error = "a save is already pending; try again after it finishes";
    if (!error.empty()) {
        result.message = "Cannot save state slot " + std::to_string(command.slot) + ": " + error;
        return result;
    }
    std::error_code directory_error;
    std::filesystem::create_directories(directory, directory_error);
    PendingSaveSlot pending{command};
    result.message = "Saving state slot " + std::to_string(command.slot);
    if (!nds_savestate_save_core_async(path, identity, &error)) {
        result.message = "Cannot save state slot " + std::to_string(command.slot) + ": " + error;
        return result;
    }
    g_pending_save_slot = std::move(pending);
    result.success = result.pending = true;
    return result;
}

bool nds_savestate_slot_poll_save(NdsSavestateSlotResult* result) {
    if (!result || !g_pending_save_slot) return false;
    NdsSavestateAsyncSaveResult completed{};
    if (!nds_savestate_poll_save_core(&completed)) return false;
    NdsSavestateSlotResult value{};
    value.command = g_pending_save_slot->command;
    value.success = completed.success;
    value.metadata = {completed.success, completed.size_bytes,
                      completed.modified_unix_seconds};
    value.message = completed.success ? result_prefix(value.command.action, value.command.slot) :
        "Cannot save state slot " + std::to_string(value.command.slot) + ": " + completed.error;
    g_pending_save_slot.reset();
    *result = std::move(value);
    return true;
}

NdsSavestateSlotResult nds_savestate_slot_execute(
    const std::string& directory, const NdsSavestateIdentity& identity,
    const NdsSavestateSlotCommand& command) {
    NdsSavestateSlotResult result{};
    result.command = command;
    std::string error;
    const std::string path =
        nds_savestate_slot_path(directory, command.slot, &error);
    if (path.empty()) {
        result.message = "Cannot " + std::string(action_verb(command.action)) +
            " state slot " + std::to_string(command.slot) + ": " + error;
        return result;
    }

    if (!nds_savestate_check_eligibility(&error)) {
        result.message = "Cannot " + std::string(action_verb(command.action)) +
            " state slot " + std::to_string(command.slot) + ": " + error;
        return result;
    }

    if (command.action == NdsSavestateSlotAction::Load) {
        result.metadata = nds_savestate_slot_metadata(directory, command.slot);
        if (!result.metadata.exists) {
            result.message = "State slot " + std::to_string(command.slot) +
                " is empty";
            return result;
        }
        result.success = nds_savestate_load_core(path, identity, &error,
                                                 command.policy);
        if (result.success) {
            nds_savestate_reset_host_history();
            result.message = result_prefix(command.action, command.slot);
        }
    } else {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) {
            error = "could not create savestate directory: " + ec.message();
        } else {
            result.success = nds_savestate_save_core(path, identity, &error);
        }
        if (result.success) {
            result.metadata =
                nds_savestate_slot_metadata(directory, command.slot);
            result.message = result_prefix(command.action, command.slot);
        }
    }

    if (!result.success && result.message.empty()) {
        result.message = "Cannot " + std::string(action_verb(command.action)) +
            " state slot " + std::to_string(command.slot) + ": " + error;
    }
    return result;
}

void nds_savestate_reset_host_history() {
    runtime_savestate_reset_host_history();
    bus_debug_history_reset();
    nds_io_debug_history_reset();
    net_ring_reset();
    scheduler_profile_reset();
    nds_emu_profile_reset();
    nds_gpu2d_profile_reset();
    nds_gpu3d_debug_history_reset();
    nds_dispatch_timing_reset();
    tier3_reset();
    coverage_pages_reset();
    nds_diagnostics_reset_performance_history();
}
