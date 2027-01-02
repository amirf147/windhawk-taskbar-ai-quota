// The mod's whole generated file as a DLL that host.cpp loads and unloads as Windhawk does: on an in-memory
// Windhawk, with its requests, events, hooks and sockets watched and made to fail on demand. What could reach
// the user is cut off: no real host, sign-in, registry key, storage, browser or notification.
#include <winsock2.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <unknwn.h>
#include <winhttp.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/base.h>

#include <windhawk_utils.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "api.hpp"

static Faults g_faults;
static std::mutex g_testMutex;

// ---- Windhawk
static std::map<std::wstring, int> g_testInts;
static std::map<std::wstring, std::wstring> g_testStrings;
static std::vector<std::wstring> g_testLog;
static std::wstring g_testStorage;
static std::atomic<bool> g_testEngineGone{false};
static void (*g_testStartTaskbar)(void*) = nullptr;

// Its object behind every call is freed after the unload: a call then reads freed memory in Explorer.
static void EngineCall() {
    if (g_testEngineGone) g_faults.lateCalls++;
}
static void* __fastcall FakeGetTaskbarHost(FakeTaskBand* band, void** shared) {
    shared[0] = band->host;
    shared[1] = nullptr;
    return shared;
}
static const BYTE kFakeFrameHeight[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x83, 0xC1, kElementOffset};

extern "C" {
BOOL InternalWh_IsLogEnabled(void*) {
    EngineCall();
    return TRUE;
}
void InternalWh_Log(void*, PCWSTR format, va_list args) {
    EngineCall();
    wchar_t line[1024] = L"";
    const int time = swprintf(line, std::size(line), L"%7llu ms, thread %5lu: ", GetTickCount64() % 10000000, GetCurrentThreadId());
    _vsnwprintf(line + time, std::size(line) - 1 - time, format, args);
    std::lock_guard<std::mutex> lock(g_testMutex);
    g_testLog.push_back(line);
}
int InternalWh_GetIntValue(void*, PCWSTR name, int fallback) {
    EngineCall();
    std::lock_guard<std::mutex> lock(g_testMutex);
    auto at = g_testInts.find(name);
    return at == g_testInts.end() ? fallback : at->second;
}
BOOL InternalWh_SetIntValue(void*, PCWSTR name, int value) {
    EngineCall();
    std::lock_guard<std::mutex> lock(g_testMutex);
    if (wcscmp(name, L"settings_v1_len") == 0 && g_faults.failLength.exchange(false)) return FALSE;
    g_testInts[name] = value;
    return TRUE;
}
size_t InternalWh_GetStringValue(void*, PCWSTR name, PWSTR buffer, size_t size) {
    EngineCall();
    std::lock_guard<std::mutex> lock(g_testMutex);
    auto at = g_testStrings.find(name);
    if (at == g_testStrings.end() || at->second.size() >= size) {
        if (size) buffer[0] = L'\0';
        return 0;
    }
    wcscpy(buffer, at->second.c_str());
    return at->second.size();
}
BOOL InternalWh_SetStringValue(void*, PCWSTR name, PCWSTR value) {
    EngineCall();
    std::lock_guard<std::mutex> lock(g_testMutex);
    if (wcscmp(name, L"settings_v1") == 0) {
        if (g_faults.failJson.exchange(false)) return FALSE;
        ++g_faults.settingsWrites;
    }
    g_testStrings[name] = value;
    return TRUE;
}
size_t InternalWh_GetBinaryValue(void*, PCWSTR, void*, size_t) { return 0; }
BOOL InternalWh_SetBinaryValue(void*, PCWSTR, const void*, size_t) { return TRUE; }
BOOL InternalWh_DeleteValue(void*, PCWSTR name) {
    EngineCall();
    std::lock_guard<std::mutex> lock(g_testMutex);
    g_testInts.erase(name);
    g_testStrings.erase(name);
    return TRUE;
}
size_t InternalWh_GetModStoragePath(void*, PWSTR buffer, size_t size) {
    EngineCall();
    if (g_testStorage.empty() || g_testStorage.size() >= size) return 0;
    wcscpy(buffer, g_testStorage.c_str());
    return g_testStorage.size();
}
int InternalWh_GetIntSetting(void*, PCWSTR, va_list) { return 0; }
PCWSTR InternalWh_GetStringSetting(void*, PCWSTR, va_list) { return L""; }
void InternalWh_FreeStringSetting(void*, PCWSTR) {}
BOOL InternalWh_HookSymbols(void*, HMODULE, const WH_SYMBOL_HOOK* hooks, size_t count, const WH_HOOK_SYMBOLS_OPTIONS*) {
    for (size_t i = 0; i < count; i++) {
        const std::wstring_view name(hooks[i].symbols[0].string, hooks[i].symbols[0].length);
        auto give = [&](const void* address) { *hooks[i].pOriginalFunction = const_cast<void*>(address); };
        if (name.find(L"`vftable'") != name.npos) give(reinterpret_cast<void*>(kFakeVftable));
        else if (name.find(L"::GetTaskbarHost(") != name.npos) give(reinterpret_cast<void*>(&FakeGetTaskbarHost));
        else if (name.find(L"FrameHeight") != name.npos) give(kFakeFrameHeight);
        else if (name.find(L"StartTaskbar") != name.npos) {
            give(reinterpret_cast<void*>(+[](void*) {}));
            g_testStartTaskbar = reinterpret_cast<void (*)(void*)>(hooks[i].hookFunction);
        }
    }
    return TRUE;
}
}

