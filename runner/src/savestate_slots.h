#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include "savestate.h"

constexpr unsigned NDS_SAVESTATE_SLOT_COUNT = 12u;
// Kept by the frontend, not by an F-key: the state written when the window
// closes, and the moment before the last load (to undo it).
constexpr unsigned NDS_SAVESTATE_SLOT_AUTO = 101u;
constexpr unsigned NDS_SAVESTATE_SLOT_UNDO = 102u;
// The autosave before the current one: the newest may be the moment before
// a crash, or a lost game.
constexpr unsigned NDS_SAVESTATE_SLOT_AUTO_PREVIOUS = 103u;
// Where the player was before replaying a chapter.
constexpr unsigned NDS_SAVESTATE_SLOT_RETURN = 104u;
// The starts of the title's chapters: this + the chapter's number.
constexpr unsigned NDS_SAVESTATE_SLOT_CHAPTERS = 200u;
constexpr unsigned NDS_SAVESTATE_CHAPTER_COUNT = 32u;
constexpr bool nds_savestate_slot_is_chapter(unsigned slot) {
    return slot > NDS_SAVESTATE_SLOT_CHAPTERS &&
           slot <= NDS_SAVESTATE_SLOT_CHAPTERS + NDS_SAVESTATE_CHAPTER_COUNT;
}

enum class NdsSavestateSlotAction : uint8_t {
    Load,
    Save,
};

struct NdsSavestateSlotCommand {
    NdsSavestateSlotAction action = NdsSavestateSlotAction::Load;
    unsigned slot = 0;
    NdsSavestateLoadPolicy policy{};
};

struct NdsSavestateSlotMetadata {
    bool exists = false;
    uint64_t size_bytes = 0;
    int64_t modified_unix_seconds = 0;
};

struct NdsSavestateSlotResult {
    bool success = false;
    bool pending = false; // Accepted capture, not yet durable publication.
    NdsSavestateSlotCommand command{};
    NdsSavestateSlotMetadata metadata{};
    std::string message;
};

// Converts an F-key number (1..12) into the public shortcut contract.
// Repeated key-down events are consumed but never execute a second command.
bool nds_savestate_slot_shortcut(unsigned function_key, bool shift,
                                 bool repeat,
                                 NdsSavestateSlotCommand* command);

// Slot filenames are fixed by the framework. Callers never supply a filename,
// so a slot cannot escape the configured per-ROM directory.
std::string nds_savestate_slot_path(const std::string& directory,
                                    unsigned slot,
                                    std::string* error);

NdsSavestateSlotMetadata nds_savestate_slot_metadata(
    const std::string& directory, unsigned slot);

// What the slot shows in a menu, kept beside the state (slotNN.txt); the
// picture is slotNN.png. Neither is needed to load it.
struct NdsSavestateSlotLabel {
    std::string title;     // the title plugin's words for the moment
    std::string build_id;  // the runner that wrote it
    bool replay = false;   // of a chapter being replayed (NdsChapterReplay)
};
std::string nds_savestate_slot_picture_path(const std::string& directory,
                                            unsigned slot);
bool nds_savestate_slot_write_label(const std::string& directory, unsigned slot,
                                    const NdsSavestateSlotLabel& label);
NdsSavestateSlotLabel nds_savestate_slot_read_label(const std::string& directory,
                                                    unsigned slot);
bool nds_savestate_write_label(const std::filesystem::path& file,
                               const NdsSavestateSlotLabel& label);
// Which slot the state `file` is; 0: none of them.
unsigned nds_savestate_slot_of(const std::string& directory, const std::string& file);
// The moment in the autosave is left for another state: it becomes the one
// "before loading", as the coming autosaves would replace it. False when it
// could not be kept; true without one.
bool nds_savestate_slot_leave_autosave(const std::string& directory);
// Before a new autosave: the one there becomes the earlier one, unless it is
// too young (seconds) to be worth more than the earlier one it would replace.
void nds_savestate_slot_keep_autosave(const std::string& directory);
constexpr int NDS_AUTOSAVE_KEEP_AGE = 100;

// When to autosave during play. `frame` counts 60ths of a second of play, so
// that neither the menu nor a paused game counts.
class NdsAutosaveClock {
public:
    // `place`: the title plugin's words for the moment, empty when no game is
    // being played. `minutes`: 0 = never during play. True when a save is
    // due: the time is up, or the player has arrived somewhere new and a
    // while has passed; never without input since the last save.
    bool due(uint64_t frame, const std::string& place, unsigned minutes);
    void input() { input_ = true; }
    // A save was made, or a state loaded: count from here.
    void restart(uint64_t frame, const std::string& place);
    // Counting started within the last `frames` (a save may still be written).
    bool saved_since(uint64_t frame, uint64_t frames) const {
        return started_ && frame - saved_ < frames;
    }
    // The save was refused: try again in a few seconds.
    void postpone(uint64_t frame) { not_before_ = frame + kRetry; }

    static constexpr uint64_t kSettled = 5 * 60;      // in the new place
    static constexpr uint64_t kPlaceGap = 120 * 60;   // between two saves
    static constexpr uint64_t kRetry = 10 * 60;

private:
    bool started_ = false, input_ = false;
    uint64_t saved_ = 0, arrived_ = 0, not_before_ = 0;
    std::string saved_place_, place_;
};

// Replaying a chapter from its kept start. The autosave soon follows the
// replay, so the player's own place is kept in NDS_SAVESTATE_SLOT_RETURN when
// a replay starts, and stays there until another one starts from a game that
// is not itself a replay. Each state's label says which it was.
class NdsChapterReplay {
public:
    explicit NdsChapterReplay(std::string directory) : directory_(std::move(directory)) {}
    bool active() const { return active_; }
    // No game is being played (the title screen).
    void left() { active_ = false; }
    // A state was loaded.
    void loaded(unsigned slot);
    // The game has come to the start of `chapter`: whether to keep it. A
    // replay fills gaps but replaces nothing; past every chapter kept, it is
    // the player's game from then on.
    bool reached(unsigned chapter);
    // Whether there is a place to return to from what is being played, or
    // from the title screen after a replay.
    bool can_return() const;
    // From the title screen: the place to keep is the autosave's. False when
    // that could not be kept (none, or a replay's, is fine).
    bool keep_autosave() const;

private:
    std::string directory_;
    bool active_ = false;
};

// Remove a state with its label and picture.
bool nds_savestate_slot_remove(const std::string& directory, unsigned slot);

NdsSavestateSlotResult nds_savestate_slot_execute(
    const std::string& directory, const NdsSavestateIdentity& identity,
    const NdsSavestateSlotCommand& command);

// Frontend-only asynchronous save path; completion polling does no filesystem
// work. Existing execute remains synchronous for load and debug/test callers.
NdsSavestateSlotResult nds_savestate_slot_request_save(
    const std::string& directory, const NdsSavestateIdentity& identity,
    const NdsSavestateSlotCommand& command);
bool nds_savestate_slot_poll_save(NdsSavestateSlotResult* result);

// Successful historical loads begin a new host-observation epoch. This resets
// diagnostic counters, rings and attribution only; guest-visible state has
// already been restored by nds_savestate_load_core and is not changed here.
void nds_savestate_reset_host_history();
