#include "start_files.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <tuple>

#include "sha1.h"
#include "toml.hpp"

namespace start {
namespace {

constexpr size_t kBackupsKept = 30;
constexpr char kChapterStart[] = "Start of the chapter";

std::vector<uint8_t> read_all(const fs::path& path, size_t limit = SIZE_MAX) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) return {};
    std::vector<uint8_t> data(static_cast<size_t>(std::min<uintmax_t>(size, limit)));
    f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<size_t>(std::max<std::streamsize>(f.gcount(), 0)));
    return data;
}

// Written beside it first, so a full disk or a crash leaves the old file.
bool write_all(const fs::path& path, const void* data, size_t size) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path temp = path;
    temp += ".new";
    {
        std::ofstream f(temp, std::ios::binary | std::ios::trunc);
        if (!f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size)) ||
            !f.flush())
            return false;
    }
    fs::rename(temp, path, ec);
    if (ec) fs::remove(temp, ec);
    return !ec || fs::exists(path);
}

std::string replace_all(std::string text, const std::string& from, const std::string& to) {
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size())
        text.replace(at, from.size(), to);
    return text;
}

std::string expand(const Config& c, std::string text) {
    text = replace_all(text, "{root}", to_utf8(c.root));
    text = replace_all(text, "{data}", to_utf8(c.data));
    text = replace_all(text, "{profile}", to_utf8(c.profile_dir()));
    return replace_all(text, "{time}", now_stamp());
}

fs::path resolve(const fs::path& base, const std::string& text) {
    if (text.empty()) return {};
    return (base / from_utf8(text)).lexically_normal().make_preferred();
}

std::string region_name(char letter) {
    switch (letter) {
    case 'E': return "American";
    case 'P': case 'X': case 'Y': return "European";
    case 'J': return "Japanese";
    case 'K': return "Korean";
    case 'D': return "German";
    case 'F': return "French";
    case 'I': return "Italian";
    case 'S': return "Spanish";
    default: return {};
    }
}

std::tm local_time(std::time_t t) {
    std::tm out{};
#if defined(_WIN32)
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

std::string format_time(std::time_t t, const char* format) {
    const std::tm tm = local_time(t);
    char text[64];
    return std::string(text, std::strftime(text, sizeof(text), format, &tm));
}

bool same_bytes(const uint8_t* p, size_t n) {
    return std::all_of(p, p + n, [&](uint8_t v) { return v == p[0]; });
}

FileState check_rom(const Config& c, const fs::path& path, uintmax_t size) {
    const std::vector<uint8_t> head = read_all(path, 0x200);
    if (head.size() >= 4 && (!std::memcmp(head.data(), "PK\3\4", 4) ||
                             !std::memcmp(head.data(), "7z\xBC\xAF", 4) ||
                             !std::memcmp(head.data(), "Rar!", 4)))
        return {false, "This is an archive: unpack it and choose the .nds file inside"};
    if (head.size() < 0x200 || size < 0x8000)
        return {false, "This is not a Nintendo DS game"};
    std::string name, code;
    for (int i = 0; i < 12 && head[i] >= 0x20 && head[i] < 0x7F; ++i)
        name += static_cast<char>(head[i]);
    for (int i = 12; i < 16; ++i)
        code += head[i] >= 0x20 && head[i] < 0x7F ? static_cast<char>(head[i]) : '?';
    if (code.find('?') != std::string::npos) return {false, "This is not a Nintendo DS game"};
    if (!c.game_code.empty() && code != c.game_code) {
        if (code.compare(0, 3, c.game_code, 0, 3) != 0)
            return {false, "This is another game (" + name + ")"};
        const std::string is = region_name(code[3]), wants = region_name(c.game_code[3]);
        return {false, "This is the " + (is.empty() ? "wrong" : is) + " version; the " +
                           (wants.empty() ? c.game_code : wants) + " one is needed"};
    }
    const std::vector<uint8_t> rom = read_all(path);
    if (rom.size() != size) return {false, "The file can't be read"};
    if (gba::sha1(rom.data(), rom.size()).hex() == c.sha1) return {true, {}};
    if ((size & (size - 1)) != 0)
        return {false, "The right game, but trimmed: an untrimmed copy is needed"};
    return {false, "The right game, but changed or damaged: dump the cartridge again"};
}

bool parse(const fs::path& file, toml::table* out, std::string* error) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        *error = "Missing: " + to_utf8(file);
        return false;
    }
    try {
        *out = toml::parse(stream, to_utf8(file));
    } catch (const toml::parse_error& e) {
        *error = to_utf8(file.filename()) + ": " + std::string(e.description());
        return false;
    }
    return true;
}