// ---- What the mod calls of Windows, watched or cut off
#include "watch-http.hpp"
#include "display-windows.hpp"

// The events it made that are open, and those it closed.
static std::set<HANDLE> g_testEvents, g_testClosedEvents;
static std::atomic<HANDLE> g_testPauseEvent{nullptr}, g_testFetchEvent{nullptr};
static HANDLE TestCreateEvent(LPSECURITY_ATTRIBUTES security, BOOL manual, BOOL set, PCWSTR name) {
    HANDLE event = CreateEventW(security, manual, set, name);
    std::lock_guard<std::mutex> lock(g_testMutex);
    g_testEvents.insert(event);
    g_testClosedEvents.erase(event);
    return event;
}
static BOOL TestCloseHandle(HANDLE handle) {
    {
        std::lock_guard<std::mutex> lock(g_testMutex);
        if (g_testEvents.erase(handle)) g_testClosedEvents.insert(handle);
    }
    return CloseHandle(handle);
}
static BOOL TestSetEvent(HANDLE event) {
    if (event == g_testFetchEvent && GetCurrentThreadId() == g_faults.pausedThread) g_faults.lateSignals += *g_http.unloading;
    if (event == g_testPauseEvent && GetCurrentThreadId() == g_faults.pausedThread) {
        SetEvent(g_faults.paused);
        WaitForSingleObject(g_faults.go, 60000);
    }
    {
        std::lock_guard<std::mutex> lock(g_testMutex);
        if (g_testClosedEvents.contains(event)) {
            g_faults.closedSignals++;
            return FALSE;
        }
    }
    return SetEvent(event);
}
static bool Fails(std::atomic<int>& left) {
    for (int n = left; n > 0;) {
        if (left.compare_exchange_weak(n, n - 1)) return true;
    }
    return false;
}
static HHOOK TestSetWindowsHookEx(int id, HOOKPROC proc, HINSTANCE module, DWORD thread) {
    const bool refused = thread && thread == g_faults.unreachable;
    if (refused && g_displayTick) ++g_faults.refusedWorkerHooks;
    if (refused || Fails(g_faults.hooksFail)) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return SetWindowsHookExW(id, proc, module, thread);
}
static bool LoseCleanup(HWND window, UINT message) {
    static const UINT cleanup = RegisterWindowMessageW(L"Windhawk_CleanupQuotaUi_" WH_MOD_ID);
    if (message != cleanup) return false;
    if (g_faults.unreachable && GetWindowThreadProcessId(window, nullptr) == g_faults.unreachable) {
        ++g_faults.refusedCleanups;
        return true;
    }
    return Fails(g_faults.cleanupsLost);
}
static LRESULT TestSendMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (LoseCleanup(window, message)) return 0;
    return SendMessageW(window, message, wParam, lParam);
}
static LRESULT TestSendMessageTimeout(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT flags, UINT timeout,
                                      PDWORD_PTR result) {
    if (LoseCleanup(window, message)) return 0;
    return SendMessageTimeoutW(window, message, wParam, lParam, flags, timeout, result);
}
static std::map<SOCKET, DWORD> g_testListeners;
static SOCKET TestSocket(int family, int type, int protocol) {
    SOCKET opened = (socket)(family, type, protocol);
    std::lock_guard<std::mutex> lock(g_testMutex);
    g_testListeners[opened] = GetCurrentThreadId();
    return opened;
}
static int TestCloseSocket(SOCKET closing) {
    {
        std::lock_guard<std::mutex> lock(g_testMutex);
        if (auto opener = g_testListeners.find(closing); opener != g_testListeners.end()) {
            g_faults.foreignSocketCloses += opener->second != GetCurrentThreadId();
            g_testListeners.erase(opener);
        }
    }
    return (closesocket)(closing);
}
// Every one of the user's folders is an empty one here.
static HRESULT TestKnownFolder(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR* path) {
    const std::wstring folder = g_testStorage + L"\\elsewhere";
    *path = static_cast<PWSTR>(CoTaskMemAlloc((folder.size() + 1) * sizeof(wchar_t)));
    wcscpy(*path, folder.c_str());
    return S_OK;
}
#define CreateEventW TestCreateEvent
#define CloseHandle TestCloseHandle
#define SetEvent TestSetEvent
#define SetWindowsHookExW TestSetWindowsHookEx
#define SendMessageW TestSendMessage
#define SendMessageTimeoutW TestSendMessageTimeout
#define socket(family, type, protocol) TestSocket(family, type, protocol)
#define closesocket(closing) TestCloseSocket(closing)
#define SHGetKnownFolderPath TestKnownFolder
#define CreateToolhelp32Snapshot(...) INVALID_HANDLE_VALUE
#define ShellExecuteExW(...) TRUE
#define Shell_NotifyIconW(...) TRUE

