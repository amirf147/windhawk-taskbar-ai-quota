// Google Antigravity local language-server discovery and multi-server quota queries.

struct AntigravityServerEndpoint {
    DWORD pid = 0;  // 0 for synthetic/test-injected endpoints
    int port = 0;
    bool secure = true;
    std::wstring csrfToken;
    std::wstring appDataDir;  // Normalized lowercase (default "antigravity")
    AntigravityServerTier tier = AntigravityServerTier::DesktopLanguageServer;
    AntigravityQuotaSource quotaSource = AntigravityQuotaSource::Summary;
    std::wstring lastEmailHash;  // Last observed accountHash on this endpoint
    ULONGLONG discoveredMs = 0;
};

static std::vector<AntigravityServerEndpoint> g_antigravityCachedServers;

// Parse --flag value and --flag=value, including quoted values.
static std::wstring ParseCmdLineFlag(const std::wstring& cmdLine, const std::wstring& flag) {
    const std::wstring needle = L"--" + flag;
    size_t searchFrom = 0;
    while (true) {
        size_t pos = cmdLine.find(needle, searchFrom);
        if (pos == std::wstring::npos) return {};
        size_t after = pos + needle.size();
        bool startsToken = pos == 0 || iswspace(cmdLine[pos - 1]);
        bool hasSeparator = after < cmdLine.size() &&
                            (cmdLine[after] == L'=' || iswspace(cmdLine[after]));
        if (!startsToken || !hasSeparator) {
            searchFrom = after;
            continue;
        }

        size_t valStart = after;
        if (cmdLine[valStart] == L'=') valStart++;
        while (valStart < cmdLine.size() && iswspace(cmdLine[valStart])) valStart++;
        if (valStart == cmdLine.size()) return {};

        wchar_t quote = 0;
        if (cmdLine[valStart] == L'"' || cmdLine[valStart] == L'\'') {
            quote = cmdLine[valStart++];
        }
        size_t valEnd = valStart;
        if (quote) {
            valEnd = cmdLine.find(quote, valStart);
            if (valEnd == std::wstring::npos) return {};
        } else {
            while (valEnd < cmdLine.size() && !iswspace(cmdLine[valEnd])) valEnd++;
        }
        return cmdLine.substr(valStart, valEnd - valStart);
    }
}

// Querying ntdll avoids slow, non-cancellable WMI calls during Explorer unload.
static std::wstring GetProcessCommandLine(DWORD pid) {
    std::wstring result;
    if (g_unloading) return result;

    using NtQueryInformationProcess_t = NTSTATUS(NTAPI*)(
        HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    static auto ntQueryInformationProcess = reinterpret_cast<NtQueryInformationProcess_t>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (!ntQueryInformationProcess) return result;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return result;

    constexpr PROCESSINFOCLASS kProcessCommandLineInformation =
        static_cast<PROCESSINFOCLASS>(60);
    ULONG size = 4096;
    for (int attempt = 0; attempt < 2 && !g_unloading; attempt++) {
        std::vector<BYTE> buffer(size);
        ULONG required = 0;
        NTSTATUS status = ntQueryInformationProcess(
            process, kProcessCommandLineInformation, buffer.data(), size, &required);
        if (status >= 0) {
            auto* commandLine = reinterpret_cast<UNICODE_STRING*>(buffer.data());
            uintptr_t begin = reinterpret_cast<uintptr_t>(buffer.data());
            uintptr_t text = reinterpret_cast<uintptr_t>(commandLine->Buffer);
            uintptr_t end = begin + buffer.size();
            if (commandLine->Buffer && commandLine->Length % sizeof(wchar_t) == 0 &&
                text >= begin && text <= end && commandLine->Length <= end - text) {
                result.assign(commandLine->Buffer, commandLine->Length / sizeof(wchar_t));
            }
            break;
        }
        if (required <= size || required > 1024 * 1024) break;
        size = required;
    }

    CloseHandle(process);
    return result;
}

// Find all TCP listeners owned by an Antigravity process. The explicit command-line
// ports are preferred, but current and older builds don't expose the same flags.
static std::vector<int> FindAntigravityListeningPorts(DWORD pid) {
    std::vector<int> ports;
    for (int attempt = 0; attempt < 3 && !g_unloading; attempt++) {
        ULONG size = 0;
        DWORD rc = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                                       TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (rc != ERROR_INSUFFICIENT_BUFFER || size == 0) break;

        std::vector<BYTE> buffer(size);
        rc = GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET,
                                 TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (rc == ERROR_INSUFFICIENT_BUFFER) continue;
        if (rc != NO_ERROR) break;

        auto* table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buffer.data());
        for (DWORD i = 0; i < table->dwNumEntries; i++) {
            if (table->table[i].dwOwningPid == pid) {
                ports.push_back(ntohs((u_short)table->table[i].dwLocalPort));
            }
        }
        break;
    }

    std::sort(ports.begin(), ports.end());
    ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
    return ports;
}

struct AntigravityUserStatusIdentity {
    bool hasUserStatus = false;
    bool hasErrorMessage = false;
    std::wstring email;  // Normalized email; empty when signed out
};

static HttpResult HttpRequestLocal(int port, bool secure, PCWSTR path, PCWSTR csrfToken,
                                   DWORD timeoutMs);
static bool ParseAntigravityQuotaSummary(const std::string& body, AccountData* d,
                                         AccountError* error);
static bool ParseAntigravityUserStatus(const std::string& body, AccountData* d,
                                       AccountError* error);
static bool ParseAntigravityUserStatusIdentity(const std::string& body,
                                               AntigravityUserStatusIdentity* out);

static bool AntigravityHasUsableQuota(const AccountData& d) {
    return d.win5h.pct >= 0 || d.winWeek.pct >= 0 || d.fableWeek.pct >= 0 ||
           d.antigravityThirdParty5h.pct >= 0 || d.antigravityThirdPartyWeek.pct >= 0;
}

