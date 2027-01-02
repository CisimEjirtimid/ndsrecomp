// The start window's file work: what it says about wrong files, which saves
// it takes, and that a save is never lost.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

#include "sha1.h"
#include "start_files.h"
#include "start_menu.h"

using namespace start;

static int failures = 0;
#define CHECK(x) \
    do { if (!(x)) { std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

static void put(const fs::path& p, const std::vector<uint8_t>& d) {
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(d.data()),
                                             static_cast<std::streamsize>(d.size()));
}
static std::vector<uint8_t> get(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
static std::vector<uint8_t> rom(const char* title, const char* code, size_t size) {
    std::vector<uint8_t> d(size, 0xAA);
    std::memset(d.data(), 0, 0x200);
    std::memcpy(d.data(), title, std::strlen(title));
    std::memcpy(&d[12], code, 4);
    return d;
}

int main(int argc, char** argv) {
    const fs::path dir = fs::current_path() / from_utf8("start_files_test \xC5\xBE");
    fs::remove_all(dir);
    fs::create_directories(dir / "extra");
    const std::vector<uint8_t> good = rom("GAME", "ABCE", 0x10000);
    const std::string sha1 = gba::sha1(good.data(), good.size()).hex();
    {
        std::ofstream f(dir / "start.toml");
        f << "title = \"A Game\"\n[game]\nsha1 = \"" << sha1
          << "\"\ncode = \"ABCE\"\n[paths]\nrunner = \"runner.exe\"\ndata = \"my data\"\n"
             "[save]\nname = \"a.sav\"\nsize = 1024\nmagic = \"SAVE\"\n"
             "[defaults]\ngame = \"game.nds\"\n"
             "[[option]]\nargs = [\"--config\", \"{root}/game.toml\"]\n"
             "[[option]]\nif_exists = \"extra\"\nargs = [\"--pack\", \"{path}\"]\n"
             "env = { PACK = \"{path}\" }\n"
             "[[option]]\nenv = { SEEN = \"{profile}/seen.txt\", GOALS = \"{data}/goals.txt\" }\n"
             "[[option]]\nif_exists = \"missing\"\nargs = [\"--never\"]\n";
    }
    Config c;
    std::string error;
    CHECK(read_config(dir / "start.toml", &c, &error));
    CHECK(!read_config(dir / "none.toml", &c, &error) && !error.empty());
    CHECK(read_config(dir / "start.toml", &c, &error));

    // Several games in one window: their runner is the list's, each keeps
    // its own files, and no two may share them.
    {
        Library l;
        CHECK(read_library(dir / "start.toml", &l, &error) && l.games.size() == 1 &&
              l.title == "A Game" && last_game(l) == 0);
        std::string text(reinterpret_cast<const char*>(get(dir / "start.toml").data()),
                         get(dir / "start.toml").size());
        fs::create_directories(dir / "second");
        const std::string other(40, 'b');
        text.replace(text.find(sha1), 40, other);
        text.replace(text.find("A Game"), 6, "B Game");
        std::ofstream(dir / "second" / "start.toml", std::ios::binary) << text;
        std::ofstream(dir / "both.toml")
            << "title = \"Both\"\ngames = [\"start.toml\", \"second/start.toml\"]\n"
               "[paths]\nrunner = \"both.exe\"\ndata = \"both\"\n";
        CHECK(read_library(dir / "both.toml", &l, &error) && l.games.size() == 2 &&
              l.title == "Both");
        CHECK(l.games.size() == 2 && l.games[1].title == "B Game" &&
              l.games[1].runner.filename() == "both.exe" && l.games[0].data != l.games[1].data);
        CHECK(last_game(l) == -1);
        note_last_game(l, 1);
        CHECK(last_game(l) == 1);
        std::ofstream(dir / "same.toml") << "games = [\"start.toml\", \"start.toml\"]\n";
        CHECK(!read_library(dir / "same.toml", &l, &error) &&
              error.find("same data folder") != std::string::npos);
        std::ofstream(dir / "gone.toml") << "games = [\"none.toml\"]\n";
        CHECK(!read_library(dir / "gone.toml", &l, &error));

        CHECK(last_place(c).when.empty());
        fs::create_directories(c.states_path());
        put(c.states_path() / "auto-previous.nss", {1});
        std::ofstream(c.states_path() / "auto-previous.txt") << "title=The bar\nx=1\n";
        CHECK(last_place(c).title == "The bar" && !last_place(c).when.empty());
        put(c.states_path() / "auto.nss", {1});
        CHECK(last_place(c).title.empty() && last_place(c).picture.filename() == "auto.png");
        fs::remove_all(c.states_path());
    }

    // Game files.
    auto rom_note = [&](const std::vector<uint8_t>& d) {
        put(dir / "x.nds", d);
        return check_file(c, kRom, dir / "x.nds").note;
    };
    put(dir / "game.nds", good);
    CHECK(check_file(c, kRom, dir / "game.nds").ok);
    CHECK(rom_note(rom("GAME", "ABCP", 0x10000)).find("European version; the American") !=
          std::string::npos);
    CHECK(rom_note(rom("OTHER", "XYZE", 0x10000)).find("another game (OTHER)") !=
          std::string::npos);
    CHECK(rom_note(rom("GAME", "ABCE", 0x20000)).find("changed or damaged") != std::string::npos);
    CHECK(rom_note(rom("GAME", "ABCE", 0xF000)).find("trimmed") != std::string::npos);
    CHECK(rom_note({'P', 'K', 3, 4, 0}).find("archive") != std::string::npos);
    CHECK(rom_note({1, 2, 3}).find("not a Nintendo DS game") != std::string::npos);
    CHECK(!check_file(c, kRom, dir / "nothing").ok && !check_file(c, kRom, {}).ok);
    put(dir / "b9", std::vector<uint8_t>(4096, 1));
    put(dir / "b7", std::vector<uint8_t>(16384, 1));
    std::vector<uint8_t> fw(256 * 1024, 0xFF);
    std::memcpy(&fw[8], "MACh", 4);
    put(dir / "fw", fw);
    CHECK(identify_file(dir / "b9") == kBios9 && identify_file(dir / "b7") == kBios7);
    CHECK(identify_file(dir / "fw") == kFirmware && identify_file(dir / "x.nds") == kRom);
    CHECK(check_file(c, kFirmware, dir / "fw").ok);
    CHECK(check_file(c, kBios9, dir / "b7").note == "This is the ARM7 BIOS file");
    CHECK(check_file(c, kBios9, dir / "b9").note.find("bad dump") != std::string::npos);
    put(dir / "fw2", std::vector<uint8_t>(256 * 1024, 0));
    CHECK(!check_file(c, kFirmware, dir / "fw2").ok);

    // Choices survive, with any letters in the path.
    Choices choices = read_choices(c);
    CHECK(choices.paths[kRom] == dir / "game.nds");
    choices.paths[kFirmware] = dir / "fw";
    choices.checked = file_stamp(dir / "game.nds");
    CHECK(write_choices(c, choices));
    CHECK(read_choices(c).paths[kFirmware] == dir / "fw");
    CHECK(read_choices(c).checked == choices.checked);

    // What is not chosen is not written, nor is a default that is not there.
    {
        Config bare = c;
        bare.data = dir / "bare";
        bare.defaults = {dir / "gone.nds"};
        CHECK(read_choices(bare).paths[kRom].empty());
        CHECK(write_choices(bare, read_choices(bare)));
        const std::vector<uint8_t> text = get(bare.data / "start.txt");
        CHECK(std::string(text.begin(), text.end()) == "checked=\nprofile=1\n");
    }

    // A PC's own settings over the config's; a folder searched for the files
    // by their contents; the player's files moved.
    {
        const fs::path own = dir / "own";
        fs::create_directories(own);
        fs::copy_file(dir / "start.toml", own / "start.toml");
        std::ofstream(own / "start.local.toml")
            << "[paths]\ndata = \"home/one\"\n[library]\nmark = \"test\"\n"
               "[[option]]\nargs = [\"--mine\"]\n";
        std::ofstream(own / "all.toml")
            << "games = [\"start.toml\"]\n[paths]\ndata = \"home\"\n";
        Library l;
        CHECK(read_library(own / "all.toml", &l, &error) && l.games.size() == 1);
        Config& g = l.games[0];
        CHECK(g.data == own / "home" / "one" && g.library_mark == "test" && g.save_size == 1024);
        CHECK(g.options.size() == c.options.size() + 1 && g.options.back().args[0] == "--mine");
        g.defaults = {};

        const fs::path in = own / "downloads" / "deep";
        fs::create_directories(in);
        CHECK(find_files(l, own / "downloads").files == 0);
        put(own / "downloads" / "a.zip", {1});
        CHECK(find_files(l, own / "downloads").note.find("a.zip") != std::string::npos);
        put(in / "other.nds", rom("OTHER", "XYZE", 0x10000));
        put(in / "europe.nds", rom("GAME", "ABCP", 0x10000));
        put(in / "a picture", std::vector<uint8_t>(4096, 1));
        Found found = find_files(l, own / "downloads");
        CHECK(found.files == 0 && found.note.find("European version") != std::string::npos);
        put(in / "whatever.nds", good);
        put(in / "dump", fw);
        found = find_files(l, own / "downloads");
        CHECK(found.files == 2 && found.note.empty());
        Choices chosen = read_choices(g);
        CHECK(chosen.paths[kRom] == in / "whatever.nds" && chosen.paths[kFirmware] == in / "dump");
        CHECK(chosen.paths[kBios9].empty() && start::check_files(g, &chosen)[kRom].ok);
        CHECK(find_files(l, own / "downloads").files == 0);  // there already

        put(g.data / "a.sav", {1, 2});
        bool had_files = true;
        CHECK(!move_data(l, own / "home" / "in", &had_files, &error) && !error.empty());
        CHECK(!move_data(l, own, &had_files, &error));
        CHECK(move_data(l, own / "new", &had_files, &error) && !had_files);
        CHECK(read_library(own / "all.toml", &l, &error) && l.data == own / "new");
        CHECK(l.games[0].data == own / "new" / "one" && get(l.games[0].save_path()).size() == 2);
        CHECK(read_choices(l.games[0]).paths[kRom] == in / "whatever.nds");
        CHECK(fs::exists(own / "home" / "one" / "a.sav"));
        put(l.games[0].save_path(), {1, 2, 3});
        CHECK(move_data(l, own / "home", &had_files, &error) && had_files);
        CHECK(read_library(own / "all.toml", &l, &error) && get(l.games[0].save_path()).size() == 2);
        CHECK(move_data(l, own / "new", &had_files, &error) && had_files);
        fs::remove_all(own / "new");
        CHECK(!read_library(own / "all.toml", &l, &error) &&
              error.find("is not there") != std::string::npos);
    }

    // Saves.
    CHECK(!has_save(c));
    std::vector<uint8_t> save(1024, 7);
    std::memcpy(save.data(), "SAVE", 4);
    auto converted = [&](std::vector<uint8_t> d) { return convert_save(c, std::move(d), &error); };
    CHECK(converted(save) == save);
    std::vector<uint8_t> padded = save;
    padded.resize(2048, 0);
    CHECK(converted(padded) == save);
    std::vector<uint8_t> twice = save;
    twice.insert(twice.end(), save.begin(), save.end());
    CHECK(converted(twice) == save);
    std::vector<uint8_t> dsv = save;
    dsv.resize(1024 + 122 - 16, 3);
    dsv.insert(dsv.end(), "|-DESMUME SAVE-|", "|-DESMUME SAVE-|" + 16);
    CHECK(converted(dsv) == save);
    std::vector<uint8_t> junk = save;
    junk.resize(2048, 0);
    junk[1500] = 1;
    CHECK(converted(junk).empty());
    CHECK(converted(std::vector<uint8_t>(1024, 0xFF)).empty() && error == "This save is empty");
    CHECK(converted(std::vector<uint8_t>(100, 1)).empty() && converted({}).empty());

    put(dir / "in.sav", save);
    CHECK(import_save(c, dir / "in.sav").ok && get(c.save_path()) == save && has_save(c));
    CHECK(list_backups(c).empty());
    std::vector<uint8_t> second = save;
    second[100] = 1;
    put(dir / "in2.sav", second);
    CHECK(import_save(c, dir / "in2.sav").ok && get(c.save_path()) == second);
    CHECK(list_backups(c).size() == 1 && get(list_backups(c)[0].path) == save);
    put(dir / "bad.sav", {1, 2, 3});
    CHECK(!import_save(c, dir / "bad.sav").ok && get(c.save_path()) == second);
    CHECK(back_up_save(c, &error) && back_up_save(c, &error));
    CHECK(list_backups(c).size() == 2);  // the same save once
    for (int i = 0; i < 40; ++i) {
        second[200] = static_cast<uint8_t>(i);
        put(c.save_path(), second);
        CHECK(back_up_save(c, &error));
    }
    CHECK(list_backups(c).size() == 30);

    // The command line.
    const Launch l = build_launch(c, choices, true);
    auto has = [&](const std::string& s) {
        return std::find(l.args.begin(), l.args.end(), s) != l.args.end();
    };
    CHECK(has("--continue") && has(to_utf8(dir / "extra")) && !has("--never"));
    CHECK(l.env.size() == 3 && l.env[0].first == "PACK");

    // Savestates: the slots in the menu's order; a folder of more, played
    // apart from the profile.
    fs::create_directories(c.states_path());
    for (const char* f : {"chapter-02.nss", "slot10.nss", "slot02.nss", "undo.nss", "other.nss"})
        put(c.states_path() / f, {1});
    std::ofstream(c.states_path() / "slot02.txt") << "title=One \xC2\xB7 Bar\n";
    const std::vector<State> states = list_states(c);
    CHECK(states.size() == 4 && states[0].name == "Before loading" && states[2].name == "Slot 10");
    CHECK(states[1].title == "One \xC2\xB7 Bar" && state_group(states[1]) == "One");
    CHECK(states[1].picture.filename() == "slot02.png" && state_group(states[2]).empty());
    CHECK(list_library(c).empty());
    Config more = c;
    more.library = c.states_path();
    CHECK(list_library(more).size() == 5 && list_library(more)[1].name == "other");
    more.apart = true;
    more.library_env = {{"APART", "{profile}/x"}};
    const Launch from = build_launch(more, choices, true, states[1].file);
    const auto at = std::find(from.args.begin(), from.args.end(), "--continue-from");
    CHECK(at != from.args.end() && at[1] == to_utf8(states[1].file));
    CHECK(std::find(from.args.begin(), from.args.end(), "--continue") == from.args.end());
    CHECK(more.save_path() == c.data / "library" / "a.sav" && from.env.back().first == "APART");
    CHECK(from.env.back().second == to_utf8(c.data / "library") + "/x");
    // By chapter: 10 after 9, those without one last; in each the start
    // first, and the library's last.
    more = c;
    more.library = dir / "runs";
    fs::create_directories(more.library);
    fs::create_directories(c.data / "library" / more.states_path().lexically_relative(c.data));
    const auto keep = [](const fs::path& file, const char* title) {
        put(file, {1});
        std::ofstream(fs::path(file).replace_extension(".txt")) << "title=" << title << "\n";
    };
    keep(c.states_path() / "slot10.nss", "Part 10 \xC2\xB7 Bar");
    keep(c.states_path() / "chapter-02.nss", "Part 9");
    keep(more.library / "a.state", "Part 9 \xC2\xB7 Hall");
    keep(c.data / "library" / "states" / sha1 / "slot01.nss", "Part 9 \xC2\xB7 Hall");
    keep(c.states_path() / "slot03.nss", "Part 9 \xC2\xB7 Roof");
    const std::vector<StateGroup> groups = group_states(more);
    CHECK(groups.size() == 4 && groups[0].name == "One" && groups[1].name == "Part 9" &&
          groups[2].name == "Part 10" && groups[3].name.empty());
    if (groups.size() == 4 && groups[1].states.size() == 4) {
        const std::vector<State>& s = groups[1].states;
        CHECK(s[0].name == "Start of the chapter" && s[1].name == "Slot 3" && !s[1].apart);
        CHECK(s[2].name == "Slot 1" && s[2].apart && s[3].name == "a" && s[3].apart);
    } else {
        CHECK(false);
    }
    CHECK(group_states(c).size() == 4 && group_states(c)[1].states.size() == 2);
    fs::remove_all(c.data / "library");
    fs::remove_all(c.states_path());

    // Profiles: the files there were are the first one's.
    CHECK(c.save_path() == c.data / "a.sav" && list_profiles(c).size() == 1);
    CHECK(list_profiles(c)[0].name == "Profile 1" && new_profile_name(c) == "Profile 2");
    put(c.data / "seen.txt", {'1'});
    fs::create_directories(c.states_path());
    put(c.states_path() / "auto.nss", {'s'});
    fs::last_write_time(c.states_path() / "auto.nss",
                        fs::file_time_type::clock::now() - std::chrono::hours(50));
    const std::string cyrillic = "\xD0\x90\xD0\xBD\xD0\xB0";
    CHECK(make_profile(c, "  " + cyrillic + " ", false, &error) == 2);
    CHECK(make_profile(c, "Profile 1", false, &error) == 0 && !error.empty());
    CHECK(make_profile(c, "  ", false, &error) == 0);
    CHECK(make_profile(c, "Copy", true, &error) == 3);
    CHECK(list_profiles(c).size() == 3 && list_profiles(c)[1].name == cyrillic);
    CHECK(list_profiles(c)[1].when.empty() && !list_profiles(c)[2].when.empty());
    Config other = c;
    other.profile = 3;
    CHECK(get(other.save_path()) == get(c.save_path()) && list_backups(other).empty());
    CHECK(get(other.profile_dir() / "seen.txt").size() == 1);
    CHECK(fs::last_write_time(other.states_path() / "auto.nss") ==
          fs::last_write_time(c.states_path() / "auto.nss"));
    const std::vector<uint8_t> first = get(c.save_path());
    CHECK(import_save(other, dir / "in.sav").ok && get(c.save_path()) == first);
    CHECK(list_backups(other).size() == 1 && list_backups(c).size() == 30);
    const Launch lo = build_launch(other, choices, false);
    CHECK(std::find(lo.args.begin(), lo.args.end(), to_utf8(other.save_path())) != lo.args.end());
    auto env = [](const Launch& of, const std::string& name) {
        for (const auto& [k, v] : of.env)
            if (k == name) return v;
        return std::string();
    };
    CHECK(env(lo, "SEEN") == to_utf8(other.profile_dir()) + "/seen.txt");
    CHECK(env(lo, "GOALS") == env(l, "GOALS") && env(lo, "SEEN") != env(l, "SEEN"));
    CHECK(name_profile(c, 1, "Me", &error) && profile_name(c, 1) == "Me");
    CHECK(name_profile(c, 1, "Me", &error) && !name_profile(c, 3, "Me", &error));
    CHECK(list_profiles(c).size() == 3);  // the first one's name is no profile more
    choices.profile = 3;
    CHECK(write_choices(c, choices) && read_choices(c).profile == 3);
    CHECK(!remove_profile(c, 1, &error) && remove_profile(c, 3, &error));
    CHECK(!fs::exists(other.save_path()) && list_profiles(c).size() == 2);
    CHECK(fs::exists(c.data / "profiles" / "deleted") && read_choices(c).profile == 1);
    CHECK(get(c.save_path()) == first);

    CHECK(quote_argument("a") == "a" && quote_argument("a b\\") == "\"a b\\\\\"");
    CHECK(quote_argument("a\"b") == "\"a\\\"b\"" && quote_argument("") == "\"\"");
    const std::string log = "[x] hi\r\nrefusing to start: no good\r\n[sdl] bye\r\n";
    put(dir / "log", {log.begin(), log.end()});
    CHECK(failure_reason(dir / "log") == "No good" && failure_reason(dir / "none").empty());

    // The menu skips what can't be chosen; a click beside the list is none.
    Menu menu;
    if (argc > 1 && menu.init(argv[1], argv[1])) {
        Page p;
        p.title = "T";
        p.items = {{1, "one", "", Item::Plain, false}, {2, "two", "", Item::Plain, true},
                   {3, "three", "", Item::Plain, true}};
        menu.set_page(p);
        CHECK(menu.render(1100, 700).size() == 1100u * 700u && !menu.dirty());
        menu.input(Input::Accept);
        CHECK(menu.take_action() == 2);
        menu.input(Input::Down);
        menu.input(Input::Down);
        menu.input(Input::Accept);
        CHECK(menu.take_action() == 2);
        menu.input(Input::PageUp);
        CHECK(menu.selected() == 2);
        menu.input(Input::PageDown);
        CHECK(menu.selected() == 3);
        menu.input(Input::PageDown);
        CHECK(menu.selected() == 3);
        menu.pointer_move(900, 10);
        menu.pointer_down();
        CHECK(menu.take_action() == 0);
        menu.input(Input::Back);
        CHECK(menu.take_action() == Menu::kBack);
        // A page can begin further down, and have a list of its own beside it.
        p.selected = 2;
        p.checks = {{"here", "a.bin", true}, {"not here", "", false}};
        menu.set_page(p);
        CHECK(menu.selected() == 3 && menu.render(1100, 700).size() == 1100u * 700u);
        // A line to type: a suggestion is replaced, letters the font lacks
        // are left out.
        p.entry = p.replace = true;
        p.value = "Profile 2";
        menu.set_page(p);
        menu.type(" ");
        CHECK(menu.value() == "Profile 2");
        menu.type("An");
        menu.type("\xC5\xBE\n\xF0\x9F\x98\x80");
        CHECK(menu.value() == "An\xC5\xBE");
        CHECK(menu.render(1100, 700).size() == 1100u * 700u);
        menu.erase();
        CHECK(menu.value() == "An");
        menu.type(std::string(50, 'x'));
        CHECK(menu.value().size() == 32);
    }
    fs::remove_all(dir);
    std::printf("start_files_test: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