#include MOD_SOURCE

// ---- The interface
// A sign-in's window, as its own procedure finds it.
static LoginDialogState* SignInState() {
    HWND window = g_loginWnd;
    return window ? reinterpret_cast<LoginDialogState*>(GetWindowLongPtrW(window, GWLP_USERDATA)) : nullptr;
}

// Exercise the settings window's actual save path, including on number-only builds tested with --source.
template <typename Edits = SettingsEdits>
static int TestShowOn(int value) {
    SettingsProductionStore store;
    Edits edits{store};
    edits.Reload();
    if constexpr (requires { edits.ChooseDisplay(value, edits.baseline.status.displays); }) {
        return edits.ChooseDisplay(value, edits.baseline.status.displays);
    } else {
        return edits.Commit(0, SettingsField::ShowOn, value);
    }
}

static TestApi g_testApi{
    .prepare = [](PCWSTR storage, PCWSTR only, const TestSettings* seed) {
        g_testStorage = storage;
        g_http.unloading = &g_unloading;
        if (seed) {
            g_testStrings[L"settings_v1"] = seed->json;
            g_testInts[L"settings_v1_len"] = seed->length;
            return;
        }
        Settings settings;
        const bool multiAntigravity = only && wcscmp(only, L"antigravity-multi") == 0;
        if (multiAntigravity) {
            AccountConfig first{L"antigravity", L"G1"};
            first.historyId = 0x101;
            first.boundAccountHash = std::wstring(64, L'a');
            first.boundAccountHint = L"a***a@example.com";
            AccountConfig second{L"antigravity", L"G2"};
            second.historyId = 0x102;
            second.boundAccountHash = std::wstring(64, L'b');
            second.boundAccountHint = L"b***b@example.com";
            settings.accounts.push_back(std::move(first));
            settings.accounts.push_back(std::move(second));
            WriteAntigravityBindings(settings);
        } else {
            for (PCWSTR provider : {L"anthropic", L"openai", L"copilot", L"opencode", L"antigravity"}) {
                if (only && wcscmp(provider, only) != 0) continue;
                settings.accounts.push_back({provider, L"Test"});
                if (settings.accounts.back().provider == L"antigravity") continue;
                StoredToken token;
                token.accessToken = L"made-up";
                // One account has to renew its sign-in first.
                if (settings.accounts.back().provider == L"openai") {
                    token.refreshToken = L"made-up";
                    token.expiresMs = 1;
                }
                SaveStoredToken(AccountIdentityHash(settings.accounts.back()), token);
            }
        }
        const std::wstring json = SerializeSettings(settings);
        Wh_SetStringValue(kSettingsStorageKey, json.c_str());
        Wh_SetIntValue(kSettingsLengthStorageKey, int(json.size()));
        // Its local server(s) are known already: the user's processes aren't searched for them.
        g_antigravityCachedServers.clear();
        if (multiAntigravity) {
            g_antigravityCachedServers.push_back(
                {.pid = 0, .port = 1, .secure = false, .csrfToken = L"made-up",
                 .appDataDir = L"antigravity-a", .tier = AntigravityServerTier::DesktopLanguageServer});
            g_antigravityCachedServers.push_back(
                {.pid = 0, .port = 2, .secure = false, .csrfToken = L"made-up",
                 .appDataDir = L"antigravity-b", .tier = AntigravityServerTier::DesktopLanguageServer});
        } else {
            g_antigravityCachedServers.push_back(
                {.pid = 0, .port = 1, .secure = false, .csrfToken = L"made-up",
                 .appDataDir = L"antigravity", .tier = AntigravityServerTier::DesktopLanguageServer});
        }
    },
    .init = [] { return Wh_ModInit(); },
    .afterInit = [] { Wh_ModAfterInit(); },
    .uninit = [] { Wh_ModUninit(); },
    .engine = [](bool there) { g_testEngineGone = !there; },
    .startTaskbar = [] { g_testStartTaskbar(nullptr); },
    .displays = [](const std::vector<FakeDisplay>& displays) {
        std::lock_guard lock(g_testMutex);
        g_testDisplays = displays;
    },
    .showOn = TestShowOn<>,
    .toggleHover = [] {
        SettingsProductionStore store;
        SettingsEdits edits{store};
        edits.Reload();
        return edits.Commit(0, SettingsField::ShowDetailsOnHover, !edits.baseline.settings.showDetailsOnHover);
    },
    .side = [](HWND bar) { SetSideTaskbar(bar, true, false); },
    .sideNote = [] {
        const auto notes = SettingsProductionStore().Load().status.sideTaskbars;
        return notes.empty() ? 0 : notes.front().display;
    },
    .stored = [] {
        std::lock_guard lock(g_testMutex);
        return TestSettings{g_testStrings.at(L"settings_v1"), g_testInts.at(L"settings_v1_len")};
    },
    .unloading = [] { return g_unloading.load(); },
    .pauseAt =
        [](bool fetchThread) {
            g_testFetchEvent = g_refreshEvent;
            g_testPauseEvent = fetchThread ? g_refreshEvent : g_injectEvent;
        },
    .serve =
        [](INTERNET_PORT port, bool plain, PCWSTR host) {
            g_http.localPort = port;
            g_http.plain = plain;
            g_http.host = host;
        },
    .http =
        [] {
            std::lock_guard<std::mutex> lock(g_http.mutex);
            HttpCounts counts{g_http.opened, int(g_http.open.size()), g_http.foreignCloses, g_http.busyCloses,
                              g_http.strayCalls, g_http.callsInUnload, 0, g_http.longestMs, g_http.longestCloseMs};
            std::set<DWORD> callers;
            for (const auto& [handle, watched] : g_http.open) {
                if (watched.calls > 0) callers.insert(watched.opener);
            }
            counts.callers = int(callers.size());
            return counts;
        },
    .refresh = [] { QueueRefresh(0); },
    .showFlyout =
        [] {
            for (QuotaUiInstance* state : CurrentThreadUiInstances()) ShowAccountFlyout(*state, 0);
        },
    .listeners =
        [] {
            std::lock_guard<std::mutex> lock(g_testMutex);
            return int(g_testListeners.size());
        },
    .states =
        [] {
            std::lock_guard<std::mutex> lock(g_uiInstancesMutex);
            return g_uiInstances ? int(g_uiInstances->size()) : -1;
        },
    .references = [] { return unsigned(uint32_t(winrt::get_module_lock())); },
    .printLog =
        [] {
            std::lock_guard<std::mutex> lock(g_testMutex);
            for (const std::wstring& line : g_testLog) printf("    LOG %ls\n", line.c_str());
        },
    .faults = &g_faults,
    .signIn = [](PCWSTR provider) { StartLoginByIdentity(AccountIdentityHash({provider, L"Test"})); },
    .signInWindow = [] { return g_loginWnd.load(); },
    .signingIn = [] { return g_loginInProgress.load(); },
    .callback =
        [](char* request, int size) {
            LoginDialogState* state = SignInState();
            sockaddr_in address{};
            int length = sizeof(address);
            if (!state || getsockname(state->listener, reinterpret_cast<sockaddr*>(&address), &length)) return 0;
            snprintf(request, size, "GET %s?code=made-up&state=%s HTTP/1.1\r\nHost: localhost\r\n\r\n",
                     state->callbackRoute.c_str(), state->expectedState.c_str());
            return int(ntohs(address.sin_port));
        },
};

extern "C" __declspec(dllexport) TestApi* GetTestApi() { return &g_testApi; }