void merge(toml::table* into, const toml::table& from) {
    for (const auto& [key, value] : from) {
        toml::node* old = into->get(key);
        if (old && old->is_table() && value.is_table())
            merge(old->as_table(), *value.as_table());
        else if (old && key == "option" && old->is_array() && value.is_array())
            for (const auto& o : *value.as_array()) old->as_array()->push_back(o);
        else
            into->insert_or_assign(key, value);
    }
}

// The config, and over it what this PC has differently.
bool parse_with_local(const fs::path& file, toml::table* out, std::string* error) {
    if (!parse(file, out, error)) return false;
    fs::path local = file;
    local.replace_extension(".local.toml");
    std::error_code ec;
    if (!fs::exists(local, ec)) return true;
    toml::table own;
    if (!parse(local, &own, error)) return false;
    merge(out, own);
    return true;
}

constexpr char kMovedTo[] = "moved-to.txt";

// `path` where `to` is now what `from` was; itself when it is not in there.
fs::path rebased(const fs::path& path, const fs::path& from, const fs::path& to) {
    const fs::path in = path.lexically_relative(from);
    if (in.empty() || *in.begin() == "..") return path;
    return in == "." ? to : to / in;
}

fs::path folder_of(const fs::path& file) {
    std::error_code ec;
    return fs::absolute(file, ec).parent_path().lexically_normal();
}

}  // namespace

