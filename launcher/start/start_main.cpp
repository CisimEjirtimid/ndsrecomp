// A title's start window: continue where the player left off, play from the
// title, choose the game files and look after the save. It runs the runner
// and waits for it, so that a run that ends badly says why.
// With several games (docs/start_window.md) it asks which one first.
// Usage: nds_start [config.toml]  (NDS_START_CONFIG otherwise)

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "start_files.h"
#include "start_menu.h"
#include "ui_canvas.h"
#if defined(NDS_RA_CLIENT_NAME)
#include "retro_achievements.h"
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#ifndef NDS_START_CONFIG
#define NDS_START_CONFIG ""
#endif

namespace {

// What the pad `id` prints on its buttons.
NdsPadStyle pad_style(SDL_JoystickID id) {
    switch (SDL_GetGamepadTypeForID(id)) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5: return NdsPadStyle::PlayStation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return NdsPadStyle::Nintendo;
    default: return NdsPadStyle::Xbox;
    }
}

using namespace start;

// Its end, which says more than its beginning, when it is long.
std::string short_path(const fs::path& path) {
    const std::string whole = to_utf8(path);
    if (whole.size() <= 50) return whole;
    const fs::path end = path.parent_path().filename() / path.filename();
    return "\xE2\x80\xA6" + to_utf8((fs::path("/") / end).make_preferred());
}

void message_box(const char* title, const std::string& text) {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, text.c_str(), nullptr);
}

// One start window per player folder: two games on one save would overwrite
// each other's.
class Lock {
public:
    Lock() = default;
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    ~Lock() {
#if defined(_WIN32)
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        if (fd_ >= 0) close(fd_);
#endif
    }
    bool take(const fs::path& file) {
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
#if defined(_WIN32)
        handle_ = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        return handle_ != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION;
#else
        fd_ = open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        return fd_ < 0 || flock(fd_, LOCK_EX | LOCK_NB) == 0;
#endif
    }

private:
#if defined(_WIN32)
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

// The runner, its log in a file and no console of its own.
class Process {
public:
    bool start(const Config& config, const Launch& launch) {
#if defined(_WIN32)
        auto wide = [](const std::string& s) { return from_utf8(s).wstring(); };
        std::wstring command = wide(quote_argument(to_utf8(config.runner)));
        for (const std::string& a : launch.args) command += L" " + wide(quote_argument(a));
        std::wstring path;
        for (const fs::path& p : config.path) path += p.wstring() + L";";
        if (!path.empty()) {
            const DWORD n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
            std::wstring old(n ? n : 1, L'\0');
            old.resize(GetEnvironmentVariableW(L"PATH", old.data(), n));
            if (old.rfind(path, 0) != 0) SetEnvironmentVariableW(L"PATH", (path + old).c_str());
        }
        // Only for the runner: the next game started here is another's.
        std::vector<std::pair<std::wstring, std::wstring>> before;
        for (const auto& [k, v] : launch.env) {
            const std::wstring key = wide(k);
            const DWORD n = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
            std::wstring old(n, L'\0');
            if (n) old.resize(GetEnvironmentVariableW(key.c_str(), old.data(), n));
            before.emplace_back(key, old);
            SetEnvironmentVariableW(key.c_str(), wide(v).c_str());
        }
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE log = CreateFileW(launch.log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE null = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0,
                                  nullptr);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = null;
        si.hStdOutput = null;
        si.hStdError = log == INVALID_HANDLE_VALUE ? null : log;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(config.runner.c_str(), command.data(), nullptr, nullptr,
                                       TRUE, CREATE_NO_WINDOW, nullptr, config.work.c_str(), &si,
                                       &pi);
        for (auto it = before.rbegin(); it != before.rend(); ++it)
            SetEnvironmentVariableW(it->first.c_str(),
                                    it->second.empty() ? nullptr : it->second.c_str());
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        CloseHandle(null);
        if (!ok) return false;
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        process_ = pi.hProcess;
        return true;
#else
        std::vector<std::pair<std::string, std::optional<std::string>>> before;
        for (const auto& [k, v] : launch.env) {
            const char* old = getenv(k.c_str());
            before.emplace_back(k, old ? std::optional<std::string>(old) : std::nullopt);
            setenv(k.c_str(), v.c_str(), 1);
        }
        std::vector<std::string> args = launch.args;
        args.insert(args.begin(), to_utf8(config.runner));
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 2, launch.log.c_str(),
                                         O_CREAT | O_TRUNC | O_WRONLY, 0644);
        std::error_code ec;
        const fs::path here = fs::current_path(ec);
        fs::current_path(config.work, ec);
        const int failed = posix_spawn(&pid_, argv[0], &actions, nullptr, argv.data(), environ);
        fs::current_path(here, ec);
        for (auto it = before.rbegin(); it != before.rend(); ++it) {
            if (it->second) setenv(it->first.c_str(), it->second->c_str(), 1);
            else unsetenv(it->first.c_str());
        }
        posix_spawn_file_actions_destroy(&actions);
        return failed == 0;
#endif
    }
    // True once it has ended.
    bool ended(int* code) {
#if defined(_WIN32)
        if (WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) return false;
        DWORD value = 0;
        GetExitCodeProcess(process_, &value);
        CloseHandle(process_);
        process_ = nullptr;
        *code = static_cast<int>(value);
#else
        int status = 0;
        if (waitpid(pid_, &status, WNOHANG) == 0) return false;
        *code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
        return true;
    }

private:
#if defined(_WIN32)
    HANDLE process_ = nullptr;
#else
    pid_t pid_ = 0;
#endif
};

enum Action {
    kContinue = 1, kPlay, kFiles, kSave, kQuit,
    kImport, kExport, kFolder, kLog, kHome,
    kProfiles, kNew, kCopy, kRename, kDelete,  // the profiles page
    kNamed, kDeleteNow,                        // and those it opens
    kGames, kFind, kMove,
    kRetro, kRetroLogin, kRetroNext, kRetroLogout,  // RetroAchievements
    kChoose = 100,   // + File
    kRestore = 200,  // + backup
    kProfile = 300,  // + its number
    kGame = 100000,  // + its index
    kStates = 200000,  // the savestates
    kState = 300000,   // + its index in the page's list
    kGroup = 400000,   // + its index
};

