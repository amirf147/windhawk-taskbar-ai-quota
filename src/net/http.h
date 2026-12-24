// WinHTTP requests. A request belongs to the thread that makes it, which alone closes its handles:
// WinHTTP forbids closing one while another thread is in a synchronous call on it. Unload only sets
// g_unloading; the request gives up between two calls, so unload waits for the one under way, as
// long as its timeouts let it.

// Closes its handle however the request ends, a failed allocation included. Declare a request's
// after its connection's, and that after its session's.
using HttpHandle = std::unique_ptr<void, decltype([](HINTERNET handle) { WinHttpCloseHandle(handle); })>;

struct HttpResult {
    bool ok = false;
    int status = 0;
    int retryAfterSec = 0;
    std::string body;
};

// Requests carry bearer tokens, refresh tokens or a local CSRF token, which WinHTTP would send
// unchanged to wherever a redirect points: never follow one. A request that can't turn redirects
// off isn't sent.
static bool DisableRedirects(HINTERNET req) {
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    return WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy)) != FALSE;
}

// `timeoutMs` bounds each of resolving, connecting, sending and every receive, and gives up on a
// response still arriving twice that long after the request began. 0: 5 seconds for each stage and
// 10 for every receive, however long the whole response takes, for servers that think for long.
// Neither can interrupt a stage already waiting. WinHTTP looks at its timeouts every 4 seconds, so a
// stage can wait that much longer, and none of them ends headers that keep arriving bit by bit.
static HttpResult HttpRequest(PCWSTR method, PCWSTR host, PCWSTR path, PCWSTR userAgent,
                              const std::wstring& headers, const std::string& body = {},
                              DWORD timeoutMs = 0) {
    HttpResult res;
    const ULONGLONG deadline = timeoutMs ? GetTickCount64() + 2ULL * timeoutMs : 0;
    auto giveUp = [&] {  // Asked between two calls
        return g_unloading || (deadline && GetTickCount64() > deadline);
    };
    HttpHandle ses(WinHttpOpen(userAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
                               0));
    HttpHandle con, req;

    if (ses && !g_unloading) {
        if (timeoutMs) {
            WinHttpSetTimeouts(ses.get(), (int)timeoutMs, (int)timeoutMs, (int)timeoutMs, (int)timeoutMs);
        } else {
            WinHttpSetTimeouts(ses.get(), 5000, 5000, 5000, 10000);
        }
        con.reset(WinHttpConnect(ses.get(), host, INTERNET_DEFAULT_HTTPS_PORT, 0));
        req.reset(con ? WinHttpOpenRequest(con.get(), method, path, nullptr,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           WINHTTP_FLAG_SECURE)
                      : nullptr);
    }

    if (!g_unloading && req && DisableRedirects(req.get()) &&
        WinHttpSendRequest(req.get(), headers.c_str(), (DWORD)headers.size(),
                           body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(),
                           (DWORD)body.size(), (DWORD)body.size(), 0) &&
        !giveUp() && WinHttpReceiveResponse(req.get(), nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                            WINHTTP_NO_HEADER_INDEX);
        res.status = (int)status;

        // An unfollowed redirect comes back as its own response, an HTTP error to the caller. Its
        // target, without query or fragment, shows where a moved endpoint went.
        if (res.status >= 300 && res.status < 400) {
            wchar_t location[1024]{};
            DWORD locationSz = sizeof(location);
            if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                     location, &locationSz, WINHTTP_NO_HEADER_INDEX)) {
                location[0] = L'\0';
            }
            location[wcscspn(location, L"?#")] = L'\0';
            Wh_Log(L"HTTP %d from %s%s: redirect to %s not followed", res.status, host, path,
                   location[0] ? location : L"an unreadable location");
        }

        // Retry-After: delay seconds (digits only), else an HTTP date; either waits at most a day.
        constexpr ULONGLONG kMaxRetryAfterSec = 24ULL * 60 * 60;
        wchar_t ra[128]{};
        DWORD raSz = sizeof(ra);
        if (WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_RETRY_AFTER,
                                WINHTTP_HEADER_NAME_BY_INDEX, ra, &raSz,
                                WINHTTP_NO_HEADER_INDEX)) {
            if (ra[0] && !ra[wcsspn(ra, L"0123456789")]) {
                ULONGLONG seconds = 0;
                for (const wchar_t* digit = ra; *digit; digit++) {
                    seconds = std::min(seconds * 10 + ULONGLONG(*digit - L'0'), kMaxRetryAfterSec);
                }
                res.retryAfterSec = (int)seconds;
            } else {
                SYSTEMTIME st{};
                FILETIME ft{};
                if (WinHttpTimeToSystemTime(ra, &st) && SystemTimeToFileTime(&st, &ft)) {
                    ULONGLONG t = ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
                    ULONGLONG fileMs = t / 10000;
                    if (fileMs > kFileTimeUnixEpochOffsetMs) {
                        ULONGLONG retryUnixMs = fileMs - kFileTimeUnixEpochOffsetMs;
                        ULONGLONG now = NowUnixMs();
                        if (retryUnixMs > now) {
                            ULONGLONG deltaSec = (retryUnixMs - now + 999) / 1000;
                            res.retryAfterSec = (int)std::min(deltaSec, kMaxRetryAfterSec);
                        }
                    }
                }
            }
        }

        bool bodyOk = true;
        for (;;) {
            DWORD available = 0;
            if (giveUp() || !WinHttpQueryDataAvailable(req.get(), &available)) {
                bodyOk = false;
                break;
            }
            if (!available) break;

            size_t prev = res.body.size();
            constexpr size_t kMaxResponseBytes = 4 * 1024 * 1024;
            if (available > kMaxResponseBytes - prev) {
                bodyOk = false;
                break;
            }
            res.body.resize(prev + available);
            DWORD read = 0;
            if (giveUp() || !WinHttpReadData(req.get(), res.body.data() + prev, available, &read)) {
                res.body.resize(prev);
                bodyOk = false;
                break;
            }
            res.body.resize(prev + read);
            if (!read) break;
        }
        res.ok = bodyOk;
    }
    return res;
}