std::string to_utf8(const fs::path& path) {
    const auto s = path.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

fs::path from_utf8(const std::string& text) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

bool read_config(const fs::path& file, Config* out, std::string* error) {
    *out = Config{};
    toml::table t;
    if (!parse_with_local(file, &t, error)) return false;
    Config& c = *out;
    c.root = folder_of(file);
    auto text = [](const toml::node_view<toml::node>& n, const char* otherwise = "") {
        return n.value_or(std::string(otherwise));
    };
    auto list = [](const toml::node_view<toml::node>& n) {
        std::vector<std::string> v;
        if (const toml::array* a = n.as_array())
            for (const auto& e : *a)
                if (auto s = e.value<std::string>()) v.push_back(*s);
        return v;
    };
    c.title = text(t["title"]);
    c.sha1 = text(t["game"]["sha1"]);
    c.game_code = text(t["game"]["code"]);
    c.runner = resolve(c.root, text(t["paths"]["runner"]));
    c.data = resolve(c.root, text(t["paths"]["data"], "data"));
    c.work = resolve(c.root, text(t["paths"]["work"], "logs"));
    for (const std::string& s : list(t["paths"]["path"])) c.path.push_back(resolve(c.root, s));
    for (const std::string& s : list(t["paths"]["make_dirs"]))
        c.make_dirs.push_back(resolve(c.root, s));
    c.save_name = text(t["save"]["name"], "game.sav");
    c.save_size = static_cast<uint32_t>(t["save"]["size"].value_or(int64_t{0}));
    c.save_magic = text(t["save"]["magic"]);
    c.states_dir = text(t["paths"]["states"], "states");
    c.profiles_text = text(t["profiles"]["text"]);
    c.library = resolve(c.root, text(t["library"]["folder"]));
    c.library_text = text(t["library"]["text"]);
    c.library_mark = text(t["library"]["mark"], "played apart");
    if (const toml::table* env = t["library"]["env"].as_table())
        for (const auto& [k, v] : *env)
            if (auto s = v.value<std::string>())
                c.library_env.emplace_back(std::string(k.str()), *s);
    const char* keys[kFileCount] = {"game", "bios9", "bios7", "firmware"};
    for (int i = 0; i < kFileCount; ++i)
        c.defaults[i] = resolve(c.root, text(t["defaults"][keys[i]]));
    for (const std::string& s : list(t["defaults"]["folders"]))
        c.look_in.push_back(resolve(c.root, s));
    if (const toml::array* options = t["option"].as_array())
        for (const auto& node : *options) {
            const toml::table* o = node.as_table();
            if (!o) continue;
            Option option;
            option.if_exists = (*o)["if_exists"].value_or(std::string());
            if (const toml::array* a = (*o)["args"].as_array())
                for (const auto& e : *a)
                    if (auto s = e.value<std::string>()) option.args.push_back(*s);
            if (const toml::table* env = (*o)["env"].as_table())
                for (const auto& [k, v] : *env)
                    if (auto s = v.value<std::string>())
                        option.env.emplace_back(std::string(k.str()), *s);
            c.options.push_back(std::move(option));
        }
    if (c.title.empty() || c.sha1.size() != 40 || c.runner.empty()) {
        *error = to_utf8(file.filename()) + ": title, game.sha1 and paths.runner are needed";
        return false;
    }
    return true;
}

namespace {
bool read_games(const fs::path& file, Library* out, std::string* error) {
    *out = Library{};
    toml::table t;
    if (!parse_with_local(file, &t, error)) return false;
    const toml::array* games = t["games"].as_array();
    if (!games) {
        Config c;
        if (!read_config(file, &c, error)) return false;
        out->title = c.title;
        out->data = c.data;
        out->games.push_back(std::move(c));
        return true;
    }
    const fs::path root = folder_of(file);
    out->title = t["title"].value_or(std::string("Games"));
    out->data = resolve(root, t["paths"]["data"].value_or(std::string("data")));
    const fs::path runner = resolve(root, t["paths"]["runner"].value_or(std::string()));
    for (const auto& g : *games) {
        Config c;
        if (!read_config(resolve(root, g.value_or(std::string())), &c, error)) return false;
        if (!runner.empty()) c.runner = runner;
        // A save, its backups and start.txt are found by their folder.
        for (const Config& other : out->games)
            if (other.data == c.data) {
                *error = other.title + " and " + c.title + " have the same data folder: " +
                         to_utf8(c.data);
                return false;
            }
        out->games.push_back(std::move(c));
    }
    if (out->games.empty()) *error = to_utf8(file.filename()) + ": no games";
    return !out->games.empty();
}
}  // namespace

bool read_library(const fs::path& file, Library* out, std::string* error) {
    if (!read_games(file, out, error)) return false;
    out->home = out->data;
    std::ifstream f(out->home / kMovedTo, std::ios::binary);
    std::string line;
    if (!std::getline(f, line)) return true;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const fs::path to = from_utf8(line);
    std::error_code ec;
    // Not a new, empty one in its place: that would look like a lost save.
    if (!fs::is_directory(to, ec)) {
        *error = "The folder with your saves and settings is not there:\n" + line +
                 "\n\nConnect its drive or put it back. To start with an empty one, delete\n" +
                 to_utf8(out->home / kMovedTo);
        return false;
    }
    for (Config& c : out->games) c.data = rebased(c.data, out->home, to);
    out->data = to;
    return true;
}

bool move_data(const Library& library, const fs::path& folder, bool* had_files,
               std::string* error) {
    std::error_code ec;
    const fs::path from = fs::weakly_canonical(library.data, ec);
    const fs::path to = fs::weakly_canonical(folder, ec);
    const auto within = [](const fs::path& path, const fs::path& in) {
        const fs::path r = path.lexically_relative(in);
        return !r.empty() && *r.begin() != "..";
    };
    *had_files = false;
    if (to == from) return true;
    if (within(to, from) || within(from, to)) {
        *error = "Choose a folder that is not inside the present one, nor around it";
        return false;
    }
    bool used = fs::exists(to / "last-game.txt", ec);
    for (const Config& c : library.games)
        used = used || fs::exists(rebased(c.data, library.data, to) / "start.txt", ec);
    *had_files = used;
    if (!used) {
        const auto failed = [&](const fs::path& path) {
            *error = "Could not copy " + to_utf8(path) + ". The files stay where they were";
            return false;
        };
        fs::create_directories(to, ec);
        fs::recursive_directory_iterator it(from, ec), end;
        if (ec && fs::exists(from)) return failed(from);
        for (; it != end; it.increment(ec)) {
            if (ec) return failed(from);
            const fs::path& p = it->path();
            const fs::path target = to / p.lexically_relative(from);
            if (it->is_directory(ec)) {
                fs::create_directories(target, ec);
                if (ec) return failed(p);
                continue;
            }
            const std::string name = to_utf8(p.filename());
            // The games stay where the player has them.
            if (name == "start.lock" || name == kMovedTo || identify_file(p) == kRom) continue;
            if (fs::exists(target, ec)) return failed(p);  // another's file
            if (!fs::copy_file(p, target, ec) || ec) return failed(p);
            const auto time = fs::last_write_time(p, ec);
            if (!ec) fs::last_write_time(target, time, ec);
            ec.clear();
        }
    }
    if (to == fs::weakly_canonical(library.home, ec)) {
        fs::remove(library.home / kMovedTo, ec);
        if (!ec) return true;
    } else {
        const std::string line = to_utf8(to) + "\n";
        if (write_all(library.home / kMovedTo, line.data(), line.size())) return true;
    }
    *error = "Could not write in " + to_utf8(library.home);
    return false;
}

int last_game(const Library& library) {
    if (library.games.size() == 1) return 0;
    std::ifstream f(library.data / "last-game.txt", std::ios::binary);
    std::string sha1;
    f >> sha1;
    for (size_t i = 0; i < library.games.size(); ++i)
        if (library.games[i].sha1 == sha1) return static_cast<int>(i);
    return -1;
}

void note_last_game(const Library& library, int index) {
    if (library.games.size() == 1) return;
    const std::string line = library.games[static_cast<size_t>(index)].sha1 + "\n";
    write_all(library.data / "last-game.txt", line.data(), line.size());
}

const char* file_label(File file) {
    switch (file) {
    case kRom: return "Game";
    case kBios9: return "ARM9 BIOS";
    case kBios7: return "ARM7 BIOS";
    case kFirmware: return "Firmware";
    default: return "";
    }
}

std::string game_region(const Config& config) {
    return config.game_code.size() == 4 ? region_name(config.game_code[3]) : std::string();
}

FileState check_file(const Config& config, File file, const fs::path& path) {
    if (path.empty()) return {false, "Not chosen yet"};
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return {false, "Not found: " + to_utf8(path)};
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) return {false, "The file can't be read"};
    if (file == kRom) return check_rom(config, path, size);
    const File is = identify_file(path);
    if (is != file && is != kFileCount)
        return {false, std::string("This is the ") + file_label(is) + (is == kRom ? "" : " file")};
    if (file == kFirmware) {
        if (size == 512u * 1024)
            return {false, "This is an iQue DS's firmware; one from a DS or DS Lite is needed"};
        if (size != 128u * 1024 && size != 256u * 1024)
            return {false, "A firmware dump has 256 KB; this has " + std::to_string(size / 1024)};
        const std::vector<uint8_t> head = read_all(path, 0x20);
        if (head.size() < 0x20 || std::memcmp(&head[8], "MAC", 3) != 0)
            return {false, "This is not a firmware dump of a DS or DS Lite"};
        return {true, {}};
    }
    const size_t want = file == kBios9 ? 4096 : 16384;
    if (size != want)
        return {false, "The file must have " + std::to_string(want / 1024) + " KB; this has " +
                           std::to_string((size + 1023) / 1024)};
    const std::vector<uint8_t> data = read_all(path);
    const char* sha1 = file == kBios9 ? "bfaac75f101c135e32e2aaf541de6b1be4c8c62d"
                                      : "24f67bdea115a2c847c8813a262502ee1607b7df";
    if (gba::sha1(data.data(), data.size()).hex() != sha1)
        return {false, "The contents are not a DS's BIOS (a bad dump, or a free replacement)"};
    return {true, {}};
}