class App {
public:
    int run(const fs::path& config_path);

private:
    enum class View { Setup, Games, Home, States, Group, Files, Save, Profiles, Name, Delete, Message,
                      Retro, RetroUser, RetroPassword, RetroWait };

    bool open_library();
    void use_game(int index);
    void check_files();
    void show_setup();
    void find(const fs::path& folder);
    void move(const fs::path& folder);
    void show_start();
    void show_games();
    void show_home(bool keep = false);
    void show_states();
    void show_group(int index);
    void add_states(Page* page);
    void show_state_picture();
    void show_files(bool keep = false);
    void show_save(bool keep = false);
    void show_profiles(bool keep = false);
    // `typed`: what was typed and could not be.
    void show_name(int purpose, const std::string& typed = {});
    void show_delete();
    void name_done();
    void use_profile(int id);
#if defined(NDS_RA_CLIENT_NAME)
    // The account is the player's, for every game and profile.
    fs::path retro_file() const { return library_.data / "retroachievements.txt"; }
    void show_retro();
    void show_retro_entry(View which, const std::string& error = {});
    void retro_next();
    void retro_poll();
    RaAccount retro_account_;
    RaLogin retro_login_;
    std::string retro_user_, retro_note_;
#endif
    bool typing() const {
        return view_ == View::Name || view_ == View::RetroUser || view_ == View::RetroPassword;
    }
    void show_message(std::string title, std::string text, bool bad, View back, bool log = false);
    void act(int action);
    void go_back();
    void take_paths(const std::vector<std::string>& paths);
    bool take_file(File file, const fs::path& path);
    int take_other_game(const fs::path& path);
    void play(bool resume, const fs::path& state = {}, bool apart = false);
    void choose(int purpose);
    void choose_folder(int purpose);
    void handle(const SDL_Event& event);
    void draw();
    bool ready() const {
        return std::all_of(states_.begin(), states_.end(),
                           [](const FileState& s) { return s.ok; });
    }

    fs::path config_path_;
    Library library_;
    int game_ = -1;   // the one shown; -1: none chosen yet
    Config config_;   // its own
    Choices choices_;
    std::array<FileState, kFileCount> states_;
    std::vector<Backup> backups_;
    std::vector<State> shown_states_;  // the page's
    std::vector<StateGroup> groups_;
    int group_ = 0, pictured_ = 0;
    std::string setup_note_, home_note_;
    bool setup_bad_ = false;
    std::string save_note_, profile_note_;
    int naming_ = 0;  // what the name being typed is for
    bool save_ok_ = true;
    View view_ = View::Home, message_back_ = View::Home;
    Menu menu_;
    std::vector<std::unique_ptr<Lock>> locks_;
    fs::path last_log_;
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    SDL_Texture* texture_ = nullptr;
    int texture_w_ = 0, texture_h_ = 0;
    uint32_t picked_event_ = 0;
    std::vector<std::string> dropped_;
    bool stick_ = false, quit_ = false;
};

void App::use_game(int index) {
    game_ = index;
    config_ = library_.games[static_cast<size_t>(index)];
    choices_ = read_choices(config_);
    config_.profile = choices_.profile;
    save_note_.clear();
    profile_note_.clear();
    SDL_SetWindowTitle(window_, config_.title.c_str());
    check_files();
}

void App::check_files() {
    states_ = start::check_files(config_, &choices_);
    // One DS plays them all: its files need choosing once.
    for (int i = 0; i < kFileCount; ++i) {
        if (i == kRom || states_[i].ok) continue;
        for (const Config& other : library_.games) {
            if (other.sha1 == config_.sha1) continue;
            const fs::path path = read_choices(other).paths[i];
            const FileState s = check_file(config_, static_cast<File>(i), path);
            if (!s.ok) continue;
            choices_.paths[i] = path;
            states_[i] = s;
            write_choices(config_, choices_);
            break;
        }
    }
}

// The files still needed: of every game while none is there, else of the one
// chosen.
void App::show_setup() {
    view_ = View::Setup;
    const bool first = game_ < 0;
    Page p;
    p.title = first ? library_.title : config_.title;
    p.checks_title = "What is needed";
    bool system = false;
    for (size_t g = 0; g < library_.games.size(); ++g) {
        if (!first && static_cast<int>(g) != game_) continue;
        const Config& c = library_.games[g];
        Choices choices = read_choices(c);
        const auto states = start::check_files(c, &choices);
        const auto add = [&](File file, const std::string& label, const std::string& what) {
            const fs::path& path = choices.paths[file];
            p.checks.push_back({label, states[file].ok ? to_utf8(path.filename())
                                       : path.empty()  ? what : states[file].note,
                                states[file].ok});
        };
        const std::string region = game_region(c);
        add(kRom, c.title, "Your copy of the game" + (region.empty() ? "" : ", the " + region + " version"));
        if (first && g + 1 < library_.games.size()) continue;
        add(kBios9, "ARM9 BIOS", "From your Nintendo DS, 4 KB");
        add(kBios7, "ARM7 BIOS", "From your Nintendo DS, 16 KB");
        add(kFirmware, "Firmware", "From your Nintendo DS, 256 KB");
        system = states[kBios9].ok && states[kBios7].ok && states[kFirmware].ok;
    }
    if (!setup_note_.empty()) {
        p.text = setup_note_;
        p.text_tone = setup_bad_ ? Item::Bad : Item::Good;
    } else {
        p.text = system ? "Only the game itself is missing."
                 : first && library_.games.size() > 1
                     ? "Welcome. To play, this needs one of the games and three files from a "
                       "Nintendo DS, all your own copies."
                     : "To play, this needs the game and three files from a Nintendo DS, all your "
                       "own copies.";
    }
    p.items.push_back({kFind, "Choose a folder", "It is searched for the files, whatever their names",
                       Item::Plain, true});
    if (!first) {
        p.items.push_back({kFiles, "Choose them one by one", "", Item::Plain, true});
        if (library_.games.size() > 1)
            p.items.push_back({kGames, "Change game", "", Item::Plain, true});
    }
    p.items.push_back({kQuit, "Quit", "", Item::Plain, true});
    p.note = "You can also drop the files, or the folder they are in, on this window. They are "
             "only read, and stay where they are.";
    menu_.set_page(std::move(p));
}

