#pragma once

// The web requests of retro_achievements.h: one at a time, on a thread of
// their own; what comes back is handed over by poll(), on the caller's.

#include <functional>
#include <memory>
#include <string>

struct RaHttpRequest {
    std::string url;
    std::string post;          // empty: a GET
    std::string content_type;
};

struct RaHttpResponse {
    int status = 0;            // 0: nothing came back, `body` says why
    std::string body;
};

class RaHttp {
public:
    explicit RaHttp(std::string user_agent);
    ~RaHttp();   // drops what is not done
    RaHttp(const RaHttp&) = delete;
    RaHttp& operator=(const RaHttp&) = delete;

    void send(RaHttpRequest request, std::function<void(const RaHttpResponse&)> done);
    void poll();
    bool busy() const;         // something not handed over yet

private:
    struct State;
    std::unique_ptr<State> s_;
};

// "Windows 10.0" for a user agent.
std::string ra_http_system();