File identify_file(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return kFileCount;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) return kFileCount;
    if (size == 4096) return kBios9;
    if (size == 16384) return kBios7;
    std::string ext = to_utf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (ext == ".nds" || ext == ".srl") return kRom;
    if (size == 128u * 1024 || size == 256u * 1024 || size == 512u * 1024) {
        const std::vector<uint8_t> head = read_all(path, 0x20);
        return head.size() == 0x20 && !std::memcmp(&head[8], "MAC", 3) ? kFirmware : kFileCount;
    }
    return kFileCount;
}

std::string file_stamp(const fs::path& path) {
    std::error_code ec;
    const uintmax_t size = fs::file_size(path, ec);
    if (ec) return {};
    const auto time = fs::last_write_time(path, ec);
    if (ec) return {};
    return std::to_string(size) + ":" + std::to_string(time.time_since_epoch().count());
}

Choices read_choices(const Config& config) {
    Choices c;
    std::error_code ec;
    for (int i = 0; i < kFileCount; ++i)
        if (fs::is_regular_file(config.defaults[i], ec)) c.paths[i] = config.defaults[i];
    std::ifstream f(config.data / "start.txt", std::ios::binary);
    const char* keys[kFileCount] = {"game=", "bios9=", "bios7=", "firmware="};
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        for (int i = 0; i < kFileCount; ++i)
            if (line.rfind(keys[i], 0) == 0 && line.size() > std::strlen(keys[i]))
                c.paths[i] = from_utf8(line.substr(std::strlen(keys[i])));
        if (line.rfind("checked=", 0) == 0) c.checked = line.substr(8);
        if (line.rfind("profile=", 0) == 0) c.profile = std::atoi(line.c_str() + 8);
    }
    if (c.profile < 1 || !fs::is_directory(config.profile_dir(c.profile), ec)) c.profile = 1;
    return c;
}

bool write_choices(const Config& config, const Choices& choices) {
    std::string text;
    const char* keys[kFileCount] = {"game=", "bios9=", "bios7=", "firmware="};
    for (int i = 0; i < kFileCount; ++i)
        if (!choices.paths[i].empty()) text += keys[i] + to_utf8(choices.paths[i]) + "\n";
    text += "checked=" + choices.checked + "\nprofile=" + std::to_string(choices.profile) + "\n";
    return write_all(config.data / "start.txt", text.data(), text.size());
}

