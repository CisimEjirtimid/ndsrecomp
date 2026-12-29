// Run by ra_server.py, which stands in for RetroAchievements' server.
#include "retro_achievements.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>

namespace {
void expect(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    std::exit(1);
}
void until(const char* what, const std::function<bool()>& done, int seconds = 20) {
    for (int i = 0; i < seconds * 100; ++i) {
        if (done()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    expect(false, what);
}
}  // namespace

int main(int, char** argv) {
    const std::string file = std::string(argv[1]) + "/account.txt";
    RaAccount account;
    std::string error;
    expect(!ra_read_account(file, &account), "no account before a login");

    RaLogin login;
    login.begin("player", "wrong");
    until("a wrong password is answered", [&] { return login.poll(&account, &error); });
    expect(!error.empty() && account.token.empty(), "a wrong password is refused");
    login.begin("player", "secret");
    until("a login is answered", [&] { return login.poll(&account, &error); });
    expect(error.empty() && account.user == "Player" && account.token == "tok123", "logged in");
    expect(ra_write_account(file, account), "the account is kept");
    std::stringstream kept;
    kept << std::ifstream(file).rdbuf();
    expect(kept.str().find("tok123") == std::string::npos &&
               kept.str().find("secret") == std::string::npos,
           "neither token nor password can be read from the file");
    account = {};
    expect(ra_read_account(file, &account) && account.token == "tok123", "and read again");

    static uint8_t ram[0x200] = {}, tcm[0x20] = {};
    std::string title, detail;
    {
        RetroAchievements ra;
        ra.start(account, argv[2], [](uint32_t address, uint8_t* out, uint32_t size) {
            const bool in_tcm = address >= 0x1000000u;
            const uint8_t* from = in_tcm ? tcm : ram;
            const uint32_t length = in_tcm ? sizeof(tcm) : sizeof(ram);
            const uint32_t at = in_tcm ? address - 0x1000000u : address;
            if (at + size > length) return 0u;
            std::memcpy(out, from + at, size);
            return size;
        });
        until("the game is known", [&] { ra.frame(); return ra.take_notice(&title, &detail); });
        expect(ra.status() == "1 of 4 earned", ra.status().c_str());
        expect(ra.earned().size() == 1 && ra.earned()[0].title == "Fourth", "the one from before");
        for (int i = 0; i < 5; ++i) ra.frame();

        // In a chapter played again nothing is earned, nor on the way back.
        ram[0x101] = 1;
        for (int i = 0; i < 5; ++i) ra.idle();
        ra.restored();
        for (int i = 0; i < 5; ++i) ra.frame();
        expect(!ra.take_notice(&title, &detail), "nothing earned while idle");

        ram[0x100] = 1;
        ra.frame();
        expect(ra.take_notice(&title, &detail) && title == "RetroAchievements: First", "earned");
        expect(detail.rfind("5 points", 0) == 0, "its points are told");
        expect(ra.status() == "2 of 4 earned", "counted");
        expect(ra.earned().size() == 2 && ra.earned()[0].title == "First", "newest first");
        bool gone = false, back = false;
        until("sent again after a failure", [&] {
            ra.frame();
            if (ra.take_notice(&title, &detail)) {
                gone = gone || title == "RetroAchievements: no connection";
                back = back || title == "RetroAchievements: connected again";
            }
            return gone && back;
        });

        // The last thing before the window closes still goes out.
        tcm[0x10] = 7;
        ra.frame();
        expect(ra.take_notice(&title, &detail) && title == "RetroAchievements: Third",
               "from the data TCM");
    }
    {
        RetroAchievements ra;
        account.token = "old";
        ra.start(account, argv[2], [](uint32_t, uint8_t*, uint32_t) { return 0u; });
        until("an old login is told", [&] { ra.frame(); return ra.take_notice(&title, &detail); });
        expect(title == "RetroAchievements: not connected", title.c_str());
    }
    std::puts("retro_achievements_test: ok");
}