// The first page: the game played last, the choice of one, or what is missing.
void App::show_start() {
    std::vector<int> complete;
    for (size_t i = 0; i < library_.games.size(); ++i) {
        use_game(static_cast<int>(i));
        if (ready()) complete.push_back(static_cast<int>(i));
    }
    game_ = -1;
    if (const int last = last_game(library_); last >= 0) {
        use_game(last);
        return ready() ? show_home() : show_setup();
    }
    if (complete.empty()) return show_setup();
    if (complete.size() > 1) return show_games();
    use_game(complete[0]);
    show_home();
}

void App::find(const fs::path& folder) {
    const Found found = find_files(library_, folder);
    const int before = game_;
    setup_bad_ = !found.files;
    setup_note_ = !found.files ? (found.note.empty() ? "None of the files still missing is in there."
                                                     : found.note)
                  : std::to_string(found.files) + (found.files == 1 ? " file" : " files") +
                        " found. " + (found.note.empty() ? "Look for the rest in another folder." : found.note);
    if (before >= 0) {
        use_game(before);
        if (ready()) home_note_ = "All the files are in place.";
        ready() ? show_home() : show_setup();
    } else {
        show_start();
    }
    setup_note_.clear();
}

void App::move(const fs::path& folder) {
    Page p;
    p.title = "Saves and settings";
    p.text = "Copying...";
    menu_.set_page(std::move(p));
    draw();
    std::string error;
    bool had_files = false;
    if (!move_data(library_, folder, &had_files, &error))
        return show_message("Not moved", error + ".", true, View::Files);
    const int game = game_;
    if (!open_library()) {
        quit_ = true;
        return;
    }
    use_game(game);
    show_message("Saves and settings",
                 had_files ? "That folder already has saves and settings, which are used from now "
                             "on. Those in use until now stay where they were."
                           : "They were copied to " + short_path(library_.data) + " and are used from "
                             "there now. The old ones are still where they were, in case of need.",
                 false, View::Files);
}

// The config and the players' files, each folder ours alone.
bool App::open_library() {
    locks_.clear();
    std::string error;
    if (!read_library(config_path_, &library_, &error)) {
        message_box("Not started", error);
        return false;
    }
    for (const Config& c : library_.games) {
        locks_.push_back(std::make_unique<Lock>());
        if (locks_.back()->take(c.data / "start.lock")) continue;
        message_box(c.title.c_str(), c.title + " is already running.");
        return false;
    }
    // Where the files usually are, before asking.
    for (const Config& c : library_.games) {
        Choices choices = read_choices(c);
        const auto states = start::check_files(c, &choices);
        if (std::all_of(states.begin(), states.end(), [](const FileState& s) { return s.ok; }))
            continue;
        for (const fs::path& folder : c.look_in) find_files(library_, folder);
    }
    return true;
}

void App::show_games() {
    view_ = View::Games;
    menu_.set_picture({}, 0, 0, {});
    Page p;
    p.title = library_.title;
    p.text = "Which game?";
    for (size_t i = 0; i < library_.games.size(); ++i) {
        Config c = library_.games[i];
        const Choices choices = read_choices(c);
        c.profile = choices.profile;
        const Place place = last_place(c);
        std::error_code ec;
        std::string note = "Not played yet";
        if (!fs::is_regular_file(choices.paths[kRom], ec)) note = "Needs its game file";
        else if (!place.when.empty())
            note = (place.title.empty() ? "" : place.title + "  \xC2\xB7  ") + place.when;
        else if (const std::string when = file_when(c.save_path()); !when.empty())
            note = "Last saved " + when;
        p.items.push_back({kGame + static_cast<int>(i), c.title, note,
                           static_cast<int>(i) == game_ ? Item::Good : Item::Plain, true});
    }
    p.items.push_back({kQuit, "Quit", "", Item::Plain, true});
    menu_.set_page(std::move(p));
}

void App::show_home(bool keep) {
    view_ = View::Home;
    const auto [title, when, picture_file] = last_place(config_);
    int w = 0, h = 0;
    std::vector<uint32_t> picture;
    if (!when.empty()) picture = ui::read_picture(picture_file.string(), &w, &h);
    menu_.set_picture(std::move(picture), w, h, title);

    Page p;
    p.title = config_.title;
    if (!home_note_.empty()) {
        p.text = home_note_;
        p.text_tone = Item::Good;
        home_note_.clear();
    }
    const bool saved = has_save(config_);
    if (!when.empty())
        p.items.push_back({kContinue, "Continue", (title.empty() ? "" : title + "  \xC2\xB7  ") + when,
                           Item::Plain, true});
    size_t states = 0;
    for (const StateGroup& g : group_states(config_)) states += g.states.size();
    const Item title_screen{kPlay, "Play from the title",
                            saved ? "Then CONTINUE loads the game's own save" : "", Item::Plain, true};
    if (when.empty())
        p.items.push_back(saved ? title_screen
                                : Item{kPlay, "Play", "From the beginning", Item::Plain, true});
    if (states)
        p.items.push_back({kStates, "Savestates", std::to_string(states) + " in total",
                           Item::Plain, true});
    if (!when.empty()) p.items.push_back(title_screen);
    // What is for later waits until there is something to look after.
    const size_t profiles = list_profiles(config_).size();
    if (profiles > 1 || saved || !when.empty())
        p.items.push_back({kProfiles, "Profile", profile_name(config_, config_.profile),
                           Item::Plain, true});
    if (saved || !list_backups(config_).empty())
        p.items.push_back({kSave, "Save file", "Import, back up or restore", Item::Plain, true});
    else
        p.items.push_back({kImport, "Import a save", "From a flash card or an emulator, if you have one",
                           Item::Plain, true});
#if defined(NDS_RA_CLIENT_NAME)
    p.items.push_back({kRetro, "RetroAchievements",
                       ra_read_account(to_utf8(retro_file()), &retro_account_)
                           ? "Logged in as " + retro_account_.user : "Not logged in",
                       Item::Plain, true});
#endif
    p.items.push_back({kFiles, "Files and folders", "The game, the BIOS and where saves are kept",
                       Item::Plain, true});
    if (library_.games.size() > 1) {
        std::string others;
        for (const Config& c : library_.games)
            if (c.sha1 != config_.sha1) others += (others.empty() ? "" : ", ") + c.title;
        p.items.push_back({kGames, "Change game", others, Item::Plain, true});
    }
    p.items.push_back({kQuit, "Quit", "", Item::Plain, true});
    p.note = "In the game, Esc opens the settings, the controls and the savestates.";
    menu_.set_page(std::move(p), keep);
}