static std::wstring NormalizeAntigravityAppDataDir(std::wstring_view raw) {
    if (raw.empty()) return L"antigravity";
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t c : raw) {
        out.push_back(c >= L'A' && c <= L'Z' ? wchar_t(c - L'A' + L'a') : c);
    }
    return out;
}

// Refreshes g_antigravityCachedServers against current-session Antigravity processes: prunes
// exited PIDs and probes newly seen PIDs, skipping Tier 2/3 discovery within an appDataDir that
// already has a cached Tier 1 desktop language server. Preserves pid == 0 test endpoints when
// process snapshots are unavailable.
static void RefreshAntigravityServerCache(bool* foundUnresolvedServer = nullptr) {
    if (foundUnresolvedServer) *foundUnresolvedServer = false;
    if (g_unloading) return;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    struct Candidate {
        DWORD pid = 0;
        std::wstring mainCsrfToken;
        std::wstring extensionCsrfToken;
        std::wstring appDataDir;
        std::wstring discoveryFolder;
        std::vector<int> explicitMainPorts;
        int extensionPort = 0;
        bool cli = false;
        AntigravityServerTier tier = AntigravityServerTier::DesktopLanguageServer;
    };
    std::vector<Candidate> candidates;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD currentSessionId = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &currentSessionId)) {
        CloseHandle(snap);
        return;
    }

    if (Process32FirstW(snap, &pe)) {
        do {
            if (g_unloading) break;
            std::wstring exeName = pe.szExeFile;
            std::transform(exeName.begin(), exeName.end(), exeName.begin(),
                           [](wchar_t ch) { return (wchar_t)towlower(ch); });
            bool cli = exeName == L"agy.exe" || exeName == L"antigravity-cli.exe" ||
                       exeName == L"antigravity_cli.exe";
            bool languageServer = exeName.rfind(L"language_server", 0) == 0 ||
                                  exeName == L"language-server.exe";
            if (!cli && !languageServer) continue;

            DWORD processSessionId = 0;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &processSessionId) ||
                processSessionId != currentSessionId) {
                continue;
            }

            std::wstring cmdLine = GetProcessCommandLine(pe.th32ProcessID);
            if (cmdLine.empty()) continue;
            std::wstring lowerCmdLine = cmdLine;
            std::transform(lowerCmdLine.begin(), lowerCmdLine.end(), lowerCmdLine.begin(),
                           [](wchar_t ch) { return (wchar_t)towlower(ch); });
            if (languageServer &&
                (lowerCmdLine.find(L"antigravity-cli") != std::wstring::npos ||
                 lowerCmdLine.find(L"antigravity_cli") != std::wstring::npos)) {
                cli = true;
            }
            if (!cli && lowerCmdLine.find(L"antigravity") == std::wstring::npos) continue;

            std::wstring mainCsrf;
            for (PCWSTR flag : std::array<PCWSTR, 2>{L"csrf_token", L"csrf-token"}) {
                mainCsrf = ParseCmdLineFlag(cmdLine, flag);
                if (!mainCsrf.empty()) break;
            }
            std::wstring extensionCsrf;
            for (PCWSTR flag : std::array<PCWSTR, 2>{
                     L"extension_server_csrf_token", L"extension-server-csrf-token"}) {
                extensionCsrf = ParseCmdLineFlag(cmdLine, flag);
                if (!extensionCsrf.empty()) break;
            }
            if ((!mainCsrf.empty() && mainCsrf.find_first_of(L"\r\n") != std::wstring::npos) ||
                (!extensionCsrf.empty() &&
                 extensionCsrf.find_first_of(L"\r\n") != std::wstring::npos)) {
                continue;
            }

            std::wstring rawAppDataDir;
            for (PCWSTR flag : std::array<PCWSTR, 2>{L"app_data_dir", L"app-data-dir"}) {
                rawAppDataDir = ParseCmdLineFlag(cmdLine, flag);
                if (!rawAppDataDir.empty()) break;
            }
            if (rawAppDataDir.empty()) rawAppDataDir = L"antigravity";

            Candidate candidate;
            candidate.pid = pe.th32ProcessID;
            candidate.mainCsrfToken = std::move(mainCsrf);
            candidate.extensionCsrfToken = std::move(extensionCsrf);
            candidate.appDataDir = NormalizeAntigravityAppDataDir(rawAppDataDir);
            candidate.cli = cli;
            // A server given its token in its environment writes it to a discovery file under
            // <home>\.gemini\<app data dir>\daemon.
            if (candidate.mainCsrfToken.empty()) {
                wchar_t home[MAX_PATH];
                DWORD homeLength = GetEnvironmentVariableW(L"USERPROFILE", home, ARRAYSIZE(home));
                if (homeLength > 0 && homeLength < ARRAYSIZE(home) &&
                    rawAppDataDir.find_first_of(L"\\/:") == std::wstring::npos &&
                    rawAppDataDir.find_first_not_of(L'.') != std::wstring::npos) {
                    candidate.discoveryFolder =
                        std::wstring(home, homeLength) + L"\\.gemini\\" + rawAppDataDir + L"\\daemon";
                }
            }
            bool ide = lowerCmdLine.find(L"antigravity-ide") != std::wstring::npos ||
                       lowerCmdLine.find(L"antigravity ide") != std::wstring::npos ||  // i18n-en
                       lowerCmdLine.find(L"\\extensions\\antigravity\\") != std::wstring::npos ||
                       lowerCmdLine.find(L"/extensions/antigravity/") != std::wstring::npos;
            candidate.tier = cli ? AntigravityServerTier::Cli :
                             ide ? AntigravityServerTier::IdeExtension :
                                   AntigravityServerTier::DesktopLanguageServer;
            for (PCWSTR flag : std::array<PCWSTR, 4>{
                     L"https_server_port", L"server_port",
                     L"https-server-port", L"server-port"}) {
                std::wstring value = ParseCmdLineFlag(cmdLine, flag);
                if (value.empty()) continue;
                wchar_t* end = nullptr;
                unsigned long port = wcstoul(value.c_str(), &end, 10);
                if (end && !*end && port > 0 && port <= 65535 &&
                    std::find(candidate.explicitMainPorts.begin(),
                              candidate.explicitMainPorts.end(), (int)port) ==
                        candidate.explicitMainPorts.end()) {
                    candidate.explicitMainPorts.push_back((int)port);
                }
            }
            for (PCWSTR flag : std::array<PCWSTR, 2>{
                     L"extension_server_port", L"extension-server-port"}) {
                std::wstring value = ParseCmdLineFlag(cmdLine, flag);
                if (value.empty()) continue;
                wchar_t* end = nullptr;
                unsigned long port = wcstoul(value.c_str(), &end, 10);
                if (end && !*end && port > 0 && port <= 65535) {
                    candidate.extensionPort = (int)port;
                    break;
                }
            }
            candidates.push_back(std::move(candidate));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (g_unloading) return;

    const ULONGLONG now = NowUnixMs();
    std::erase_if(g_antigravityCachedServers, [&](const AntigravityServerEndpoint& ep) {
        if (ep.pid == 0) return false;
        bool alive = std::any_of(candidates.begin(), candidates.end(),
                                 [&](const Candidate& c) { return c.pid == ep.pid; });
        if (!alive) return true;
        // Periodically re-probe legacy UserStatus servers in case Summary becomes available.
        if (ep.quotaSource == AntigravityQuotaSource::UserStatus &&
            (ep.discoveredMs == 0 || now < ep.discoveredMs ||
             now - ep.discoveredMs >= 5ULL * 60 * 1000)) {
            return true;
        }
        return false;
    });

    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        if (a.appDataDir != b.appDataDir) return a.appDataDir < b.appDataDir;
        return int(a.tier) < int(b.tier);
    });

    auto hasCachedPid = [](DWORD pid) {
        return std::any_of(g_antigravityCachedServers.begin(), g_antigravityCachedServers.end(),
                           [pid](const AntigravityServerEndpoint& ep) { return ep.pid == pid; });
    };
    auto hasCachedTier1 = [](const std::wstring& appDataDir) {
        return std::any_of(g_antigravityCachedServers.begin(), g_antigravityCachedServers.end(),
                           [&](const AntigravityServerEndpoint& ep) {
                               return ep.appDataDir == appDataDir &&
                                      ep.tier == AntigravityServerTier::DesktopLanguageServer;
                           });
    };

    for (auto& candidate : candidates) {
        if (g_unloading) return;
        if (hasCachedPid(candidate.pid)) continue;
        // Avoid probing lagging Tier 2/3 servers in an appDataDir whose Tier 1 server is active.
        if (candidate.tier != AntigravityServerTier::DesktopLanguageServer &&
            hasCachedTier1(candidate.appDataDir)) {
            continue;
        }

        struct ProbeEndpoint {
            int port;
            bool secure;
            const std::wstring* csrfToken;
        };
        std::vector<ProbeEndpoint> endpoints;
        auto addEndpoint = [&](int port, bool secure, const std::wstring* token) {
            if (port <= 0 || port > 65535) return;
            for (const ProbeEndpoint& existing : endpoints) {
                if (existing.port == port && existing.secure == secure) return;
            }
            endpoints.push_back({port, secure, token});
        };

        std::vector<int> ports = candidate.explicitMainPorts;
        ports.erase(std::remove(ports.begin(), ports.end(), candidate.extensionPort),
                    ports.end());
        for (int port : FindAntigravityListeningPorts(candidate.pid)) {
            if (port == candidate.extensionPort) continue;
            if (std::find(ports.begin(), ports.end(), port) == ports.end()) ports.push_back(port);
        }

        // The discovery file of the server's HTTP port names its PID, ports and token. Files
        // outlive their server and a later one can take the port: only one naming this PID counts.
        int hubHttpsPort = 0;
        int hubHttpPort = 0;
        if (candidate.mainCsrfToken.empty() && !candidate.discoveryFolder.empty()) {
            for (int port : ports) {
                winrt::file_handle file{CreateFileW(
                    (candidate.discoveryFolder + L"\\hub_" + std::to_wstring(port) + L".json").c_str(),
                    GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
                std::string text(4096, '\0');
                DWORD read = 0;
                if (!file || !ReadFile(file.get(), text.data(), (DWORD)text.size(), &read, nullptr)) {
                    continue;
                }
                text.resize(read);
                try {
                    auto discovery = JsonObject::Parse(Utf8ToWide(text));
                    std::wstring token = GetStr(discovery, L"csrfToken");
                    if (GetNum(discovery, L"pid") == candidate.pid && !token.empty() &&
                        token.find_first_of(L"\r\n") == std::wstring::npos) {
                        candidate.mainCsrfToken = std::move(token);
                        hubHttpsPort = (int)GetNum(discovery, L"httpsPort", 0);
                        hubHttpPort = (int)GetNum(discovery, L"httpPort", 0);
                        break;
                    }
                } catch (...) {
                    // Not a discovery file.
                }
            }
        }

        if (candidate.cli || !candidate.mainCsrfToken.empty()) {
            // Prefer the hub discovery file's primary ports before generic listening ports to skip
            // ephemeral 401/404 secondary ports opened by language_server.exe.
            if (hubHttpsPort > 0) addEndpoint(hubHttpsPort, true, &candidate.mainCsrfToken);
            if (hubHttpPort > 0) addEndpoint(hubHttpPort, false, &candidate.mainCsrfToken);
            for (int port : ports) {
                addEndpoint(port, true, &candidate.mainCsrfToken);
                addEndpoint(port, false, &candidate.mainCsrfToken);
            }
        }
        if (candidate.extensionPort > 0 && !candidate.extensionCsrfToken.empty()) {
            addEndpoint(candidate.extensionPort, false, &candidate.extensionCsrfToken);
        }
        if (endpoints.empty() && !candidate.cli && foundUnresolvedServer) *foundUnresolvedServer = true;

        bool resolved = false;
        for (const auto& endpoint : endpoints) {
            if (g_unloading) return;
            HttpResult status = HttpRequestLocal(
                endpoint.port, endpoint.secure,
                L"/exa.language_server_pb.LanguageServerService/GetUserStatus",
                endpoint.csrfToken->c_str(), 1500);
            if (!status.ok) continue;
            if (status.status != 200) continue;

            AntigravityUserStatusIdentity identity;
            if (!ParseAntigravityUserStatusIdentity(status.body, &identity) || !identity.hasUserStatus) {
                continue;
            }

            AntigravityQuotaSource quotaSource = AntigravityQuotaSource::Summary;
            if (!identity.email.empty() && !identity.hasErrorMessage) {
                HttpResult quota = HttpRequestLocal(
                    endpoint.port, endpoint.secure,
                    L"/exa.language_server_pb.LanguageServerService/RetrieveUserQuotaSummary",
                    endpoint.csrfToken->c_str(), 1500);
                if (g_unloading) return;
                if (quota.ok) {
                    AccountData probeSummary;
                    bool summaryOk = quota.status == 200 &&
                                     ParseAntigravityQuotaSummary(quota.body, &probeSummary, nullptr);
                    if (!summaryOk) {
                        AccountData probeLegacy;
                        bool legacyOk = ParseAntigravityUserStatus(status.body, &probeLegacy, nullptr) &&
                                        AntigravityHasUsableQuota(probeLegacy);
                        bool summaryUnsupported = quota.status == 404 || quota.status == 405 ||
                                                  quota.status == 501 ||
                                                  (quota.status == 200 && legacyOk);
                        if (summaryUnsupported) quotaSource = AntigravityQuotaSource::UserStatus;
                    }
                }
            }

            AntigravityServerEndpoint cached;
            cached.pid = candidate.pid;
            cached.port = endpoint.port;
            cached.secure = endpoint.secure;
            cached.csrfToken = *endpoint.csrfToken;
            cached.appDataDir = candidate.appDataDir;
            cached.tier = candidate.tier;
            cached.quotaSource = quotaSource;
            cached.discoveredMs = NowUnixMs();
            g_antigravityCachedServers.push_back(std::move(cached));
            resolved = true;
            break;
        }
        if (!resolved && !candidate.cli && foundUnresolvedServer) *foundUnresolvedServer = true;
    }
}

// The language server is loopback-only and may use a self-signed HTTPS certificate.
static HttpResult HttpRequestLocal(int port, bool secure, PCWSTR path, PCWSTR csrfToken,
                                   DWORD timeoutMs) {
    HttpResult res;
    // Declared before the request's handle: WinHTTP can read it until that is closed.
    std::string body =
        R"({"metadata":{"ideName":"antigravity","extensionName":"antigravity","ideVersion":"unknown","locale":"en"}})";
    HttpHandle ses(WinHttpOpen(L"taskbar-ai-quota/0.11", WINHTTP_ACCESS_TYPE_NO_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    HttpHandle con, req;

    if (ses && !g_unloading) {
        WinHttpSetTimeouts(ses.get(), timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        con.reset(WinHttpConnect(ses.get(), L"127.0.0.1", (INTERNET_PORT)port, 0));
        req.reset(con ? WinHttpOpenRequest(con.get(), L"POST", path, nullptr,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           secure ? WINHTTP_FLAG_SECURE : 0)
                      : nullptr);
    }

    if (req && secure) {
        DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                      SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        WinHttpSetOption(req.get(), WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
    }

    std::wstring headers = L"Content-Type: application/json\r\nConnect-Protocol-Version: 1\r\n";  // i18n-en
    if (csrfToken && *csrfToken) {
        headers += L"X-Codeium-Csrf-Token: ";
        headers += csrfToken;
        headers += L"\r\n";
    }

    if (!g_unloading && req && DisableRedirects(req.get()) &&
        WinHttpSendRequest(req.get(), headers.c_str(), (DWORD)headers.size(),
                           (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) &&
        !g_unloading && WinHttpReceiveResponse(req.get(), nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                            WINHTTP_NO_HEADER_INDEX);
        res.status = (int)status;

        bool bodyOk = true;
        for (;;) {
            DWORD available = 0;
            if (g_unloading || !WinHttpQueryDataAvailable(req.get(), &available)) { bodyOk = false; break; }
            if (!available) break;
            size_t prev = res.body.size();
            if (available > 2 * 1024 * 1024 - prev) { bodyOk = false; break; }
            res.body.resize(prev + available);
            DWORD read = 0;
            if (g_unloading || !WinHttpReadData(req.get(), res.body.data() + prev, available, &read)) {
                res.body.resize(prev); bodyOk = false; break;
            }
            res.body.resize(prev + read);
            if (!read) break;
        }
        res.ok = bodyOk;
    }
    return res;
}

static bool ParseAntigravityQuotaSummary(const std::string& body, AccountData* d, AccountError* error) {
    try {
        auto root = JsonObject::Parse(Utf8ToWide(body));
        JsonObject summary = root;
        if (auto response = GetObj(root, L"response")) summary = response;
        else if (auto wrapped = GetObj(root, L"summary")) summary = wrapped;

        if (!summary.HasKey(L"groups")) {
            if (error) *error = {AccountErrorCode::NoQuotaGroups};
            return false;
        }
        auto groupsVal = summary.GetNamedValue(L"groups");
        if (groupsVal.ValueType() != JsonValueType::Array) {
            if (error) *error = {AccountErrorCode::QuotaGroupsNotArray};
            return false;
        }

        auto groups = groupsVal.GetArray();
        bool parsed = false;
        constexpr ULONGLONG kHourMs = 60ULL * 60 * 1000;
        auto endsWith = [](const std::wstring& value, PCWSTR suffix) {
            size_t suffixLength = wcslen(suffix);
            return value.size() >= suffixLength &&
                   value.compare(value.size() - suffixLength, suffixLength, suffix) == 0;
        };
        for (uint32_t i = 0; i < groups.Size(); ++i) {
            if (groups.GetAt(i).ValueType() != JsonValueType::Object) continue;
            auto grp = groups.GetAt(i).GetObject();
            std::wstring groupName = GetStr(grp, L"displayName");
            std::wstring dispName = groupName;
            std::transform(dispName.begin(), dispName.end(), dispName.begin(),
                           [](wchar_t ch) { return (wchar_t)towlower(ch); });
            bool geminiGroup = dispName.find(L"gemini") != std::wstring::npos;
            bool argonGroup = dispName.find(L"argon") != std::wstring::npos;
            bool thirdPartyGroup = dispName.find(L"claude") != std::wstring::npos ||
                                   dispName.find(L"gpt") != std::wstring::npos;

            if (!grp.HasKey(L"buckets")) continue;
            auto bucketsVal = grp.GetNamedValue(L"buckets");
            if (bucketsVal.ValueType() != JsonValueType::Array) continue;

            auto buckets = bucketsVal.GetArray();
            for (uint32_t j = 0; j < buckets.Size(); ++j) {
                if (buckets.GetAt(j).ValueType() != JsonValueType::Object) continue;
                auto bucket = buckets.GetAt(j).GetObject();
                if (GetBool(bucket, L"disabled")) continue;
                std::wstring rawBucketId = GetStr(bucket, L"bucketId");
                std::wstring rawWindow = GetStr(bucket, L"window");
                std::wstring bucketId = rawBucketId;
                std::wstring window = rawWindow;
                std::transform(bucketId.begin(), bucketId.end(), bucketId.begin(),
                               [](wchar_t ch) { return (wchar_t)towlower(ch); });
                std::transform(window.begin(), window.end(), window.begin(),
                               [](wchar_t ch) { return (wchar_t)towlower(ch); });
                bool isWeekly = window == L"weekly" || endsWith(bucketId, L"-weekly");
                bool is5h = window == L"5h" || endsWith(bucketId, L"-5h");
                bool is3h = window == L"3h" || endsWith(bucketId, L"-3h");
                bool isHourly = window == L"hourly" || window == L"1h" ||
                                endsWith(bucketId, L"-hourly") ||
                                endsWith(bucketId, L"-1h");
                bool isSession = window == L"session" || endsWith(bucketId, L"-session");
                bool isShort = is5h || is3h || isHourly || isSession;
                if (isWeekly) isShort = false;
                // Gemini Argon is a pool of its own, read weekly: its other windows stay out of
                // the Gemini readings, as rows.
                bool argonBucket = argonGroup || bucketId.find(L"argon") != std::wstring::npos;
                bool geminiBucket = bucketId.rfind(L"gemini-", 0) == 0 ||
                                     (bucketId.rfind(L"3p-", 0) != 0 && geminiGroup);
                bool thirdPartyBucket = bucketId.rfind(L"3p-", 0) == 0 ||
                                         (!geminiBucket && thirdPartyGroup);
                WindowUsage* target = nullptr;
                if (argonBucket) {
                    if (isWeekly) target = &d->fableWeek;
                } else if (isShort || isWeekly) {
                    if (geminiBucket) {
                        target = isShort ? &d->win5h : &d->winWeek;
                    } else if (thirdPartyBucket) {
                        target = isShort ? &d->antigravityThirdParty5h :
                                           &d->antigravityThirdPartyWeek;
                    }
                }

                double remaining = GetNum(bucket, L"remainingFraction", -1);
                std::wstring resetTimeStr = GetStr(bucket, L"resetTime");
                if (auto nested = GetObj(bucket, L"remaining")) {
                    if (remaining < 0) remaining = GetNum(nested, L"remainingFraction", -1);
                    if (remaining < 0 && GetStr(nested, L"case") == L"remainingFraction") {
                        remaining = GetNum(nested, L"value", -1);
                    }
                    if (resetTimeStr.empty()) resetTimeStr = GetStr(nested, L"resetTime");
                }
                if (!std::isfinite(remaining) || remaining < 0 || remaining > 1) continue;

                ULONGLONG resetMs = ParseIso8601Ms(resetTimeStr);
                double usedPct = std::clamp((1.0 - remaining) * 100.0, 0.0, 100.0);
                ULONGLONG durationMs = isWeekly ? kWeeklyWindowMs : is5h ? kFiveHourWindowMs :
                                       is3h ? 3 * kHourMs : isHourly ? kHourMs : 0;
                if (target) {
                    // Duplicate rows can occur during model rollouts; keep the limiting pool.
                    if (target->pct < usedPct) {
                        target->pct = usedPct;
                        target->resetUnixMs = resetMs;
                        target->windowDurationMs = durationMs;
                    }
                    parsed = true;
                    continue;
                }

                // As without a summary, lite, autocomplete and image models get no row.
                std::wstring bucketName = GetStr(bucket, L"displayName");
                std::wstring identity = dispName + L" " + bucketId + L" " + bucketName;
                std::transform(identity.begin(), identity.end(), identity.begin(),
                               [](wchar_t ch) { return (wchar_t)towlower(ch); });
                if (identity.find(L"lite") != std::wstring::npos ||
                    identity.find(L"autocomplete") != std::wstring::npos ||
                    identity.find(L"image") != std::wstring::npos) {
                    continue;
                }

                // Every other bucket is a flyout row: named by its group (Argon for an Argon
                // bucket in another group) and its window, by length when known (also daily,
                // <N>h or <N>d, from the window or the bucket ID's end), else by the bucket's name.
                if (!durationMs) {
                    std::wstring cadence =
                        window.empty() ? bucketId.substr(bucketId.rfind(L'-') + 1) : window;
                    wchar_t* unit = nullptr;
                    unsigned long count = wcstoul(cadence.c_str(), &unit, 10);
                    if (cadence == L"daily") {
                        durationMs = 24 * kHourMs;
                    } else if (count > 0 && count <= 1000 && unit[0] && !unit[1]) {
                        durationMs = unit[0] == L'h' ? count * kHourMs :
                                     unit[0] == L'd' ? count * 24 * kHourMs : 0;
                    }
                }
                std::wstring name = argonBucket && !argonGroup ? L"Argon" : groupName;  // i18n-en
                if (name.empty()) name = rawBucketId;
                if (!durationMs) {
                    std::wstring detail = bucketName;
                    if (detail.empty()) detail = rawWindow;
                    if (!detail.empty()) name += name.empty() ? detail : L" " + detail;
                }
                AddExtraQuota(d, std::move(name), {usedPct, resetMs, durationMs});
            }
        }

        // Rows only accompany the main readings: a summary without any counts as unsupported.
        if (!parsed) d->extraQuotas.clear();
        if (!parsed && error) *error = {AccountErrorCode::NoUsableQuotaBuckets};
        return parsed;
    } catch (...) {
        if (error) *error = {AccountErrorCode::QuotaSummaryInvalid};
        return false;
    }
}

static bool ParseAntigravityUserStatus(const std::string& body, AccountData* d,
                                       AccountError* error) {
    try {
        bool hasSummaryGeminiShort = d->win5h.pct >= 0;
        bool hasSummaryThirdPartyShort = d->antigravityThirdParty5h.pct >= 0;
        bool hasSummary = hasSummaryGeminiShort || hasSummaryThirdPartyShort ||
                          d->winWeek.pct >= 0 || d->fableWeek.pct >= 0 ||
                          d->antigravityThirdPartyWeek.pct >= 0;
        auto root = JsonObject::Parse(Utf8ToWide(body));
        JsonObject payload = root;
        if (auto response = GetObj(root, L"response")) payload = response;
        auto userStatus = GetObj(payload, L"userStatus");
        if (!userStatus) {
            if (error) *error = {AccountErrorCode::NoUserStatus};
            return false;
        }
        std::wstring plan;
        auto tier = GetObj(userStatus, L"userTier");
        if (tier) plan = GetStr(tier, L"name");
        auto planInfo = GetObj(payload, L"planInfo");
        if (!planInfo) {
            if (auto planStatus = GetObj(userStatus, L"planStatus")) {
                planInfo = GetObj(planStatus, L"planInfo");
            }
        }
        if (plan.empty()) plan = GetStr(planInfo, L"planDisplayName");
        if (plan.empty()) plan = GetStr(planInfo, L"planName");
        if (plan.empty()) plan = GetStr(planInfo, L"displayName");
        if (plan.empty()) plan = GetStr(planInfo, L"productName");
        if (plan.empty()) plan = GetStr(planInfo, L"planShortName");
        if (plan.empty()) plan = GetStr(tier, L"description");
        if (plan.rfind(L"Google AI ", 0) == 0) plan.erase(0, 10);  // i18n-en
        if (!plan.empty()) d->plan = std::move(plan);

        auto configData = GetObj(userStatus, L"cascadeModelConfigData");
        if (configData && configData.HasKey(L"clientModelConfigs")) {
            auto configsValue = configData.GetNamedValue(L"clientModelConfigs");
            if (configsValue.ValueType() == JsonValueType::Array) {
                auto configs = configsValue.GetArray();
                for (uint32_t i = 0; i < configs.Size(); i++) {
                    if (configs.GetAt(i).ValueType() != JsonValueType::Object) continue;
                    auto config = configs.GetAt(i).GetObject();
                    auto quota = GetObj(config, L"quotaInfo");
                    if (!quota) continue;

                    std::wstring label = GetStr(config, L"label");
                    std::wstring identity = label;
                    if (auto modelOrAlias = GetObj(config, L"modelOrAlias")) {
                        identity += L" " + GetStr(modelOrAlias, L"model");
                    }
                    std::transform(identity.begin(), identity.end(), identity.begin(),
                                   [](wchar_t ch) { return (wchar_t)towlower(ch); });
                    if (identity.find(L"lite") != std::wstring::npos ||
                        identity.find(L"autocomplete") != std::wstring::npos ||
                        identity.find(L"image") != std::wstring::npos) {
                        continue;
                    }

                    // Model quota has no window to tell Gemini Argon's weekly pool from others:
                    // it stays out of the Gemini reading, as a row. Rows (Argon, other model
                    // families) come only without a quota summary, which reports the pools.
                    bool argon = identity.find(L"argon") != std::wstring::npos;
                    WindowUsage* target = nullptr;
                    if (!argon) {
                        if (identity.find(L"gemini") != std::wstring::npos) {
                            target = &d->win5h;
                        } else if (identity.find(L"claude") != std::wstring::npos ||
                                   identity.find(L"gpt") != std::wstring::npos ||
                                   identity.find(L"openai") != std::wstring::npos) {
                            target = &d->antigravityThirdParty5h;
                        }
                    }
                    if ((!target && hasSummary) ||
                        (target == &d->win5h && hasSummaryGeminiShort) ||
                        (target == &d->antigravityThirdParty5h &&
                         hasSummaryThirdPartyShort)) {
                        continue;
                    }

                    std::wstring resetTime = GetStr(quota, L"resetTime");
                    double remaining = GetNum(quota, L"remainingFraction", -1);
                    // QuotaInfo.remaining_fraction is an implicit-presence proto3 scalar:
                    // an exhausted zero is omitted while reset_time remains populated.
                    if (remaining < 0 && !resetTime.empty()) remaining = 0;
                    if (!std::isfinite(remaining) || remaining < 0 || remaining > 1) continue;

                    double usedPct = std::clamp((1.0 - remaining) * 100.0, 0.0, 100.0);
                    if (!target) {
                        // Argon's models share one pool, named like the Gemini and Claude/GPT
                        // pools' current limits; other models go by their label.
                        AddExtraQuota(d, argon ? L"Argon" : label,  // i18n-en
                                      {usedPct, ParseIso8601Ms(resetTime), 0}, argon);
                        continue;
                    }
                    if (target->pct < usedPct) {
                        target->pct = usedPct;
                        target->resetUnixMs = ParseIso8601Ms(resetTime);
                        // Legacy model quota can mirror either limiting cadence.
                        target->windowDurationMs = 0;
                    }
                }
            }
        }
        return true;
    } catch (...) {
        if (error) *error = {AccountErrorCode::UserStatusInvalid};
        return false;
    }
}

static bool ParseAntigravityUserStatusIdentity(const std::string& body,
                                               AntigravityUserStatusIdentity* out) {
    *out = {};
    try {
        auto root = JsonObject::Parse(Utf8ToWide(body));
        JsonObject payload = root;
        if (auto response = GetObj(root, L"response")) payload = response;
        auto userStatus = GetObj(payload, L"userStatus");
        if (!userStatus) return false;
        out->hasUserStatus = true;
        out->email = NormalizeAntigravityEmail(GetStr(userStatus, L"email"));
        if (auto configData = GetObj(userStatus, L"cascadeModelConfigData")) {
            out->hasErrorMessage = !GetStr(configData, L"errorMessage").empty();
        }
        return true;
    } catch (...) {
        return false;
    }
}

// Polls all local Antigravity language servers once per fetch round using appDataDir-grouped
// 3-tier precedence, switch-time identity bracketing, and warmup downgrade protection. Also
// publishes discovered signed-in sessions to g_antigravityActiveSessions for Settings > Accounts.
static AntigravityRoundSnapshot PollAntigravityRound() {
    AntigravityRoundSnapshot round;
    if (g_unloading) return round;

    auto authenticationFailed = [](const HttpResult& result) {
        return result.ok && (result.status == 401 || result.status == 403);
    };
    auto betterSession = [](const AntigravitySessionReading& candidate,
                            const AntigravitySessionReading& existing) {
        if (int(candidate.tier) != int(existing.tier)) {
            return int(candidate.tier) < int(existing.tier);
        }
        return candidate.quotaSource == AntigravityQuotaSource::Summary &&
               existing.quotaSource != AntigravityQuotaSource::Summary;
    };
    auto mergeSession = [&](AntigravitySessionReading reading) {
        for (AntigravitySessionReading& existing : round.sessions) {
            if (existing.accountHash != reading.accountHash) continue;
            if (betterSession(reading, existing)) existing = std::move(reading);
            return;
        }
        round.sessions.push_back(std::move(reading));
    };

    bool foundUnresolved = false;
    for (int attempt = 0; attempt < 2 && !g_unloading; ++attempt) {
        bool unresolvedPass = false;
        RefreshAntigravityServerCache(&unresolvedPass);
        foundUnresolved = foundUnresolved || unresolvedPass;
        if (g_unloading) return round;

        // Deterministic group order: default "antigravity" first, then alphabetical; within each
        // appDataDir, DesktopLanguageServer -> Cli -> IdeExtension.
        std::stable_sort(g_antigravityCachedServers.begin(), g_antigravityCachedServers.end(),
                         [](const AntigravityServerEndpoint& a, const AntigravityServerEndpoint& b) {
                             bool aDef = a.appDataDir == L"antigravity";
                             bool bDef = b.appDataDir == L"antigravity";
                             if (aDef != bDef) return aDef;
                             if (a.appDataDir != b.appDataDir) return a.appDataDir < b.appDataDir;
                             if (int(a.tier) != int(b.tier)) return int(a.tier) < int(b.tier);
                             return a.discoveredMs < b.discoveredMs;
                         });

        std::vector<std::pair<DWORD, int>> invalidatedEndpoints;
        std::wstring currentDir;
        bool tier1Answered = false;
        bool tier2GotSignedIn = false;

        for (size_t idx = 0; idx < g_antigravityCachedServers.size() && !g_unloading; ++idx) {
            AntigravityServerEndpoint& ep = g_antigravityCachedServers[idx];
            if (idx == 0 || ep.appDataDir != currentDir) {
                currentDir = ep.appDataDir;
                tier1Answered = false;
                tier2GotSignedIn = false;
            }
            // Tier 1 desktop language_server* is authoritative in its appDataDir.
            if (tier1Answered && ep.tier != AntigravityServerTier::DesktopLanguageServer) continue;
            // Once a CLI daemon in this appDataDir returns a live session, skip sibling CLI/IDE.
            if (tier2GotSignedIn && ep.tier >= AntigravityServerTier::Cli) continue;

            HttpResult statusResult = HttpRequestLocal(
                ep.port, ep.secure,
                L"/exa.language_server_pb.LanguageServerService/GetUserStatus",
                ep.csrfToken.c_str(), 5000);
            if (g_unloading) break;

            if (!statusResult.ok || authenticationFailed(statusResult)) {
                if (!round.fallbackError) {
                    round.fallbackError = !statusResult.ok
                                              ? AccountError{AccountErrorCode::LanguageServerNetwork}
                                              : AccountError{.code = AccountErrorCode::LanguageServerHttp,
                                                             .status = statusResult.status};
                }
                if (ep.pid != 0) invalidatedEndpoints.push_back({ep.pid, ep.port});
                continue;
            }
            if (statusResult.status != 200) {
                if (!round.fallbackError) {
                    round.fallbackError = {.code = AccountErrorCode::LanguageServerHttp,
                                           .status = statusResult.status};
                }
                continue;
            }

            AntigravityUserStatusIdentity identity;
            if (!ParseAntigravityUserStatusIdentity(statusResult.body, &identity) ||
                !identity.hasUserStatus) {
                if (!round.fallbackError) {
                    round.fallbackError = {identity.hasUserStatus ? AccountErrorCode::UserStatusInvalid
                                                                  : AccountErrorCode::NoUserStatus};
                }
                continue;
            }

            round.foundAnyServer = true;
            if (ep.tier == AntigravityServerTier::DesktopLanguageServer) tier1Answered = true;

            if (identity.email.empty()) {
                ep.lastEmailHash.clear();
                round.anySignedOutServer = true;
                continue;
            }

            std::wstring emailHash = AntigravityAccountHash(identity.email);
            if (emailHash.empty()) {
                if (!round.fallbackError) round.fallbackError = {AccountErrorCode::InternalError};
                continue;
            }
            std::wstring emailHint = MaskAntigravityEmail(identity.email);
            const bool identityChanged = !ep.lastEmailHash.empty() && ep.lastEmailHash != emailHash;

            AccountData fresh;
            HttpResult summaryResult;
            bool summaryParsed = false;
            AccountError parseError;
            if (ep.quotaSource == AntigravityQuotaSource::Summary) {
                summaryResult = HttpRequestLocal(
                    ep.port, ep.secure,
                    L"/exa.language_server_pb.LanguageServerService/RetrieveUserQuotaSummary",
                    ep.csrfToken.c_str(), 5000);
                if (g_unloading) break;
                if (summaryResult.ok && summaryResult.status == 200) {
                    summaryParsed = ParseAntigravityQuotaSummary(summaryResult.body, &fresh, &parseError);
                }
            }

            AccountError statusError;
            if (!ParseAntigravityUserStatus(statusResult.body, &fresh, &statusError) && !parseError) {
                parseError = std::move(statusError);
            }

            // Switch-time mismatch bracket: if a cached server's email changed in place, re-check
            // GetUserStatus after RetrieveUserQuotaSummary so old quota never pairs with new email.
            if (identityChanged && ep.quotaSource == AntigravityQuotaSource::Summary && !g_unloading) {
                HttpResult confirmResult = HttpRequestLocal(
                    ep.port, ep.secure,
                    L"/exa.language_server_pb.LanguageServerService/GetUserStatus",
                    ep.csrfToken.c_str(), 5000);
                if (g_unloading) break;
                AntigravityUserStatusIdentity confirmIdentity;
                std::wstring confirmHash;
                if (confirmResult.ok && confirmResult.status == 200 &&
                    ParseAntigravityUserStatusIdentity(confirmResult.body, &confirmIdentity) &&
                    confirmIdentity.hasUserStatus && !confirmIdentity.email.empty()) {
                    confirmHash = AntigravityAccountHash(confirmIdentity.email);
                }
                if (confirmHash != emailHash) {
                    ep.lastEmailHash.clear();
                    round.anyWarmupServer = true;
                    continue;
                }
            }

            const bool parsed = AntigravityHasUsableQuota(fresh);

            // Warmup downgrade guard: transient empty HTTP 200 summary while GetUserStatus still
            // reports cascadeModelConfigData.errorMessage must not downgrade Summary -> UserStatus.
            if (!parsed && identity.hasErrorMessage) {
                ep.lastEmailHash = emailHash;
                round.anyWarmupServer = true;
                continue;
            }

            if (ep.quotaSource == AntigravityQuotaSource::Summary && summaryResult.ok) {
                const bool summaryUnsupported =
                    summaryResult.status == 404 || summaryResult.status == 405 ||
                    summaryResult.status == 501 ||
                    (summaryResult.status == 200 && !summaryParsed && !identity.hasErrorMessage && parsed);
                if (summaryUnsupported) {
                    ep.quotaSource = AntigravityQuotaSource::UserStatus;
                    ep.discoveredMs = NowUnixMs();
                }
            }

            if (!parsed) {
                if (!round.fallbackError) {
                    if (ep.quotaSource == AntigravityQuotaSource::Summary && !summaryResult.ok) {
                        round.fallbackError = {AccountErrorCode::LanguageServerNetwork};
                    } else if (ep.quotaSource == AntigravityQuotaSource::Summary &&
                               summaryResult.ok && summaryResult.status != 200) {
                        round.fallbackError = {.code = AccountErrorCode::LanguageServerHttp,
                                               .status = summaryResult.status};
                    } else {
                        round.fallbackError =
                            parseError ? parseError : AccountError{AccountErrorCode::NoUsableQuota};
                    }
                }
                continue;
            }

            ep.lastEmailHash = emailHash;
            fresh.stale = false;
            fresh.lastSuccessMs = NowUnixMs();
            mergeSession({std::move(emailHash), std::move(emailHint), std::move(fresh),
                          ep.quotaSource, ep.tier});
            if (ep.tier == AntigravityServerTier::Cli) tier2GotSignedIn = true;
        }

        if (invalidatedEndpoints.empty() || g_unloading) break;
        std::erase_if(g_antigravityCachedServers, [&](const AntigravityServerEndpoint& ep) {
            return std::any_of(invalidatedEndpoints.begin(), invalidatedEndpoints.end(),
                               [&](const auto& inv) { return inv.first == ep.pid && inv.second == ep.port; });
        });
        // Retry once after dropping stale cached endpoints; keep already-found sessions and reset
        // fallbackError if rediscovery succeeds.
        if (round.sessions.empty()) round.fallbackError = {};
    }

    if (foundUnresolved) round.foundAnyServer = true;

    std::stable_sort(round.sessions.begin(), round.sessions.end(),
                     [&](const AntigravitySessionReading& a, const AntigravitySessionReading& b) {
                         return betterSession(a, b);
                     });

    if (!g_unloading) {
        std::vector<AntigravityActiveSession> published;
        published.reserve(round.sessions.size());
        for (const AntigravitySessionReading& session : round.sessions) {
            published.push_back({session.accountHash, session.emailHint, session.data.plan});
        }
        std::lock_guard<std::mutex> lk(g_antigravitySessionsMutex);
        g_antigravityActiveSessions = std::move(published);
        g_antigravityFoundServer = round.foundAnyServer;
        g_antigravitySignedOut = round.anySignedOutServer && round.sessions.empty();
    }

    return round;
}
