#include "retro_achievements.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>

#include "ra_http.h"
#include "rc_client.h"
#include "rc_consoles.h"
#include "rc_error.h"

namespace {

// The token as this Windows user's (DPAPI), in hex.
std::string protect(const std::string& plain) {
    DATA_BLOB in{static_cast<DWORD>(plain.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))},
        out{};
    if (!CryptProtectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return {};
    std::string hex;
    static const char kDigits[] = "0123456789abcdef";
    for (DWORD i = 0; i < out.cbData; ++i) {
        hex += kDigits[out.pbData[i] >> 4];
        hex += kDigits[out.pbData[i] & 15];
    }
    LocalFree(out.pbData);
    return hex;
}

std::string unprotect(const std::string& hex) {
    std::string bytes;
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
        bytes += static_cast<char>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16));
    DATA_BLOB in{static_cast<DWORD>(bytes.size()), reinterpret_cast<BYTE*>(bytes.data())}, out{};
    if (bytes.empty() || !CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr,
                                             CRYPTPROTECT_UI_FORBIDDEN, &out))
        return {};
    std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return plain;
}

std::string text(const char* s) { return s ? s : ""; }

// One rc_client over one RaHttp, casual from the start.
struct Client {
    rc_client_t* rc = nullptr;
    std::unique_ptr<RaHttp> http;

    explicit Client(rc_client_read_memory_func_t read) {
        rc = rc_client_create(read, &Client::call);
        rc_client_set_hardcore_enabled(rc, 0);
        rc_client_set_userdata(rc, this);
        // Read between frames only, never while an answer is taken in.
        rc_client_set_allow_background_memory_reads(rc, 0);
        char clause[64] = {};
        rc_client_get_user_agent_clause(rc, clause, sizeof(clause));
        http = std::make_unique<RaHttp>(std::string(NDS_RA_CLIENT_NAME "/" NDS_RA_CLIENT_VERSION) +
                                        " (" + ra_http_system() + ") " + clause);
        // A server on this machine, to test against; no other, as a login
        // would go there.
        if (const char* host = std::getenv("NDS_RA_HOST"))
            if (std::string(host).rfind("http://127.0.0.1:", 0) == 0)
                rc_client_set_host(rc, host);
    }
    ~Client() {
        http.reset();            // no answers from here on
        rc_client_destroy(rc);
    }

    static void RC_CCONV call(const rc_api_request_t* request, rc_client_server_callback_t callback,
                              void* data, rc_client_t* rc) {
        auto* self = static_cast<Client*>(rc_client_get_userdata(rc));
        self->http->send({text(request->url), text(request->post_data), text(request->content_type)},
                         [callback, data](const RaHttpResponse& r) {
                             rc_api_server_response_t out{};
                             out.body = r.body.c_str();
                             out.body_length = r.body.size();
                             out.http_status_code =
                                 r.status ? r.status : RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
                             callback(&out, data);
                         });
    }
};

uint32_t RC_CCONV read_nothing(uint32_t, uint8_t*, uint32_t, rc_client_t*) { return 0; }

}  // namespace

bool ra_read_account(const std::string& path, RaAccount* out) {
    std::ifstream in(std::filesystem::u8path(path));
    std::string line;
    *out = {};
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("user=", 0) == 0) out->user = line.substr(5);
        if (line.rfind("token=", 0) == 0) out->token = unprotect(line.substr(6));
    }
    return !out->user.empty() && !out->token.empty();
}

bool ra_write_account(const std::string& path, const RaAccount& account) {
    const std::string token = protect(account.token);
    if (token.empty()) return false;
    std::ofstream out(std::filesystem::u8path(path), std::ios::trunc);
    out << "user=" << account.user << "\ntoken=" << token << "\n";
    out.close();
    return static_cast<bool>(out);
}

struct RaLogin::State {
    std::unique_ptr<Client> client;
    bool over = false;
    RaAccount account;
    std::string error;
};

RaLogin::RaLogin() : s_(std::make_unique<State>()) {}
RaLogin::~RaLogin() = default;

void RaLogin::cancel() { s_ = std::make_unique<State>(); }

void RaLogin::begin(const std::string& user, const std::string& password) {
    s_ = std::make_unique<State>();
    s_->client = std::make_unique<Client>(read_nothing);
    rc_client_begin_login_with_password(
        s_->client->rc, user.c_str(), password.c_str(),
        [](int result, const char* error, rc_client_t* rc, void* data) {
            auto* s = static_cast<State*>(data);
            s->over = true;
            const rc_client_user_t* who = rc_client_get_user_info(rc);
            if (result == RC_OK && who) s->account = {text(who->username), text(who->token)};
            else if (result == RC_NO_RESPONSE) s->error = "RetroAchievements could not be reached.";
            else s->error = error && *error ? error : "The login did not work.";
        },
        s_.get());
}

bool RaLogin::poll(RaAccount* account, std::string* error) {
    if (!s_->client) return false;
    s_->client->http->poll();
    if (!s_->over) return false;
    *account = s_->account;
    *error = s_->error;
    s_ = std::make_unique<State>();
    return true;
}

struct RetroAchievements::State {
    std::unique_ptr<Client> client;
    Read read;
    std::string rom;
    std::string status = "Connecting";
    bool ready = false;
    unsigned revision = 1;
    std::deque<std::pair<std::string, std::string>> notices;

    // The client's own data is the Client; there is one session.
    static State* running;

    void say(std::string title, std::string detail) {
        notices.emplace_back(std::move(title), std::move(detail));
    }
    void stand(std::string words) {
        status = std::move(words);
        ++revision;
        std::fprintf(stderr, "[retroachievements] %s\n", status.c_str());
    }
    void count() {
        rc_client_user_game_summary_t sum{};
        rc_client_get_user_game_summary(client->rc, &sum);
        stand(std::to_string(sum.num_unlocked_achievements) + " of " +
              std::to_string(sum.num_core_achievements) + " earned");
    }

