// From here on, production code calls WinHTTP through a watch: which thread opened and closed each handle,
// whether a call on it was under way then, and how long calls block. Requests go to a local server or the
// test's own choice of host.
#pragma once

struct HttpWatch {
    std::mutex mutex;
    struct Handle {
        DWORD opener;
        int calls;  // Under way on it
    };
    std::map<HINTERNET, Handle> open;
    int opened = 0;
    int foreignCloses = 0;  // By another thread than the opener's: what WinHTTP forbids during a call
    int busyCloses = 0;     // With a call on the handle under way
    int strayCalls = 0;     // On a handle that isn't open (any more)
    int callsInUnload = 0;  // Begun once `unloading` is set
    const std::atomic<bool>* unloading = nullptr;
    double longestMs = 0;   // Of the calls that can block
    double longestCloseMs = 0;

    INTERNET_PORT localPort = 0;  // Requests go to 127.0.0.1 there instead
    bool plain = false;           // Without TLS
    PCWSTR host = nullptr;        // Or to this host

    HINTERNET Opened(HINTERNET handle) {
        std::lock_guard<std::mutex> lock(mutex);
        if (handle) {
            open[handle] = {GetCurrentThreadId(), 0};
            opened++;
        }
        return handle;
    }
    template <typename Call>
    BOOL Blocking(HINTERNET handle, Call&& call) {
        auto count = [&](int by) {
            std::lock_guard<std::mutex> lock(mutex);
            auto found = open.find(handle);
            callsInUnload += by > 0 && unloading && *unloading;
            if (found == open.end()) strayCalls += by > 0;
            else found->second.calls += by;
        };
        count(1);
        LARGE_INTEGER begin, end, frequency;
        QueryPerformanceCounter(&begin);
        const BOOL ok = call();
        const DWORD error = GetLastError();
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        count(-1);
        const double ms = 1000.0 * double(end.QuadPart - begin.QuadPart) / double(frequency.QuadPart);
        {
            std::lock_guard<std::mutex> lock(mutex);
            longestMs = std::max(longestMs, ms);
        }
        SetLastError(error);
        return ok;
    }
    BOOL Close(HINTERNET handle) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (auto found = open.find(handle); found == open.end()) {
                strayCalls++;
            } else {
                foreignCloses += found->second.opener != GetCurrentThreadId();
                busyCloses += found->second.calls > 0;
                open.erase(found);
            }
        }
        LARGE_INTEGER begin, end, frequency;
        QueryPerformanceCounter(&begin);
        const BOOL ok = WinHttpCloseHandle(handle);
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        std::lock_guard<std::mutex> lock(mutex);
        longestCloseMs = std::max(longestCloseMs, 1000.0 * double(end.QuadPart - begin.QuadPart) / double(frequency.QuadPart));
        return ok;
    }
};
static HttpWatch g_http;

static HINTERNET WatchedOpen(PCWSTR agent, DWORD access, PCWSTR proxy, PCWSTR bypass, DWORD flags) {
    return g_http.Opened(WinHttpOpen(agent, access, proxy, bypass, flags));
}
// Never to the host the mod names.
static HINTERNET WatchedConnect(HINTERNET session, PCWSTR, INTERNET_PORT port, DWORD reserved) {
    if (!g_http.localPort && !g_http.host) return nullptr;
    return g_http.Opened(g_http.localPort ? WinHttpConnect(session, L"127.0.0.1", g_http.localPort, reserved) :
                                            WinHttpConnect(session, g_http.host, port, reserved));
}
static HINTERNET WatchedOpenRequest(HINTERNET connection, PCWSTR method, PCWSTR path, PCWSTR version, PCWSTR referrer, PCWSTR* types,
                                    DWORD flags) {
    return g_http.Opened(WinHttpOpenRequest(connection, method, path, version, referrer, types,
                                            g_http.plain ? flags & ~DWORD(WINHTTP_FLAG_SECURE) : flags));
}
static BOOL WatchedSendRequest(HINTERNET request, PCWSTR headers, DWORD headersSize, LPVOID body, DWORD bodySize, DWORD total,
                               DWORD_PTR context) {
    return g_http.Blocking(request, [&] { return WinHttpSendRequest(request, headers, headersSize, body, bodySize, total, context); });
}
static BOOL WatchedReceiveResponse(HINTERNET request, LPVOID reserved) {
    return g_http.Blocking(request, [&] { return WinHttpReceiveResponse(request, reserved); });
}
static BOOL WatchedQueryDataAvailable(HINTERNET request, LPDWORD size) {
    return g_http.Blocking(request, [&] { return WinHttpQueryDataAvailable(request, size); });
}
static BOOL WatchedReadData(HINTERNET request, LPVOID buffer, DWORD size, LPDWORD read) {
    return g_http.Blocking(request, [&] { return WinHttpReadData(request, buffer, size, read); });
}
static BOOL WatchedCloseHandle(HINTERNET handle) { return g_http.Close(handle); }

#define WinHttpOpen WatchedOpen
#define WinHttpConnect WatchedConnect
#define WinHttpOpenRequest WatchedOpenRequest
#define WinHttpSendRequest WatchedSendRequest
#define WinHttpReceiveResponse WatchedReceiveResponse
#define WinHttpQueryDataAvailable WatchedQueryDataAvailable
#define WinHttpReadData WatchedReadData
#define WinHttpCloseHandle WatchedCloseHandle