void App::add_states(Page* page) {
    pictured_ = 0;
    const std::string dot = "  \xC2\xB7  ";
    for (size_t i = 0; i < shown_states_.size(); ++i) {
        const State& s = shown_states_[i];
        // Its group is the page's title.
        std::string label = s.title;
        const size_t at = label.find("\xC2\xB7");
        label = at == std::string::npos ? std::string()
                                        : label.substr(std::min(label.size(), label.find_first_not_of(' ', at + 2)));
        std::string detail = label.empty() ? std::string() : s.name;
        if (label.empty()) label = s.name;
        if (!s.when.empty() && !(s.apart && s.file.parent_path() == config_.library))
            detail += (detail.empty() ? "" : dot) + s.when;
        if (s.apart) detail += (detail.empty() ? "" : dot) + config_.library_mark;
        page->items.push_back({kState + static_cast<int>(i), label, detail, Item::Plain, true});
    }
}

void App::show_states() {
    groups_ = group_states(config_);
    if (groups_.size() == 1) return show_group(0);
    view_ = View::States;
    Page p;
    p.title = "Savestates";
    if (list_profiles(config_).size() > 1)
        p.title += " of " + profile_name(config_, config_.profile);
    p.text = groups_.empty() ? "None yet: in the game, Shift and F1 to F12 keep one each."
                             : "Where do you want to start?";
    // The quick way back in, whatever chapter it is in.
    if (const Place last = last_place(config_); !last.when.empty())
        p.items.push_back({kContinue, "Latest autosave",
                           (last.title.empty() ? "" : last.title + "  \xC2\xB7  ") + last.when,
                           Item::Plain, true});
    for (size_t i = 0; i < groups_.size(); ++i) {
        const size_t n = groups_[i].states.size();
        if (static_cast<int>(i) == group_) p.selected = static_cast<int>(p.items.size());
        p.items.push_back({kGroup + static_cast<int>(i), groups_[i].name.empty() ? "Others" : groups_[i].name,
                           std::to_string(n) + (n == 1 ? " savestate" : " savestates"), Item::Plain,
                           true});
    }
    p.items.push_back({kHome, "Done", "", Item::Plain, true});
    menu_.set_page(std::move(p));
}

void App::show_group(int index) {
    view_ = View::Group;
    group_ = index;
    const StateGroup& group = groups_[static_cast<size_t>(index)];
    shown_states_ = group.states;
    Page p;
    p.title = !group.name.empty() ? group.name : groups_.size() == 1 ? "Savestates" : "Others";
    if (std::any_of(shown_states_.begin(), shown_states_.end(), [](const State& s) { return s.apart; }))
        p.text = config_.library_text;
    p.gallery = true;
    add_states(&p);
    p.items.push_back({kHome, "Done", "", Item::Plain, true});
    menu_.set_page(std::move(p));
}

// The selected state's, beside the list.
void App::show_state_picture() {
    if (view_ != View::Group) return;
    const int id = menu_.selected(), i = id - kState;
    if (id == pictured_ || i < 0 || i >= static_cast<int>(shown_states_.size())) return;
    pictured_ = id;
    const State& s = shown_states_[static_cast<size_t>(i)];
    int w = 0, h = 0;
    std::vector<uint32_t> picture = ui::read_picture(s.picture.string(), &w, &h);
    menu_.set_picture(std::move(picture), w, h, s.title.empty() ? s.name : s.title);
}

void App::show_files(bool keep) {
    view_ = View::Files;
    Page p;
    p.title = "Files and folders";
    p.text = "Choose a file, or drop it on this window.";
    for (int i = 0; i < kFileCount; ++i) {
        const FileState& s = states_[i];
        p.items.push_back({kChoose + i, file_label(static_cast<File>(i)),
                           s.ok ? "OK  \xC2\xB7  " + to_utf8(choices_.paths[i].filename()) : s.note,
                           s.ok                          ? Item::Good
                           : choices_.paths[i].empty() ? Item::Plain : Item::Bad, true});
    }
    p.items.push_back({kMove, "Saves and settings", "Kept in " + short_path(library_.data), Item::Plain, true});
    p.items.push_back({kHome, "Done", "", Item::Plain, true});
    p.note = "The BIOS and firmware files are dumped from your own Nintendo DS. They are "
             "only read, and stay where they are.";
    menu_.set_page(std::move(p), keep);
}

void App::show_profiles(bool keep) {
    view_ = View::Profiles;
    Page p;
    p.title = "Profiles";
    p.text = !profile_note_.empty()          ? profile_note_ + "."
             : !config_.profiles_text.empty() ? config_.profiles_text
                                              : "Each profile has its own save, backups and "
                                                "savestates. The settings are shared.";
    if (!profile_note_.empty()) p.text_tone = Item::Bad;
    for (const Profile& f : list_profiles(config_)) {
        const bool used = f.id == config_.profile;
        std::string note = f.when.empty() ? "No save yet" : "Last saved " + f.when;
        if (used) note += "  \xC2\xB7  in use";
        p.items.push_back({kProfile + f.id, f.name, note,
                           used ? Item::Good : Item::Plain, true});
    }
    const std::string name = profile_name(config_, config_.profile);
    p.items.push_back({kNew, "New profile", "Starts from nothing", Item::Plain, true});
    p.items.push_back({kCopy, "Copy this profile", "Goes on from where " + name + " is",
                       Item::Plain, true});
    p.items.push_back({kRename, "Rename this profile", name, Item::Plain, true});
    if (config_.profile > 1)
        p.items.push_back({kDelete, "Delete this profile", name, Item::Plain, true});
    p.items.push_back({kHome, "Done", "", Item::Plain, true});
    menu_.set_page(std::move(p), keep);
}