    static uint32_t RC_CCONV memory(uint32_t address, uint8_t* out, uint32_t size, rc_client_t*) {
        return running ? running->read(address, out, size) : 0;
    }
    static void RC_CCONV logged_in(int result, const char* error, rc_client_t* rc, void* data) {
        auto* s = static_cast<State*>(data);
        if (result != RC_OK) {
            const bool refused = result == RC_INVALID_CREDENTIALS || result == RC_EXPIRED_TOKEN ||
                                 result == RC_ACCESS_DENIED;
            s->stand(refused ? "The login is no longer good" : "Not connected");
            s->say("RetroAchievements: not connected",
                   refused ? "Log in again in the start window." : text(error));
            return;
        }
        rc_client_begin_identify_and_load_game(rc, RC_CONSOLE_NINTENDO_DS, s->rom.c_str(), nullptr,
                                               0, &State::loaded, s);
    }
    static void RC_CCONV loaded(int result, const char* error, rc_client_t* rc, void* data) {
        auto* s = static_cast<State*>(data);
        if (result == RC_NO_GAME_LOADED) {
            s->stand("This game, or this version of it, is not known there");
            return;
        }
        if (result != RC_OK) {
            s->stand("Not connected");
            s->say("RetroAchievements: not connected", text(error));
            return;
        }
        // A version its achievements were not made for has a note in their place.
        rc_client_user_game_summary_t sum{};
        rc_client_get_user_game_summary(rc, &sum);
        if (!sum.num_core_achievements) {
            s->stand("This game has no achievements there");
            return;
        }
        s->ready = true;
        s->count();
        const rc_client_user_t* who = rc_client_get_user_info(rc);
        s->say("RetroAchievements: " + s->status, "Playing as " + text(who ? who->display_name : ""));
    }
    static void RC_CCONV event(const rc_client_event_t* e, rc_client_t*) {
        State* s = running;
        if (!s) return;
        switch (e->type) {
        case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
            s->count();
            s->say("RetroAchievements: " + text(e->achievement->title),
                   std::to_string(e->achievement->points) + " points  \xC2\xB7  " +
                       text(e->achievement->description));
            break;
        case RC_CLIENT_EVENT_GAME_COMPLETED:
            s->say("RetroAchievements: all earned", "Every achievement of this game");
            break;
        case RC_CLIENT_EVENT_DISCONNECTED:
            s->say("RetroAchievements: no connection", "Leave the game open: what you earned is sent once it is back.");
            break;
        case RC_CLIENT_EVENT_RECONNECTED:
            s->say("RetroAchievements: connected again", "Everything earned has been sent.");
            break;
        case RC_CLIENT_EVENT_SERVER_ERROR:
            std::fprintf(stderr, "[retroachievements] %s: %s\n", text(e->server_error->api).c_str(),
                         text(e->server_error->error_message).c_str());
            break;
        default: break;  // leaderboards are for hardcore mode
        }
    }
};
RetroAchievements::State* RetroAchievements::State::running = nullptr;

RetroAchievements::RetroAchievements() : s_(std::make_unique<State>()) {}

RetroAchievements::~RetroAchievements() {
    if (s_->client && s_->ready) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (s_->client->http->busy() && std::chrono::steady_clock::now() < until) {
            s_->client->http->poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    s_->client.reset();
    if (State::running == s_.get()) State::running = nullptr;
}

void RetroAchievements::start(const RaAccount& account, const std::string& rom, Read read) {
    s_->rom = rom;
    s_->read = std::move(read);
    State::running = s_.get();
    s_->client = std::make_unique<Client>(&State::memory);
    rc_client_set_event_handler(s_->client->rc, &State::event);
    rc_client_begin_login_with_token(s_->client->rc, account.user.c_str(), account.token.c_str(),
                                     &State::logged_in, s_.get());
}

void RetroAchievements::frame() {
    if (!s_->client) return;
    s_->client->http->poll();
    rc_client_do_frame(s_->client->rc);  // before a game is loaded, its part of loading it
}

void RetroAchievements::idle() {
    if (!s_->client) return;
    s_->client->http->poll();
    rc_client_idle(s_->client->rc);
}

void RetroAchievements::restored() {
    if (s_->client && s_->ready) rc_client_reset(s_->client->rc);
}

bool RetroAchievements::take_notice(std::string* title, std::string* detail) {
    if (s_->notices.empty()) return false;
    *title = std::move(s_->notices.front().first);
    *detail = std::move(s_->notices.front().second);
    s_->notices.pop_front();
    return true;
}

unsigned RetroAchievements::revision() const { return s_->revision; }
std::string RetroAchievements::status() const { return s_->status; }

std::vector<RaAchievement> RetroAchievements::earned() const {
    std::vector<RaAchievement> out;
    if (!s_->ready) return out;
    rc_client_achievement_list_t* list = rc_client_create_achievement_list(
        s_->client->rc, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE,
        RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
    for (uint32_t b = 0; b < list->num_buckets; ++b)
        for (uint32_t i = 0; i < list->buckets[b].num_achievements; ++i) {
            const rc_client_achievement_t* a = list->buckets[b].achievements[i];
            if (a->unlocked)
                out.push_back({text(a->title), text(a->description),
                               static_cast<int64_t>(a->unlock_time), a->points});
        }
    rc_client_destroy_achievement_list(list);
    std::stable_sort(out.begin(), out.end(), [](const RaAchievement& a, const RaAchievement& b) {
        return a.earned_at > b.earned_at;
    });
    return out;
}
