#include "ra_http.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>

namespace {

std::wstring wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
    explicit operator bool() const { return h != nullptr; }
};

constexpr size_t kLargest = 32u << 20;

RaHttpResponse fetch(HINTERNET session, const RaHttpRequest& request) {
    RaHttpResponse out;
    auto failed = [&] {
        out.status = 0;
        out.body = "no connection (" + std::to_string(GetLastError()) + ")";
        return out;
    };
    const std::wstring url = wide(request.url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength =
        static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts)) return failed();
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    Handle connection{WinHttpConnect(session, host.c_str(), parts.nPort, 0)};
    if (!connection) return failed();
    const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    const bool post = !request.post.empty();
    Handle call{WinHttpOpenRequest(connection.h, post ? L"POST" : L"GET", path.c_str(), nullptr,
                                   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   secure ? WINHTTP_FLAG_SECURE : 0)};
    if (!call) return failed();
    // No cookies: a token in the request is all there is.
    DWORD off = WINHTTP_DISABLE_COOKIES;
    WinHttpSetOption(call.h, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off));
    const std::wstring header =
        post ? L"Content-Type: " + wide(request.content_type.empty()
                                            ? "application/x-www-form-urlencoded"
                                            : request.content_type)
             : std::wstring();
    const DWORD length = static_cast<DWORD>(request.post.size());
    if (!WinHttpSendRequest(call.h, post ? header.c_str() : WINHTTP_NO_ADDITIONAL_HEADERS,
                            post ? static_cast<DWORD>(header.size()) : 0,
                            post ? const_cast<char*>(request.post.data()) : WINHTTP_NO_REQUEST_DATA,
                            length, length, 0) ||
        !WinHttpReceiveResponse(call.h, nullptr))
        return failed();
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(call.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size,
                             WINHTTP_NO_HEADER_INDEX))
        return failed();
    for (;;) {
        char buffer[16384];
        DWORD got = 0;
        if (!WinHttpReadData(call.h, buffer, sizeof(buffer), &got)) return failed();
        if (!got) break;
        if (out.body.size() + got > kLargest) {
            SetLastError(ERROR_FILE_TOO_LARGE);
            return failed();
        }
        out.body.append(buffer, got);
    }
    out.status = static_cast<int>(status);
    return out;
}

}  // namespace

struct RaHttp::State {
    struct Job {
        RaHttpRequest request;
        std::function<void(const RaHttpResponse&)> done;
        RaHttpResponse response;
    };
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> waiting, finished;
    bool working = false, stopping = false;
    HINTERNET session = nullptr;
    std::thread thread;

    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return stopping || !waiting.empty(); });
            if (stopping) return;
            Job job = std::move(waiting.front());
            waiting.pop_front();
            working = true;
            lock.unlock();
            job.response = fetch(session, job.request);
            lock.lock();
            working = false;
            finished.push_back(std::move(job));
        }
    }
};

RaHttp::RaHttp(std::string user_agent) : s_(std::make_unique<State>()) {
    s_->session = WinHttpOpen(wide(user_agent).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (s_->session) WinHttpSetTimeouts(s_->session, 8000, 8000, 15000, 20000);
    s_->thread = std::thread([s = s_.get()] { s->run(); });
}

RaHttp::~RaHttp() {
    {
        std::lock_guard<std::mutex> lock(s_->mutex);
        s_->stopping = true;
    }
    s_->wake.notify_all();
    // Closing the session ends a request that is still waiting.
    if (s_->session) WinHttpCloseHandle(s_->session);
    s_->thread.join();
}

void RaHttp::send(RaHttpRequest request, std::function<void(const RaHttpResponse&)> done) {
    {
        std::lock_guard<std::mutex> lock(s_->mutex);
        s_->waiting.push_back({std::move(request), std::move(done), {}});
    }
    s_->wake.notify_all();
}

void RaHttp::poll() {
    for (;;) {
        State::Job job;
        {
            std::lock_guard<std::mutex> lock(s_->mutex);
            if (s_->finished.empty()) return;
            job = std::move(s_->finished.front());
            s_->finished.pop_front();
        }
        job.done(job.response);  // may send the next one
    }
}

bool RaHttp::busy() const {
    std::lock_guard<std::mutex> lock(s_->mutex);
    return s_->working || !s_->waiting.empty() || !s_->finished.empty();
}

std::string ra_http_system() {
    // GetVersionEx says 6.2 to a program without a manifest.
    using Get = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof(v);
    if (const HMODULE dll = GetModuleHandleW(L"ntdll.dll"))
        if (const auto get = reinterpret_cast<Get>(
                reinterpret_cast<void*>(GetProcAddress(dll, "RtlGetVersion"))))
            get(&v);
    return "Windows " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion);
}