void App::show_name(int purpose, const std::string& typed) {
    view_ = View::Name;
    naming_ = purpose;
    Page p;
    p.title = purpose == kNew ? "New profile" : purpose == kCopy ? "Copy this profile" : "Rename";
    p.text = !profile_note_.empty() ? profile_note_ + "." : "Type its name.";
    if (!profile_note_.empty()) p.text_tone = Item::Bad;
    p.entry = true;
    // A suggestion, so that a gamepad alone gets by.
    p.replace = purpose != kRename && typed.empty();
    p.value = !typed.empty() ? typed
              : purpose == kRename ? profile_name(config_, config_.profile)
                                   : new_profile_name(config_);
    p.items.push_back({kNamed, purpose == kRename ? "Rename" : "Create", "", Item::Plain, true});
    p.items.push_back({kHome, "Cancel", "", Item::Plain, true});
    menu_.set_page(std::move(p));
    SDL_StartTextInput(window_);
}

void App::name_done() {
    const std::string name = menu_.value();
    std::string error;
    const int id = naming_ == kRename
                       ? (name_profile(config_, config_.profile, name, &error) ? config_.profile : 0)
                       : make_profile(config_, name, naming_ == kCopy, &error);
    if (!id) {
        profile_note_ = error;
        return show_name(naming_, name);
    }
    SDL_StopTextInput(window_);
    profile_note_.clear();
    use_profile(id);
    if (naming_ == kRename) show_profiles();
    else show_home();
}

void App::show_delete() {
    view_ = View::Delete;
    const std::string name = profile_name(config_, config_.profile);
    Page p;
    p.title = "Delete " + name + "?";
    p.text = "Its save, backups and savestates go. They are moved to the folder "
             "profiles/deleted, in case they are missed later.";
    p.items.push_back({kHome, "Keep it", "", Item::Plain, true});
    p.items.push_back({kDeleteNow, "Delete it", "", Item::Plain, true});
    p.note = to_utf8(config_.data / "profiles" / "deleted");
    menu_.set_page(std::move(p));
}

void App::use_profile(int id) {
    config_.profile = choices_.profile = id;
    write_choices(config_, choices_);
}

void App::show_save(bool keep) {
    view_ = View::Save;
    backups_ = list_backups(config_);
    Page p;
    p.title = "Save file";
    if (list_profiles(config_).size() > 1)
        p.title += " of " + profile_name(config_, config_.profile);
    const std::string when = file_when(config_.save_path());
    p.text = !save_note_.empty() ? save_note_
             : when.empty()      ? "There is no save yet; the game makes one."
                                 : "In use: " + config_.save_name + ", last saved " + when + ".";
    p.text_tone = save_note_.empty() ? Item::Plain : save_ok_ ? Item::Good : Item::Bad;
    p.items.push_back({kImport, "Import a save", "A .sav or .dsv from a flash card or an emulator",
                       Item::Plain, true});
    p.items.push_back({kExport, "Export a copy", "The game's own save, for other devices",
                       Item::Plain, !when.empty()});
    p.items.push_back({kFolder, "Open the folder", to_utf8(config_.profile_dir()), Item::Plain, true});
    for (size_t i = 0; i < backups_.size(); ++i)
        p.items.push_back({kRestore + static_cast<int>(i), "Restore the backup of " + backups_[i].when,
                           to_utf8(backups_[i].path.filename()), Item::Plain, true});
    p.note = "The save is backed up every time you play and before it is replaced.";
    menu_.set_page(std::move(p), keep);
}

#if defined(NDS_RA_CLIENT_NAME)
void App::show_retro() {
    view_ = View::Retro;
    const bool in = ra_read_account(to_utf8(retro_file()), &retro_account_);
    Page p;
    p.title = "RetroAchievements";
    p.text = !retro_note_.empty() ? retro_note_
             : in ? "Logged in as " + retro_account_.user + "."
                  : "Earn the achievements players made for these games at retroachievements.org, "
                    "on your account there. In casual mode, as with any recompiled game.";
    if (!retro_note_.empty()) p.text_tone = Item::Good;
    if (in) p.items.push_back({kRetroLogout, "Log out", retro_account_.user, Item::Plain, true});
    else p.items.push_back({kRetroLogin, "Log in", "With your account there", Item::Plain, true});
    p.items.push_back({kHome, "Done", "", Item::Plain, true});
    p.note = "While you are logged in, the site is told which game you play, when, and what you "
             "earn, and that you play it in " NDS_RA_CLIENT_NAME ". Your profile there shows it.";
    menu_.set_page(std::move(p));
}

void App::show_retro_entry(View which, const std::string& error) {
    view_ = which;
    const bool secret = which == View::RetroPassword;
    Page p;
    p.title = secret ? "Password of " + retro_user_ : "Your name at RetroAchievements";
    p.text = !error.empty() ? error
             : secret ? "It is sent to RetroAchievements this once and not kept."
                      : "Type it as you log in there.";
    if (!error.empty()) p.text_tone = Item::Bad;
    p.entry = true;
    p.secret = secret;
    p.limit = secret ? 255 : 32;
    if (!secret) p.value = retro_user_;
    p.items.push_back({kRetroNext, secret ? "Log in" : "Next", "", Item::Plain, true});
    p.items.push_back({kHome, "Cancel", "", Item::Plain, true});
    menu_.set_page(std::move(p));
    SDL_StartTextInput(window_);
}

void App::retro_next() {
    const std::string value = menu_.value();
    if (value.empty()) return;
    if (view_ == View::RetroUser) {
        retro_user_ = value;
        return show_retro_entry(View::RetroPassword);
    }
    SDL_StopTextInput(window_);
    retro_login_.begin(retro_user_, value);
    view_ = View::RetroWait;
    Page p;
    p.title = "RetroAchievements";
    p.text = "Logging in...";
    p.items.push_back({kHome, "Cancel", "", Item::Plain, true});
    menu_.set_page(std::move(p));
}

