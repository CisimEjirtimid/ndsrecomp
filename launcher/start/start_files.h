#pragma once

// The start window's work on files, free of SDL: the title's config, the
// player's own dumps and what is wrong with one, saves and their backups,
// and the runner's command line. See docs/start_window.md.

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace start {

namespace fs = std::filesystem;

std::string to_utf8(const fs::path& path);
fs::path from_utf8(const std::string& text);

// Arguments and environment added when `if_exists` is there (`{path}` in
// them); empty: always.
struct Option {
    std::string if_exists;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
};

struct Config {
    std::string title;
    std::string sha1;       // the game this build plays
    std::string game_code;  // its four letters ("AWIE")
    fs::path root;          // the config's folder
    fs::path runner;
    fs::path data;          // the player's files: saves, states, settings
    fs::path work;          // the runner's working directory and logs
    std::string save_name = "game.sav";
    uint32_t save_size = 0;   // 0: any
    std::string save_magic;   // a save's first bytes, when they are fixed
    std::string states_dir = "states";
    std::vector<fs::path> path;  // folders added to PATH (runtime DLLs)
    std::vector<fs::path> make_dirs;
    std::vector<Option> options;
    std::array<fs::path, 4> defaults;  // where the files are, until chosen
    std::vector<fs::path> look_in;     // or folders they may be in
    std::string profiles_text;  // what the title says about its profiles
    // A folder of more savestates to look around in (docs/start_window.md).
    fs::path library;
    std::string library_text;
    std::string library_mark = "played apart";  // said of each of its states
    std::vector<std::pair<std::string, std::string>> library_env;

    // The profile in use (Choices::profile). The first one's files lie in
    // `data` itself, the others' in a numbered folder each: a name can have
    // letters the runner's file paths can't.
    int profile = 1;
    fs::path profile_dir(int id) const {
        return id <= 1 ? data : data / "profiles" / std::to_string(id);
    }
    // A game from `library` is played apart, on files of its own.
    bool apart = false;
    fs::path profile_dir() const { return apart ? data / "library" : profile_dir(profile); }
    fs::path save_path() const { return profile_dir() / from_utf8(save_name); }
    fs::path backup_dir() const { return profile_dir() / "backups"; }
    // The savestates of this game (the runner keeps a folder per ROM).
    fs::path states_path() const { return profile_dir() / from_utf8(states_dir) / sha1; }
};

// With what <name>.local.toml beside `file` says instead, if it is there.
bool read_config(const fs::path& file, Config* out, std::string* error);

// The games one window starts: one from a title's own config, or those a
// config lists (`games`), whose runner then plays them all.
struct Library {
    std::string title;
    std::vector<Config> games;
    fs::path data;  // where it notes the game played last
    fs::path home;  // `data` as the config has it: data itself may be moved
};
bool read_library(const fs::path& file, Library* out, std::string* error);
// The game played last, an index; -1: none yet.
int last_game(const Library& library);
void note_last_game(const Library& library, int index);
// The player's files copied to `to`, and used there from the next
// read_library on; one that has some already is used as it is (`had_files`).
// What was copied stays. `error`: nothing has changed.
bool move_data(const Library& library, const fs::path& to, bool* had_files, std::string* error);

enum File { kRom, kBios9, kBios7, kFirmware, kFileCount };
const char* file_label(File file);
std::string game_region(const Config& config);  // "American"; empty: unknown

struct FileState {
    bool ok = false;
    std::string note;  // what is wrong, for the player
};
FileState check_file(const Config& config, File file, const fs::path& path);
// Which of the files `path` is (right or not, by its size); kFileCount: none.
File identify_file(const fs::path& path);

// The player's choices, kept in <data>/start.txt. Empty: not chosen yet.
struct Choices {
    std::array<fs::path, kFileCount> paths;
    // The game's size and time when its checksum was last right: hashing
    // 128 MB every start is what this saves.
    std::string checked;
    int profile = 1;
};
Choices read_choices(const Config& config);
bool write_choices(const Config& config, const Choices& choices);
std::string file_stamp(const fs::path& path);
// Each of the game's files as chosen; notes the game's as checked.
std::array<FileState, kFileCount> check_files(const Config& config, Choices* choices);

// Looks through a folder, and those in it, for the files the games still
// lack, by their contents, and chooses them.
struct Found {
    int files = 0;
    std::string note;  // why one that looks right is not; or what may hide it
};
Found find_files(const Library& library, const fs::path& folder);

struct SaveResult {
    bool ok = false;
    std::string message;
};
// Another program's save as this game's: its trailer (DeSmuME's .dsv) and
// the padding of flash cards cut off. Empty with `error` when it is none.
std::vector<uint8_t> convert_save(const Config& config, std::vector<uint8_t> data,
                                  std::string* error);
// Copy the save in use to the backups, unless the newest one is the same.
// False only when a copy was needed and failed.
bool back_up_save(const Config& config, std::string* error);
SaveResult import_save(const Config& config, const fs::path& from);
struct Backup {
    fs::path path;
    std::string when;
};
// Whether the profile in use has a save with something in it.
bool has_save(const Config& config);
std::vector<Backup> list_backups(const Config& config);  // newest first

// Profiles: playthroughs side by side, each with its own save, backups,
// savestates and whatever the title's options keep under {profile}.
struct Profile {
    int id = 1;
    std::string name;
    std::string when;  // last saved; empty: no save yet
};
std::vector<Profile> list_profiles(const Config& config);  // the first one first
std::string profile_name(const Config& config, int id);
std::string new_profile_name(const Config& config);  // "Profile 2", not taken
bool name_profile(const Config& config, int id, const std::string& name, std::string* error);
// Its number; 0 with `error` when it could not be made. `copy`: with
// everything of the profile in use but its backups.
int make_profile(const Config& config, const std::string& name, bool copy, std::string* error);
// Moved to <data>/profiles/deleted, not erased. Never the first one.
bool remove_profile(const Config& config, int id, std::string* error);

// "Dec 25 18:22" for a file's time; empty when it is missing.
std::string file_when(const fs::path& path);
// Where the player was: the newest autosave of the profile in use, or the
// one before when that is gone. `when` is empty without one.
struct Place {
    std::string title, when;
    fs::path picture;
};
Place last_place(const Config& config);

// A savestate to start from.
struct State {
    fs::path file, picture;  // the picture may be missing
    std::string title;       // the title plugin's words; may be empty
    std::string name;        // "Slot 3"; in the library the file's
    std::string when;
    bool apart = false;      // from `library`, or kept while playing one of it
};
// Those of the profile in use, in the order of the game's own menu.
std::vector<State> list_states(const Config& config);
// Those in `library`, by name; and the part of its words they are sorted
// under ("Chapter 3" of "Chapter 3 \u00b7 Lobby"; empty: none).
std::vector<State> list_library(const Config& config);
std::string state_group(const State& state);
// All of them by that part, in the order of its numbers, those without one
// last. In each the start of the chapter first, then the player's.
struct StateGroup {
    std::string name;
    std::vector<State> states;
};
std::vector<StateGroup> group_states(const Config& config);
std::string now_stamp();  // 20261225-182200

struct Launch {
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    fs::path log;
};
Launch build_launch(const Config& config, const Choices& choices, bool resume,
                    const fs::path& state = {});
// One Windows command line argument, quoted for the C runtime's parser.
std::string quote_argument(const std::string& argument);
// Why the runner stopped, from the end of its log; empty when it says nothing.
std::string failure_reason(const fs::path& log);

}  // namespace start
