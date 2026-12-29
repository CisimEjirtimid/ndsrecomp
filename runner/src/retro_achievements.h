#pragma once

// RetroAchievements.org: the achievements players made for the original game,
// earned here in casual mode (docs/retro_achievements.md). Off unless the
// player has logged in. Everything is called from one thread.
//
// Their rules for recompilations are kept here: casual mode only, the set as
// it is and judged by their own library from the console's memory, a login
// token but never the password, a user agent of the project's own.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Who is logged in, kept in a file; the token readable by this Windows user
// alone.
struct RaAccount {
    std::string user, token;
};
bool ra_read_account(const std::string& path, RaAccount* out);
bool ra_write_account(const std::string& path, const RaAccount& account);

// Logging in, for the start window.
class RaLogin {
public:
    RaLogin();
    ~RaLogin();
    void begin(const std::string& user, const std::string& password);
    void cancel();
    // True once, when it is over: `account` filled in, or `error`.
    bool poll(RaAccount* account, std::string* error);

private:
    struct State;
    std::unique_ptr<State> s_;
};

struct RaAchievement {
    std::string title, detail;
    int64_t earned_at = 0;
    unsigned points = 0;
};

class RetroAchievements {
public:
    // Reads `size` bytes of the console's memory at a RetroAchievements
    // address; how many there were.
    using Read = std::function<uint32_t(uint32_t address, uint8_t* out, uint32_t size)>;

    RetroAchievements();
    ~RetroAchievements();   // waits a moment for what was earned last

    void start(const RaAccount& account, const std::string& rom, Read read);
    // A frame of the game was played.
    void frame();
    // None was (a menu, a chapter played again): keeps the connection only.
    void idle();
    // The machine was put at another moment: what was half done starts over.
    void restored();

    // Something to tell the player.
    bool take_notice(std::string* title, std::string* detail);
    // Changes with what the two below say.
    unsigned revision() const;
    // In a few words how it stands ("3 of 20 earned", "Not connected").
    std::string status() const;
    // Those earned, newest first; the others are left unnamed, as they can
    // tell what happens.
    std::vector<RaAchievement> earned() const;

private:
    struct State;
    std::unique_ptr<State> s_;
};