void App::retro_poll() {
    if (view_ != View::RetroWait) return;
    std::string error;
    if (!retro_login_.poll(&retro_account_, &error)) return;
    if (!error.empty()) return show_retro_entry(View::RetroUser, error);
    if (!ra_write_account(to_utf8(retro_file()), retro_account_))
        return show_message("Not logged in", "The login could not be kept in " +
                            to_utf8(retro_file()) + ".", true, View::Home);
    retro_note_ = "Logged in as " + retro_account_.user + ". It starts with the next game.";
    show_retro();
    retro_note_.clear();
}
#endif

void App::show_message(std::string title, std::string text, bool bad, View back, bool log) {
    view_ = View::Message;
    message_back_ = back;
    Page p;
    p.title = std::move(title);
    p.text = std::move(text);
    p.text_tone = bad ? Item::Bad : Item::Plain;
    p.items.push_back({kHome, "OK", "", Item::Plain, true});
    if (log) p.items.push_back({kLog, "Show the log", "", Item::Plain, true});
    menu_.set_page(std::move(p));
}

void App::go_back() {
    save_note_.clear();
    profile_note_.clear();
    if (typing()) SDL_StopTextInput(window_);
#if defined(NDS_RA_CLIENT_NAME)
    if (view_ == View::RetroWait) retro_login_.cancel();  // the answer is not waited for
    if (view_ == View::RetroUser || view_ == View::RetroPassword || view_ == View::RetroWait)
        return show_retro();
#endif
    if (view_ == View::Home || view_ == View::Setup || (view_ == View::Games && game_ < 0)) quit_ = true;
    else if (view_ == View::Message && message_back_ == View::Files) show_files();
    else if (view_ == View::Message && message_back_ == View::Save) show_save();
    else if (view_ == View::Name || view_ == View::Delete) show_profiles();
    else if (view_ == View::Group && groups_.size() > 1) {
        group_ = std::max(group_, 0);
        show_home();  // its picture
        show_states();
    } else {
        ready() ? show_home() : show_setup();
    }
}

// The callback may come on another thread: the choice travels as an event.
struct Picked {
    uint32_t event;
    int purpose;
};
void SDLCALL picked(void* user, const char* const* files, int) {
    std::unique_ptr<Picked> p(static_cast<Picked*>(user));
    if (!files || !files[0]) return;
    SDL_Event e{};
    e.type = p->event;
    e.user.code = p->purpose;
    e.user.data1 = SDL_strdup(files[0]);
    SDL_PushEvent(&e);
}

void App::choose(int purpose) {
    static const SDL_DialogFileFilter kGame[] = {{"Nintendo DS games", "nds;srl"}, {"All files", "*"}};
    static const SDL_DialogFileFilter kDump[] = {{"Dumps", "bin;rom"}, {"All files", "*"}};
    static const SDL_DialogFileFilter kSaves[] = {{"Saves", "sav;dsv"}, {"All files", "*"}};
    auto* p = new Picked{picked_event_, purpose};
    if (purpose == kExport) {
        const std::string name = to_utf8(config_.save_path().stem()) + "-export.sav";
        SDL_ShowSaveFileDialog(picked, p, window_, kSaves, 2, name.c_str());
        return;
    }
    const auto* filters = purpose == kImport ? kSaves : purpose - kChoose == static_cast<int>(kRom) ? kGame : kDump;
    std::string where;
    if (purpose >= kChoose && purpose - kChoose < static_cast<int>(kFileCount)) {
        std::error_code ec;
        const fs::path dir = choices_.paths[purpose - kChoose].parent_path();
        if (fs::is_directory(dir, ec)) where = to_utf8(dir) + (dir.has_filename() ? "\\" : "");
#if !defined(_WIN32)
        std::replace(where.begin(), where.end(), '\\', '/');
#endif
    }
    SDL_ShowOpenFileDialog(picked, p, window_, filters, 2, where.empty() ? nullptr : where.c_str(),
                           false);
}

void App::choose_folder(int purpose) {
    const std::string from = purpose == kMove ? to_utf8(library_.data) : std::string();
    SDL_ShowOpenFolderDialog(picked, new Picked{picked_event_, purpose}, window_,
                             from.empty() ? nullptr : from.c_str(), false);
}

// A wrong file does not replace a right one.
bool App::take_file(File file, const fs::path& path) {
    const FileState s = check_file(config_, file, path);
    if (!s.ok && states_[file].ok) return false;
    choices_.paths[file] = path;
    if (file == kRom) choices_.checked = s.ok ? file_stamp(path) : std::string();
    states_[file] = s;
    write_choices(config_, choices_);
    return s.ok;
}

// A game file of another game in the list: kept as that one's. Its index, or -1.
int App::take_other_game(const fs::path& path) {
    for (size_t i = 0; i < library_.games.size(); ++i) {
        const Config& c = library_.games[i];
        if (c.sha1 == config_.sha1 || !check_file(c, kRom, path).ok) continue;
        Choices choices = read_choices(c);
        choices.paths[kRom] = path;
        choices.checked = file_stamp(path);
        write_choices(c, choices);
        return static_cast<int>(i);
    }
    return -1;
}

void App::take_paths(const std::vector<std::string>& paths) {
    std::vector<fs::path> files;
    for (const std::string& s : paths) {
        const fs::path p = from_utf8(s);
        std::error_code ec;
        if (fs::is_directory(p, ec)) return find(p);
        files.push_back(p);
    }
    const bool first = game_ < 0;
    if (first) use_game(0);
    int found = 0, own_game = 0, other_game = -1;
    std::string wrong;
    for (const fs::path& f : files) {
        std::string ext = to_utf8(f.extension());
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (ext == ".sav" || ext == ".dsv") {
            if (files.size() > 1) continue;
            if (first) {
                game_ = -1;
                return show_message("Not yet", "Choose the game's own files first.", false, View::Home);
            }
            const SaveResult r = import_save(config_, f);
            save_note_ = r.message;
            save_ok_ = r.ok;
            show_save();
            return;
        }
        const File file = identify_file(f);
        if (file == kFileCount) {
            wrong = to_utf8(f.filename()) + " is none of the files the game needs.";
        } else if (take_file(file, f)) {
            ++found;
            own_game += file == kRom;
        } else if (const int other = file == kRom ? take_other_game(f) : -1; other >= 0) {
            ++found;
            other_game = other;
        } else {
            const FileState s = check_file(config_, file, f);
            wrong = to_utf8(f.filename()) + ": " + s.note + ".";
        }
    }
    if (found == 0) {
        if (first) game_ = -1;
        return show_message("Not that one", wrong, true, ready() ? View::Files : View::Home);
    }
    if (first) return show_start();
    if (other_game >= 0 && !own_game) use_game(other_game);
    if (view_ == View::Setup) return ready() ? show_home() : show_setup();
    show_files();
}