std::array<FileState, kFileCount> check_files(const Config& config, Choices* choices) {
    std::array<FileState, kFileCount> out;
    for (int i = 0; i < kFileCount; ++i) {
        const fs::path& path = choices->paths[i];
        const std::string stamp = i == kRom ? file_stamp(path) : std::string();
        if (i == kRom && !stamp.empty() && stamp == choices->checked) {
            out[i] = {true, {}};
            continue;
        }
        out[i] = check_file(config, static_cast<File>(i), path);
        if (i != kRom) continue;
        const std::string checked = out[i].ok ? stamp : std::string();
        if (checked == choices->checked) continue;
        choices->checked = checked;
        write_choices(config, *choices);
    }
    return out;
}

Found find_files(const Library& library, const fs::path& folder) {
    constexpr int kDeep = 4, kMost = 50000;  // a whole drive is not waited for
    Found found;
    const size_t games = library.games.size();
    std::vector<Choices> choices(games);
    std::vector<std::array<FileState, kFileCount>> states(games);
    for (size_t g = 0; g < games; ++g) {
        choices[g] = read_choices(library.games[g]);
        states[g] = check_files(library.games[g], &choices[g]);
    }
    std::string wrong, packed;
    std::error_code ec;
    int seen = 0;
    for (fs::recursive_directory_iterator
             it(folder, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end && ++seen < kMost; it.increment(ec)) {
        std::error_code skip;
        if (it->is_directory(skip)) {
            if (it.depth() + 1 >= kDeep) it.disable_recursion_pending();
            continue;
        }
        const fs::path& path = it->path();
        const std::string ext = to_utf8(path.extension());
        if (ext == ".zip" || ext == ".7z" || ext == ".rar") packed = to_utf8(path.filename());
        const File file = identify_file(path);
        if (file == kFileCount) continue;
        bool taken = false;
        for (size_t g = 0; g < games; ++g) {
            if (states[g][file].ok) continue;
            const FileState s = check_file(library.games[g], file, path);
            if (!s.ok) {
                // Other games are no mistake; another version of this one is.
                if (file == kRom && s.note.rfind("This is another game", 0) != 0 &&
                    s.note.rfind("This is not", 0) != 0)
                    wrong = to_utf8(path.filename()) + ": " + s.note + ".";
                continue;
            }
            states[g][file] = s;
            choices[g].paths[file] = path;
            if (file == kRom) choices[g].checked = file_stamp(path);
            write_choices(library.games[g], choices[g]);
            taken = true;
        }
        found.files += taken;
    }
    const bool lacks_game = std::any_of(states.begin(), states.end(),
                                        [](const auto& s) { return !s[kRom].ok; });
    if (!lacks_game) return found;
    found.note = wrong;
    if (wrong.empty() && !packed.empty())
        found.note = "A game still packed is not found: unpack it first (" + packed + ").";
    return found;
}

std::vector<uint8_t> convert_save(const Config& config, std::vector<uint8_t> data,
                                  std::string* error) {
    static const char kDesmume[] = "|-DESMUME SAVE-|";
    constexpr size_t kDesmumeTrailer = 122;
    if (data.size() >= kDesmumeTrailer &&
        !std::memcmp(&data[data.size() - 16], kDesmume, 16))
        data.resize(data.size() - kDesmumeTrailer);
    if (data.empty()) {
        *error = "The file is empty or can't be read";
        return {};
    }
    const size_t size = config.save_size;
    if (size && data.size() < size) {
        *error = "This is too small for a save of this game";
        return {};
    }
    if (size && data.size() > size) {
        // Padding, or the same save again.
        const uint8_t* rest = &data[size];
        const size_t n = data.size() - size;
        const bool repeated = n % size == 0 && !std::memcmp(rest, data.data(), size);
        if (!same_bytes(rest, n) && !repeated) {
            *error = "This is not a save of this game";
            return {};
        }
        data.resize(size);
    }
    const std::string& magic = config.save_magic;
    if (data.size() < magic.size() || std::memcmp(data.data(), magic.data(), magic.size())) {
        *error = same_bytes(data.data(), data.size()) ? "This save is empty"
                                                      : "This is not a save of this game";
        return {};
    }
    return data;
}

bool has_save(const Config& config) {
    const std::vector<uint8_t> save = read_all(config.save_path());
    return !save.empty() && !same_bytes(save.data(), save.size());
}

std::vector<Backup> list_backups(const Config& config) {
    std::vector<Backup> out;
    std::error_code ec;
    for (fs::directory_iterator it(config.backup_dir(), ec), end; !ec && it != end;
         it.increment(ec))
        if (it->path().extension() == ".sav") out.push_back({it->path(), {}});
    // Named by date, so by name is by age.
    std::sort(out.begin(), out.end(), [](const Backup& a, const Backup& b) {
        return a.path.stem() > b.path.stem();
    });
    for (Backup& b : out) b.when = file_when(b.path);
    return out;
}

bool back_up_save(const Config& config, std::string* error) {
    std::error_code ec;
    if (!fs::exists(config.save_path(), ec)) return true;
    const std::vector<uint8_t> save = read_all(config.save_path());
    // A blank save (a first start) is nothing to keep.
    if (save.empty() || same_bytes(save.data(), save.size())) return true;
    std::vector<Backup> backups = list_backups(config);
    if (!backups.empty() && read_all(backups[0].path) == save) return true;
    const std::string stem = to_utf8(config.save_path().stem()) + "-" + now_stamp();
    fs::path to = config.backup_dir() / from_utf8(stem + ".sav");
    for (int n = 2; fs::exists(to, ec); ++n)
        to = config.backup_dir() / from_utf8(stem + (n < 10 ? "-0" : "-") + std::to_string(n) + ".sav");
    if (!write_all(to, save.data(), save.size())) {
        *error = "The save could not be backed up to " + to_utf8(config.backup_dir());
        return false;
    }
    // The save's own time, not the copy's.
    const auto time = fs::last_write_time(config.save_path(), ec);
    if (!ec) fs::last_write_time(to, time, ec);
    for (size_t i = kBackupsKept - 1; i < backups.size(); ++i) fs::remove(backups[i].path, ec);
    return true;
}

SaveResult import_save(const Config& config, const fs::path& from) {
    std::string error;
    const std::vector<uint8_t> data =
        convert_save(config, read_all(from, 64u << 20), &error);
    if (data.empty()) return {false, error};
    if (!back_up_save(config, &error)) return {false, error + ". Nothing was changed."};
    if (!write_all(config.save_path(), data.data(), data.size()))
        return {false, "The save could not be written. Nothing was changed."};
    return {true, "The save is in place. Choose \"Play from the title\" and then CONTINUE in "
                  "the game. The save it replaced is in the list of backups."};
}

namespace {

fs::path name_file(const Config& c, int id) {
    return c.data / "profiles" / std::to_string(id) / "name.txt";
}

std::string trimmed(const std::string& s) {
    const size_t from = s.find_first_not_of(" \t\r\n");
    return from == std::string::npos
               ? std::string() : s.substr(from, s.find_last_not_of(" \t\r\n") - from + 1);
}

// The name as it is kept; empty with `error` when it can't be. `id`: whose
// name it is to be (0: a new one's).
std::string checked_name(const Config& c, int id, const std::string& name, std::string* error) {
    const std::string kept = trimmed(name);
    if (kept.empty()) *error = "A profile needs a name";
    for (const Profile& p : list_profiles(c))
        if (p.id != id && p.name == kept) {
            *error = "There is a profile with this name already";
            return {};
        }
    return kept;
}

// A file or a folder with all in it, each with its own time: the times say
// which savestate is the newest. What is not there is not missed.
bool copy_kept(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    if (!fs::exists(from, ec)) return !ec;
    if (fs::is_directory(from, ec)) {
        fs::create_directories(to, ec);
        if (ec) return false;
        fs::directory_iterator it(from, ec), end;
        for (; !ec && it != end; it.increment(ec))
            if (!copy_kept(it->path(), to / it->path().filename())) return false;
        return !ec;
    }
    fs::create_directories(to.parent_path(), ec);
    if (!fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec)) return false;
    const auto time = fs::last_write_time(from, ec);
    if (!ec) fs::last_write_time(to, time, ec);
    return true;
}

// What belongs to a profile, inside its folder: the save, the savestates and
// each path the title's options write as {profile}/...
std::vector<std::string> profile_files(const Config& c) {
    static const std::string kMark = "{profile}/";
    std::vector<std::string> out = {c.save_name, c.states_dir};
    auto add = [&](const std::string& s) {
        if (s.rfind(kMark, 0) == 0) out.push_back(s.substr(kMark.size()));
    };
    for (const Option& o : c.options) {
        for (const std::string& a : o.args) add(a);
        for (const auto& [k, v] : o.env) add(v);
    }
    return out;
}

}  // namespace