void App::act(int action) {
    if (action == Menu::kBack) return go_back();
    if (action >= kGroup) return show_group(action - kGroup);
    if (action >= kState)
        return play(true, shown_states_[static_cast<size_t>(action - kState)].file,
                    shown_states_[static_cast<size_t>(action - kState)].apart);
    if (action == kStates) {
        group_ = -1;
        return show_states();
    }
    if (action >= kGame) {
        use_game(action - kGame);
        return ready() ? show_home() : show_setup();
    }
    if (action >= kProfile) {
        use_profile(action - kProfile);
        profile_note_.clear();
        return show_home();
    }
    if (action >= kRestore) {
        const size_t i = static_cast<size_t>(action - kRestore);
        if (i >= backups_.size()) return;
        const std::string when = backups_[i].when;
        const SaveResult r = import_save(config_, backups_[i].path);
        save_ok_ = r.ok;
        save_note_ = r.ok ? "The backup of " + when + " is back in place." : r.message;
        return show_save();
    }
    if (action >= kChoose || action == kImport || action == kExport) return choose(action);
    switch (action) {
    case kContinue: return play(true);
    case kPlay: return play(false);
    case kFiles: return show_files();
    case kFind: case kMove: return choose_folder(action);
    case kSave: return show_save();
    case kProfiles: return show_profiles();
    case kGames: return show_games();
#if defined(NDS_RA_CLIENT_NAME)
    case kRetro: return show_retro();
    case kRetroLogin: return show_retro_entry(View::RetroUser);
    case kRetroNext: return retro_next();
    case kRetroLogout: {
        std::error_code ec;
        fs::remove(retro_file(), ec);
        return show_retro();
    }
#endif
    case kNew: case kCopy: case kRename:
        profile_note_.clear();
        return show_name(action);
    case kNamed: return name_done();
    case kDelete: return show_delete();
    case kDeleteNow: {
        std::string error;
        if (remove_profile(config_, config_.profile, &error)) use_profile(1);
        profile_note_ = error;
        return show_profiles();
    }
    case kQuit: quit_ = true; return;
    case kHome: return go_back();
    case kFolder: case kLog: {
        std::string url = to_utf8(action == kFolder ? config_.profile_dir() : last_log_);
        std::replace(url.begin(), url.end(), '\\', '/');
        SDL_OpenURL(("file:///" + url.substr(url[0] == '/')).c_str());
        return;
    }
    default: return;
    }
}

void App::play(bool resume, const fs::path& state, bool apart) {
    check_files();
    if (!ready()) return show_setup();
    std::error_code ec;
    if (!fs::exists(config_.runner, ec))
        return show_message("The game is not built",
                            "Missing: " + to_utf8(config_.runner), true, View::Home);
    std::string error;
    Config config = config_;
    config.apart = apart;
    if (apart) {  // on a copy of the save, the first time
        fs::create_directories(config.profile_dir(), ec);
        if (!fs::exists(config.save_path(), ec))
            fs::copy_file(config_.save_path(), config.save_path(), ec);
    } else if (!back_up_save(config_, &error)) {
        return show_message("Not started", error, true, View::Home);
    }
    fs::create_directories(config_.work, ec);
    for (const fs::path& d : config_.make_dirs) fs::create_directories(d, ec);
    Launch launch = build_launch(config, choices_, resume, state);
#if defined(NDS_RA_CLIENT_NAME)
    if (!apart && fs::exists(retro_file(), ec))
        launch.args.insert(launch.args.end(), {"--retroachievements", to_utf8(retro_file())});
#endif
    last_log_ = launch.log;
    note_last_game(library_, game_);
    Process process;
    if (!process.start(config_, launch))
        return show_message("Not started", "Windows could not start " + to_utf8(config_.runner),
                            true, View::Home);
    SDL_HideWindow(window_);
    int code = 0;
    while (!process.ended(&code)) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {}  // the pad belongs to the game now
        SDL_Delay(100);
    }
    if (code == 0) {
        quit_ = true;
        return;
    }
    const std::string reason = failure_reason(launch.log);
    show_message("The game stopped",
                 reason.empty() ? "It ended unexpectedly (code " + std::to_string(code) +
                                      "). The log has the details."
                                : reason,
                 true, View::Home, true);
    SDL_ShowWindow(window_);
    SDL_RaiseWindow(window_);
}

void App::handle(const SDL_Event& e) {
    if (e.type == picked_event_) {
        char* file = static_cast<char*>(e.user.data1);
        const fs::path path = from_utf8(file);
        SDL_free(file);
        if (e.user.code == kFind) {
            find(path);
        } else if (e.user.code == kMove) {
            move(path);
        } else if (e.user.code == kImport) {
            const SaveResult r = import_save(config_, path);
            save_note_ = r.message;
            save_ok_ = r.ok;
            show_save();
        } else if (e.user.code == kExport) {
            std::error_code ec;
            fs::copy_file(config_.save_path(), path, fs::copy_options::overwrite_existing, ec);
            save_ok_ = !ec;
            save_note_ = ec ? "The copy could not be written." : "Copied to " + to_utf8(path) + ".";
            show_save(true);
        } else {
            const File file = static_cast<File>(e.user.code - kChoose);
            const bool taken = take_file(file, path);
            const int other = taken || file != kRom ? -1 : take_other_game(path);
            if (other >= 0) {
                use_game(other);
                show_files();
            } else if (!taken && states_[file].ok)
                show_message("Not that one", check_file(config_, file, path).note + ".", true,
                             View::Files);
            else
                show_files(true);
        }
        return;
    }
    switch (e.type) {
    case SDL_EVENT_QUIT: quit_ = true; break;
    case SDL_EVENT_DROP_FILE:
        if (e.drop.data) dropped_.push_back(e.drop.data);
        break;
    case SDL_EVENT_DROP_COMPLETE:
        if (!dropped_.empty()) take_paths(dropped_);
        dropped_.clear();
        break;
    case SDL_EVENT_KEY_DOWN:
        menu_.set_pad(false);
        if (typing()) {  // letters are typed
            switch (e.key.key) {
            case SDLK_UP: menu_.input(Input::Up); break;
            case SDLK_DOWN: case SDLK_TAB: menu_.input(Input::Down); break;
            case SDLK_RETURN: case SDLK_KP_ENTER:
                if (!e.key.repeat) menu_.input(Input::Accept);
                break;
            case SDLK_ESCAPE: menu_.input(Input::Back); break;
            case SDLK_BACKSPACE: menu_.erase(); break;
            case SDLK_V:
                if (e.key.mod & SDL_KMOD_CTRL)
                    if (char* text = SDL_GetClipboardText()) {
                        menu_.type(text);
                        SDL_free(text);
                    }
                break;
            default: break;
            }
            break;
        }
        switch (e.key.key) {
        case SDLK_UP: case SDLK_W: menu_.input(Input::Up); break;
        case SDLK_DOWN: case SDLK_S: case SDLK_TAB: menu_.input(Input::Down); break;
        case SDLK_PAGEUP: menu_.input(Input::PageUp); break;
        case SDLK_PAGEDOWN: menu_.input(Input::PageDown); break;
        case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE:
            if (!e.key.repeat) menu_.input(Input::Accept);
            break;
        case SDLK_ESCAPE: case SDLK_BACKSPACE:
            if (!e.key.repeat) menu_.input(Input::Back);
            break;
        default: break;
        }
        break;
    case SDL_EVENT_TEXT_INPUT:
        if (typing()) menu_.type(e.text.text);
        break;
    case SDL_EVENT_GAMEPAD_ADDED: SDL_OpenGamepad(e.gdevice.which); break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        menu_.set_pad(true, pad_style(e.gbutton.which));
        switch (e.gbutton.button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP: menu_.input(Input::Up); break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: menu_.input(Input::Down); break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: menu_.input(Input::PageUp); break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: menu_.input(Input::PageDown); break;
        case SDL_GAMEPAD_BUTTON_SOUTH: case SDL_GAMEPAD_BUTTON_START:
            menu_.input(Input::Accept);
            break;
        // B leaves a page, not the window.
        case SDL_GAMEPAD_BUTTON_EAST:
            if (view_ != View::Home) menu_.input(Input::Back);
            break;
        default: break;
        }
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (e.gaxis.axis != SDL_GAMEPAD_AXIS_LEFTY) break;
        if (std::abs(e.gaxis.value) < 12000) {
            stick_ = false;
        } else if (!stick_ && std::abs(e.gaxis.value) > 18000) {
            stick_ = true;
            menu_.set_pad(true, pad_style(e.gaxis.which));
            menu_.input(e.gaxis.value < 0 ? Input::Up : Input::Down);
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        const float d = SDL_GetWindowPixelDensity(window_);
        const bool press = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        menu_.set_pad(false);
        menu_.pointer_move((press ? e.button.x : e.motion.x) * d,
                           (press ? e.button.y : e.motion.y) * d);
        if (press && e.button.button == SDL_BUTTON_LEFT) menu_.pointer_down();
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: menu_.wheel(e.wheel.y); break;
    default: break;
    }
}

void App::draw() {
    int w = 0, h = 0;
    SDL_GetRenderOutputSize(renderer_, &w, &h);
    if (w < 1 || h < 1) return;
    if (!texture_ || w != texture_w_ || h != texture_h_) {
        SDL_DestroyTexture(texture_);
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888,
                                     SDL_TEXTUREACCESS_STREAMING, w, h);
        texture_w_ = w;
        texture_h_ = h;
    }
    SDL_UpdateTexture(texture_, nullptr, menu_.render(w, h).data(), w * 4);
    SDL_RenderTexture(renderer_, texture_, nullptr, nullptr);
    SDL_RenderPresent(renderer_);
}

int App::run(const fs::path& config_path) {
    config_path_ = config_path;
    if (!open_library()) return 1;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        message_box("Not started", SDL_GetError());
        return 1;
    }
    picked_event_ = SDL_RegisterEvents(1);
    const char* base = SDL_GetBasePath();
    const std::string fonts = std::string(base ? base : "") + "fonts/";
    if (!menu_.init(fonts + "LatoLatin-Regular.ttf", fonts + "LatoLatin-Bold.ttf")) {
        message_box("Not started", "Missing: " + fonts + "LatoLatin-Regular.ttf");
        return 1;
    }
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale <= 0) scale = 1;
    if (!SDL_CreateWindowAndRenderer(library_.title.c_str(), static_cast<int>(1100 * scale),
                                     static_cast<int>(700 * scale),
                                     SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY,
                                     &window_, &renderer_)) {
        message_box("Not started", SDL_GetError());
        return 1;
    }
    SDL_SetWindowMinimumSize(window_, 640, 420);
    show_start();
    bool redraw = true;
    while (!quit_) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, view_ == View::RetroWait ? 30 : 250)) {
            do {
                if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST)
                    redraw = true;
                handle(e);
                if (const int action = menu_.take_action()) act(action);
            } while (!quit_ && SDL_PollEvent(&e));
        }
#if defined(NDS_RA_CLIENT_NAME)
        retro_poll();
#endif
        show_state_picture();
        if (!quit_ && (redraw || menu_.dirty())) draw();
        redraw = false;
    }
    SDL_Quit();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string config = argc > 1 ? argv[1] : NDS_START_CONFIG;
    if (config.empty()) {
        message_box("Not started", "Usage: nds_start config.toml");
        return 1;
    }
    App app;
    return app.run(start::from_utf8(config));
}