std::string profile_name(const Config& config, int id) {
    const std::vector<uint8_t> text = read_all(name_file(config, id), 1024);
    const std::string name = trimmed(std::string(text.begin(), text.end()));
    return name.empty() ? "Profile " + std::to_string(id) : name;
}

std::vector<Profile> list_profiles(const Config& config) {
    std::vector<int> ids;
    std::error_code ec;
    for (fs::directory_iterator it(config.data / "profiles", ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = to_utf8(it->path().filename());
        const int id = name.size() < 7 ? std::atoi(name.c_str()) : 0;
        std::error_code not_dir;
        if (id > 1 && name == std::to_string(id) && it->is_directory(not_dir)) ids.push_back(id);
    }
    ids.push_back(1);
    std::sort(ids.begin(), ids.end());
    std::vector<Profile> out;
    for (const int id : ids)
        out.push_back({id, profile_name(config, id),
                       file_when(config.profile_dir(id) / from_utf8(config.save_name))});
    return out;
}

std::string new_profile_name(const Config& config) {
    const std::vector<Profile> all = list_profiles(config);
    for (int n = static_cast<int>(all.size()) + 1;; ++n) {
        const std::string name = "Profile " + std::to_string(n);
        if (std::none_of(all.begin(), all.end(),
                         [&](const Profile& p) { return p.name == name; }))
            return name;
    }
}

bool name_profile(const Config& config, int id, const std::string& name, std::string* error) {
    const std::string kept = checked_name(config, id, name, error);
    if (kept.empty()) return false;
    if (write_all(name_file(config, id), kept.data(), kept.size())) return true;
    *error = "The name could not be written";
    return false;
}

int make_profile(const Config& config, const std::string& name, bool copy, std::string* error) {
    const std::string kept = checked_name(config, 0, name, error);
    if (kept.empty()) return 0;
    std::error_code ec;
    // Made beside the others and moved in when complete.
    const fs::path making = config.data / "profiles" / "new";
    fs::remove_all(making, ec);
    bool ok = write_all(making / "name.txt", kept.data(), kept.size());
    if (copy)
        for (const std::string& f : profile_files(config))
            ok = ok && copy_kept(config.profile_dir() / from_utf8(f), making / from_utf8(f));
    int id = 2;
    while (fs::exists(config.profile_dir(id), ec)) ++id;
    if (ok) {
        fs::rename(making, config.profile_dir(id), ec);
        ok = !ec;
    }
    if (ok) return id;
    fs::remove_all(making, ec);
    *error = "The profile could not be written to " + to_utf8(config.data / "profiles");
    return 0;
}

bool remove_profile(const Config& config, int id, std::string* error) {
    std::error_code ec;
    if (id <= 1) {
        *error = "The first profile stays";
        return false;
    }
    const fs::path deleted = config.data / "profiles" / "deleted";
    fs::create_directories(deleted, ec);
    const std::string stem = std::to_string(id) + "-" + now_stamp();
    fs::path to = deleted / stem;
    for (int n = 2; fs::exists(to, ec); ++n) to = deleted / (stem + "-" + std::to_string(n));
    fs::rename(config.profile_dir(id), to, ec);
    if (!ec) return true;
    *error = "The profile could not be moved: is one of its files open in another program?";
    return false;
}

std::string file_when(const fs::path& path) {
    std::error_code ec;
    const auto time = fs::last_write_time(path, ec);
    if (ec) return {};
    const auto ago = fs::file_time_type::clock::now() - time;
    const auto when = std::chrono::system_clock::now() -
                      std::chrono::duration_cast<std::chrono::system_clock::duration>(ago);
    return format_time(std::chrono::system_clock::to_time_t(when), "%b %d %H:%M");
}

namespace {
// `when` is empty when the file is missing.
State read_state(const fs::path& file, std::string name) {
    auto with = [&](const char* extension) { return fs::path(file).replace_extension(extension); };
    State s{file, with(".png"), {}, std::move(name), file_when(file)};
    std::ifstream f(with(".txt"), std::ios::binary);
    for (std::string line; std::getline(f, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("title=", 0) == 0) s.title = line.substr(6);
    }
    return s;
}
}  // namespace

Place last_place(const Config& config) {
    for (const char* name : {"auto.nss", "auto-previous.nss"}) {
        const State s = read_state(config.states_path() / name, {});
        if (!s.when.empty()) return {s.title, s.when, s.picture};
    }
    return {};
}

std::vector<State> list_states(const Config& config) {
    std::vector<State> out;
    auto add = [&](const std::string& file, std::string name) {
        State s = read_state(config.states_path() / (file + ".nss"), std::move(name));
        if (!s.when.empty()) out.push_back(std::move(s));
    };
    auto two = [](int n) { return (n < 10 ? "0" : "") + std::to_string(n); };
    add("auto", "Autosave");
    add("auto-previous", "Earlier autosave");
    add("undo", "Before loading");
    add("return", "Your place before the replay");
    for (int n = 1; n <= 12; ++n) add("slot" + two(n), "Slot " + std::to_string(n));
    for (int n = 1; n <= 32; ++n) add("chapter-" + two(n), kChapterStart);
    return out;
}

std::vector<State> list_library(const Config& config) {
    std::vector<State> out;
    std::error_code ec;
    if (config.library.empty()) return out;
    for (fs::directory_iterator it(config.library, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        if (p.extension() == ".nss" || p.extension() == ".state")
            out.push_back(read_state(p, to_utf8(p.stem())));
    }
    std::sort(out.begin(), out.end(),
              [](const State& a, const State& b) { return a.name < b.name; });
    return out;
}

std::string state_group(const State& state) {
    const size_t at = state.title.find("\xC2\xB7");
    std::string s = state.title.substr(0, at);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

std::vector<StateGroup> group_states(const Config& config) {
    std::vector<State> all = list_states(config);
    if (!config.library.empty()) {
        Config apart = config;
        apart.apart = true;
        for (std::vector<State> more : {list_states(apart), list_library(config)})
            for (State& s : more) {
                s.apart = true;
                all.push_back(std::move(s));
            }
    }
    // A number in a name counts as one: 10 comes after 9.
    const auto key = [](const std::string& name) {
        size_t at = name.find_first_of("0123456789");
        return at == std::string::npos
                   ? std::tuple(name, 0L)
                   : std::tuple(name.substr(0, at), std::strtol(name.c_str() + at, nullptr, 10));
    };
    std::vector<StateGroup> out;
    for (State& s : all) {
        const std::string name = state_group(s);
        auto at = std::find_if(out.begin(), out.end(),
                               [&](const StateGroup& g) { return g.name == name; });
        if (at == out.end()) at = out.insert(at, {name, {}});
        at->states.push_back(std::move(s));
    }
    std::stable_sort(out.begin(), out.end(), [&](const StateGroup& a, const StateGroup& b) {
        if (a.name.empty() || b.name.empty()) return !a.name.empty();
        return key(a.name) < key(b.name);
    });
    for (StateGroup& g : out)
        std::stable_sort(g.states.begin(), g.states.end(), [](const State& a, const State& b) {
            const bool sa = a.name == kChapterStart, sb = b.name == kChapterStart;
            return sa != sb ? sa : a.apart < b.apart;
        });
    return out;
}

std::string now_stamp() { return format_time(std::time(nullptr), "%Y%m%d-%H%M%S"); }

Launch build_launch(const Config& c, const Choices& choices, bool resume,
                    const fs::path& state) {
    Launch l;
    l.log = c.work / from_utf8("play-" + now_stamp() + ".log");
    l.args = {to_utf8(c.data),
              "--interactive",
              "--rom", to_utf8(choices.paths[kRom]),
              "--bios9-path", to_utf8(choices.paths[kBios9]),
              "--bios7-path", to_utf8(choices.paths[kBios7]),
              "--firmware-path", to_utf8(choices.paths[kFirmware]),
              "--save-path", to_utf8(c.save_path()),
              "--savestate-dir", to_utf8(c.profile_dir() / from_utf8(c.states_dir))};
    if (!state.empty()) l.args.insert(l.args.end(), {"--continue-from", to_utf8(state)});
    else if (resume) l.args.push_back("--continue");
    std::error_code ec;
    for (const Option& o : c.options) {
        std::string path;
        if (!o.if_exists.empty()) {
            const fs::path p = resolve(c.root, expand(c, o.if_exists));
            if (!fs::exists(p, ec)) continue;
            path = to_utf8(p);
        }
        for (const std::string& a : o.args)
            l.args.push_back(expand(c, replace_all(a, "{path}", path)));
        for (const auto& [k, v] : o.env)
            l.env.emplace_back(k, expand(c, replace_all(v, "{path}", path)));
    }
    if (c.apart)
        for (const auto& [k, v] : c.library_env) l.env.emplace_back(k, expand(c, v));
    return l;
}

std::string quote_argument(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string::npos) return a;
    std::string out = "\"";
    size_t slashes = 0;
    for (const char ch : a) {
        if (ch == '\\') {
            ++slashes;
            continue;
        }
        // Backslashes count double before a quote, singly elsewhere.
        out.append(ch == '"' ? slashes * 2 + 1 : slashes, '\\');
        slashes = 0;
        out += ch;
    }
    return out.append(slashes * 2, '\\') + "\"";
}

std::string failure_reason(const fs::path& log) {
    const std::vector<uint8_t> data = read_all(log);
    std::string text(data.begin(), data.end()), found;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        static const std::string kRefused = "refusing to start: ";
        if (const size_t p = line.find(kRefused); p != std::string::npos)
            found = line.substr(p + kRefused.size());
        else if (line.rfind("[load]", 0) == 0 &&
                 (line.find("missing") != std::string::npos ||
                  line.find("mismatch") != std::string::npos))
            found = line.substr(7);
    }
    if (!found.empty()) found[0] = static_cast<char>(std::toupper(found[0]));
    return found;
}

}  // namespace start
