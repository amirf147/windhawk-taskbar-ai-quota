// Loads the mod's test DLL (mod.cpp) into a stand-in for Explorer and turns it off as Windhawk does, at bad moments.
// Each scenario is a process of its own: one that crashes is Explorer crashing.
// Usage: host.exe WORK-FOLDER DLL [NAME-PART...]
#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

#include "../crash-guard.hpp"
#include "local-server.hpp"
#include "taskbar.hpp"

static int g_assertions = 0;
#define CHECK(condition) do { ++g_assertions; if (!(condition)) throw std::runtime_error( \
    std::string(__FILE_NAME__) + ":" + std::to_string(__LINE__) + ": " #condition); } while (false)

static double Now() {
    LARGE_INTEGER count, frequency;
    QueryPerformanceCounter(&count);
    QueryPerformanceFrequency(&frequency);
    return 1000.0 * double(count.QuadPart) / double(frequency.QuadPart);
}
static bool Within(DWORD ms, const std::function<bool()>& holds) {
    for (const double until = Now() + ms; !holds(); Sleep(5)) {
        if (Now() > until) return holds();
    }
    return true;
}

static std::filesystem::path g_work;
static std::wstring g_dll;

// ---- The mod in Explorer, as Windhawk 1.7.3's engine loads and unloads it (mods_manager.cpp, mod.cpp)
struct Mod {
    std::wstring path;
    HMODULE module = nullptr;
    TestApi* api = nullptr;

    explicit Mod(const std::wstring& file = g_dll) : path(file) {
        module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module) throw std::runtime_error("The mod's DLL didn't load: " + std::to_string(GetLastError()));
        api = reinterpret_cast<TestApi* (*)()>(reinterpret_cast<void*>(GetProcAddress(module, "GetTestApi")))();
        api->engine(true);
    }
    void Start(INTERNET_PORT port, bool plain, PCWSTR host = nullptr, PCWSTR only = nullptr, const TestSettings* seed = nullptr) {
        api->prepare((g_work / L"storage").c_str(), only, seed);
        api->serve(port, plain, host);
        CHECK(api->init());
        api->afterInit();
    }
    // Wh_ModUninit; returns what it took, in ms.
    double Stop() const {
        const double begin = Now();
        api->uninit();
        return Now() - begin;
    }
    // The same where nothing should hold it up: one that took long says what the mod did.
    double StopSoon() const {
        const double took = Stop();
        if (took > 500) {
            printf("OBSERVE an unload took %.0f ms, ended at %llu ms; the longest call %.0f ms, the longest close %.0f ms\n", took,
                   GetTickCount64() % 10000000, api->http().longestMs, api->http().longestCloseMs);
            api->printLog();
        }
        return took;
    }
    // Every request ended on its own thread, and nothing was signalled that was closed.
    void CheckStopped() const {
        const HttpCounts http = api->http();
        CHECK(http.foreignCloses == 0 && http.busyCloses == 0 && http.strayCalls == 0 && http.open == 0);
        CHECK(http.callsInUnload <= 2);  // A thread's that was past its check: the polling's and a sign-in's
        CHECK(api->faults->closedSignals == 0 && api->faults->lateSignals == 0);
        CHECK(api->faults->foreignSocketCloses == 0 && api->listeners() == 0);
    }
    // The end of the engine's part, once no thread is in the mod's code. Whether the code is gone.
    bool Free() {
        api->engine(false);
        FreeLibrary(std::exchange(module, nullptr));
        return !Mapped();
    }
    bool Mapped() const { return GetModuleHandleW(path.c_str()) != nullptr; }
};

static INTERNET_PORT g_answers = 0;

// The tile is on the taskbar, and the mod at rest.
static void Settle(const Mod& mod, const Taskbar& taskbar) {
    CHECK(Within(20000, [&] { return mod.api->states() == 1 && taskbar.Tiles() == 1; }));
    CHECK(Within(20000, [&] { return mod.api->http().opened > 0; }));
    Within(3000, [&] { return mod.api->http().callers == 0; });
    Sleep(300);
}

// Turned off for good: no tile, no code, and a taskbar that goes on.
static void CheckGone(Mod& mod, const Taskbar& taskbar) {
    CHECK(mod.api->references() == 0);
    mod.CheckStopped();
    CHECK(mod.api->states() == -1);
    CHECK(taskbar.Tiles() == 0);
    CHECK(mod.Free());
    taskbar.Use();
}

// ---- Requests under way
static void StopDuringRequest(INTERNET_PORT port, bool plain, PCWSTR host, PCWSTR only = nullptr) {
    Taskbar taskbar;
    Mod mod;
    mod.Start(port, plain, host, only);
    CHECK(Within(20000, [&] { return mod.api->http().callers > 0; }));
    Sleep(700);
    const bool during = mod.api->http().callers > 0;
    std::atomic<bool> end{false};
    double slowest = 0;
    std::thread user([&] {
        for (; !end; Sleep(10)) {
            const double asked = Now();
            taskbar.Do([] {});
            slowest = std::max(slowest, Now() - asked);
        }
    });
    const double took = mod.Stop();
    end = true;
    user.join();
    printf("OBSERVE unload took %.0f ms%s; the longest call %.0f ms, the longest close %.0f ms; the taskbar answered within %.0f ms\n", took,
           during ? ", begun during a call" : "", mod.api->http().longestMs, mod.api->http().longestCloseMs, slowest);
    CheckGone(mod, taskbar);
}

static void StopAtRandomMoments(int count) {
    Taskbar taskbar;
    std::mt19937 random(20261224);
    std::vector<double> took;
    int during = 0;
    for (int i = 0; i < count; i++) {
        Mod mod;
        mod.Start(g_answers, true);
        taskbar.Every(15, [&] { mod.api->refresh(); });
        CHECK(Within(20000, [&] { return mod.api->http().opened > 0; }));
        if (i % 3 == 0) taskbar.Do([&] { mod.api->signIn(L"copilot"); });
        Sleep(random() % 250);
        during += mod.api->http().callers > 0;
        took.push_back(mod.StopSoon());
        taskbar.Every(0);
        mod.CheckStopped();
        CHECK(taskbar.Tiles() == 0 && mod.Free());
    }
    taskbar.Use();
    std::sort(took.begin(), took.end());
    printf("OBSERVE %d unloads: %.0f ms (median), %.0f ms (longest); %d begun during a call\n", count, took[count / 2], took.back(), during);
    CHECK(during > 0);
}

// ---- Sign-ins

// Gives a device code, then never answers whether it was entered.
static INTERNET_PORT ServeDeviceCode() {
    INTERNET_PORT port = 0;
    const SOCKET listener = Listen(port);
    std::thread([=] {
        for (;;) {
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            std::thread([=] {
                char request[8192]{};
                if (recv(client, request, sizeof(request) - 1, 0) <= 0) return;
                if (strstr(request, "/login/device/code")) {
                    const std::string body = R"({"device_code":"made-up","user_code":"TEST-0000","expires_in":900,"interval":5})";
                    const std::string reply = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                    send(client, reply.data(), int(reply.size()), 0);
                    closesocket(client);
                }
            }).detach();
        }
    }).detach();
    return port;
}

static void StopDuringCodeRequest() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    mod.api->serve(Serve(Server::Silent), false, nullptr);
    taskbar.Do([&] { mod.api->signIn(L"copilot"); });
    CHECK(Within(5000, [&] { return mod.api->http().callers == 1 && mod.api->signingIn(); }));
    Sleep(500);
    // Polling joins in: unload waits for both at once, not for one after the other.
    taskbar.Do([&] { mod.api->refresh(); });
    CHECK(Within(5000, [&] { return mod.api->http().callers == 2; }));
    printf("OBSERVE unload took %.0f ms, with a sign-in and polling both waiting\n", mod.Stop());
    CheckGone(mod, taskbar);
}

static void StopDuringCodeExchange() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    taskbar.Do([&] { mod.api->signIn(L"anthropic"); });
    CHECK(Within(5000, [&] { return mod.api->signInWindow() != nullptr; }));
    char request[1024];
    const int port = mod.api->callback(request, sizeof(request));
    CHECK(port);
    mod.api->serve(Serve(Server::Silent), true, nullptr);
    // The browser comes back with a code.
    SOCKET browser = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(u_short(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(browser, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    send(browser, request, int(strlen(request)), 0);
    CHECK(Within(5000, [&] { return mod.api->http().callers == 1; }));
    closesocket(browser);
    Sleep(500);
    printf("OBSERVE unload took %.0f ms\n", mod.Stop());
    CheckGone(mod, taskbar);
}

static void StopWithSignInWindow() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    taskbar.Do([&] { mod.api->signIn(L"anthropic"); });
    CHECK(Within(5000, [&] { return mod.api->signInWindow() != nullptr; }));
    Sleep(300);
    const double took = mod.Stop();
    printf("OBSERVE unload took %.0f ms\n", took);
    CheckGone(mod, taskbar);
}

static void CancelSignIn() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    mod.api->serve(ServeDeviceCode(), true, nullptr);
    taskbar.Do([&] { mod.api->signIn(L"copilot"); });
    CHECK(Within(5000, [&] { return mod.api->signInWindow() != nullptr; }));
    CHECK(Within(10000, [&] { return mod.api->http().callers == 1; }));
    Sleep(500);
    const double begin = Now();
    PostMessageW(mod.api->signInWindow(), WM_CLOSE, 0, 0);
    CHECK(Within(60000, [&] { return !mod.api->signingIn(); }));
    printf("OBSERVE the cancelled sign-in ended after %.0f ms\n", Now() - begin);
    // The mod goes on: another round, and another sign-in, refused until the last one's thread is gone.
    mod.api->serve(g_answers, true, nullptr);
    const int opened = mod.api->http().opened;
    taskbar.Do([&] { mod.api->refresh(); });
    CHECK(Within(10000, [&] { return mod.api->http().opened > opened; }));
    CHECK(Within(5000, [&] {
        taskbar.Do([&] { mod.api->signIn(L"anthropic"); });
        return mod.api->signInWindow() != nullptr;
    }));
    printf("OBSERVE unload took %.0f ms\n", mod.Stop());
    CheckGone(mod, taskbar);
}

// ---- The taskbar's cleanup
static void StopNormally(bool flyout) {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    taskbar.Use();  // Rebuilds it
    Settle(mod, taskbar);
    if (flyout) {
        // Once the rebuild is over. Its card brings callbacks of its own.
        const unsigned before = mod.api->references();
        CHECK(Within(15000, [&] {
            taskbar.Do([&] { mod.api->showFlyout(); });
            Sleep(300);
            return mod.api->references() > before;
        }));
    }
    printf("OBSERVE WinRT held %u of the mod's callbacks and objects before\n", mod.api->references());
    printf("OBSERVE unload took %.0f ms\n", mod.Stop());
    CheckGone(mod, taskbar);
    taskbar.Close();
}

static void CleanupFallsBack() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    mod.api->faults->hooksFail = INT_MAX;
    printf("OBSERVE unload took %.0f ms\n", mod.Stop());
    CheckGone(mod, taskbar);
}

static void CleanupFailsAtFirst() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    mod.api->faults->hooksFail = mod.api->faults->cleanupsLost = INT_MAX;
    std::thread recovery([&] {
        Sleep(700);
        mod.api->faults->hooksFail = mod.api->faults->cleanupsLost = 0;
    });
    const double took = mod.Stop();
    recovery.join();
    printf("OBSERVE unload took %.0f ms, with cleanup failing for the first 700\n", took);
    CheckGone(mod, taskbar);
}

static void CleanupNeverSucceeds() {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    mod.api->faults->hooksFail = mod.api->faults->cleanupsLost = INT_MAX;
    const double took = mod.Stop();
    TestApi* const old = mod.api;
    const bool gone = mod.Free();
    printf("OBSERVE unload took %.0f ms; the code %s\n", took, gone ? "is gone" : "stays");
    fflush(stdout);
    // The old tile is still there, and what Explorer does to its taskbar all day still reaches it.
    taskbar.Use();
    CHECK(!gone && taskbar.Tiles() == 1 && old->faults->lateCalls == 0);

    // Turned on again: Windhawk loads the same file, and the mod refuses.
    {
        Mod again;
        CHECK(again.api == old);
        CHECK(!again.api->init());
        CHECK(!again.Free());
    }
    taskbar.Use();
    CHECK(taskbar.Tiles() == 1 && old->faults->lateCalls == 0);

    // Updated, or compiled again: another file, whose tile takes the old one's place.
    const std::wstring update = (g_work / L"update.dll").wstring();
    CHECK(CopyFileW(g_dll.c_str(), update.c_str(), FALSE));
    Mod updated(update);
    CHECK(updated.api != old);
    updated.Start(g_answers, true);
    Settle(updated, taskbar);
    taskbar.Use();
    Settle(updated, taskbar);
    updated.Stop();
    CheckGone(updated, taskbar);
    CHECK(old->faults->lateCalls == 0);
    // The taskbar's own end passes through the old code once more.
    taskbar.Close();
    CHECK(old->faults->lateCalls == 0);
}

static void TaskbarThreadEnded() {
    Taskbar taskbar, other;
    Mod mod;
    mod.Start(g_answers, true);
    CHECK(Within(20000, [&] { return mod.api->states() >= 1; }));
    Sleep(500);
    const int states = mod.api->states();
    taskbar.EndThread();
    printf("OBSERVE unload took %.0f ms, %d taskbars before\n", mod.Stop(), states);
    mod.CheckStopped();
    CHECK(mod.api->states() == -1 && mod.Free());
    other.Use();
}

// ---- A taskbar restart as the mod is turned off
static void RestartHeld(bool atFetchSignal) {
    Taskbar taskbar;
    Mod mod;
    mod.Start(g_answers, true);
    Settle(mod, taskbar);
    Faults& faults = *mod.api->faults;
    mod.api->pauseAt(atFetchSignal);
    faults.paused = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    faults.go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE begin = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread restart([&] {
        WaitForSingleObject(begin, INFINITE);
        mod.api->startTaskbar();
    });
    faults.pausedThread = GetThreadId(restart.native_handle());
    SetEvent(begin);
    CHECK(WaitForSingleObject(faults.paused, 10000) == WAIT_OBJECT_0);
    HANDLE stopped = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread unload([&] {
        mod.Stop();
        SetEvent(stopped);
    });
    const bool waited = WaitForSingleObject(stopped, 2000) == WAIT_TIMEOUT;
    SetEvent(faults.go);
    restart.join();
    CHECK(WaitForSingleObject(stopped, 30000) == WAIT_OBJECT_0);
    unload.join();
    printf("OBSERVE unload %s for the restart\n", waited ? "waited" : "didn't wait");
    CheckGone(mod, taskbar);
}

static void RestartsAtRandomMoments(int count) {
    Taskbar taskbar;
    std::mt19937 random(20261224);
    double longest = 0;
    for (int i = 0; i < count; i++) {
        Mod mod;
        mod.Start(g_answers, true);
        CHECK(Within(20000, [&] { return mod.api->http().opened > 0; }));
        // On the taskbar's own thread, which unload sends its cleanup to, and on a new one.
        taskbar.Every(1, [&] { mod.api->startTaskbar(); });
        std::atomic<bool> end{false};
        std::thread other([&] {
            while (!end) mod.api->startTaskbar();
        });
        Sleep(random() % 60);
        longest = std::max(longest, mod.StopSoon());
        end = true;
        other.join();
        taskbar.Every(0);
        mod.CheckStopped();
        CHECK(taskbar.Tiles() == 0 && mod.Free());
    }
    taskbar.Use();
    printf("OBSERVE %d unloads during restarts: %.0f ms (longest)\n", count, longest);
}

#include "displays.hpp"

struct Scenario {
    std::string name;
    std::function<void()> run;
    bool alone = false;
};
static std::vector<Scenario> Scenarios() {
    auto request = [](Server kind, bool plain) { return [=] { StopDuringRequest(Serve(kind), plain, nullptr); }; };
    return {
        {"requests: a server that never answers, during TLS", request(Server::Silent, false)},
        {"requests: a server that never answers a request", request(Server::Silent, true)},
        {"requests: a body that drips", request(Server::BodyDrip, true)},
        {"requests: headers that drip for 10 s", request(Server::HeadersDrip, true)},
        {"requests: an address nobody has", [] { StopDuringRequest(0, false, L"192.0.2.1"); }},
        {"requests: a local language server that never answers", [] { StopDuringRequest(Serve(Server::Silent), true, nullptr, L"antigravity"); }},
        {"requests: a local language server whose answer drips", [] { StopDuringRequest(Serve(Server::BodyDrip), true, nullptr, L"antigravity"); }},
        {"requests: two local Antigravity servers mid-round", [] { StopDuringRequest(Serve(Server::BodyDrip), true, nullptr, L"antigravity-multi"); }},
        {"requests: 60 moments of requests that are answered", [] { StopAtRandomMoments(60); }, true},
        {"sign-in: asking for a code", StopDuringCodeRequest},
        {"sign-in: exchanging a code", StopDuringCodeExchange},
        {"sign-in: its window open", StopWithSignInWindow},
        {"sign-in: cancelled during a request, the mod staying", CancelSignIn},
        {"taskbar: turned off", [] { StopNormally(false); }},
        {"taskbar: turned off with the details flyout open", [] { StopNormally(true); }},
        {"taskbar: cleanup by the fallback message", CleanupFallsBack},
        {"taskbar: cleanup fails at first", CleanupFailsAtFirst},
        {"taskbar: cleanup never succeeds", CleanupNeverSucceeds},
        {"taskbar: its thread ended", TaskbarThreadEnded},
        {"restart: held just before it signals the fetch thread", [] { RestartHeld(true); }},
        {"restart: held just before that, past its first check", [] { RestartHeld(false); }},
        {"restart: 60 random moments", [] { RestartsAtRandomMoments(60); }, true},
        {"displays: Primary and All", PrimaryAndAll},
        {"displays: choice 3 with 2 unplugged", ThirdBecomesSecond},
        {"displays: choice 2 with 2 unplugged", SecondGoes},
        {"displays: changed primary", PrimaryChanges},
        {"displays: disconnected and back", DisconnectAndReturn},
        {"displays: identical models", IdenticalModels},
        {"displays: mirrored", MirroredDisplays},
        {"displays: assigned monitor despite overlap and another failed target", AssignedMonitor},
        {"displays: side note survives a rebuild", RebuildingSideTaskbar},
        {"displays: late taskbar without an event", LateTaskbar},
        {"displays: failing query and recovery", FailingDiscovery},
        {"displays: superseded discovery and recovery", SupersededDiscovery},
        {"displays: settings change mid query", SettingsDuringDiscovery},
        {"displays: unload mid query", UnloadDuringDiscovery},
        {"displays: persistent placement retry", PersistentPlacementRetry},
        {"displays: removal failure on switch", FailedRemovalOnSwitch},
        {"displays: stored identity after a restart", StoredChoiceAfterRestart},
        {"displays: carry-over after reordering and unrelated saves", NumberOnlyChoice},
        {"displays: carry-over missing number and return", MissingNumber},
        {"displays: carry-over in a non-shell process", NoShellTaskbar},
        {"displays: carry-over and failed JSON save", FailedJsonSave},
        {"displays: carry-over and failed length sentinel save", FailedLengthSave},
    };
}

static std::wstring Wide(const std::string& text) {
    std::wstring wide(text.size(), L'\0');
    wide.resize(MultiByteToWideChar(CP_ACP, 0, text.data(), int(text.size()), wide.data(), int(wide.size())));
    return wide;
}

// One scenario, on this process's hidden desktop, with a registry of its own.
static int Child(const std::wstring& key, const std::string& name) {
    HKEY user = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &user, nullptr) ||
        RegOverridePredefKey(HKEY_CURRENT_USER, user)) {
        return 2;
    }
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock)) return 2;
    int result = 1;
    try {
        winrt::init_apartment();
        g_answers = Serve(Server::Answers);
        for (const Scenario& scenario : Scenarios()) {
            if (scenario.name != name) continue;
            scenario.run();
            result = 0;
        }
    } catch (const winrt::hresult_error& error) {
        printf("    WinRT: 0x%08lX\n", LONG(error.code()));
    } catch (const std::exception& error) {
        printf("    %s\n", error.what());
    }
    if (result || GetEnvironmentVariableW(L"UNLOAD_TEST_LOG", nullptr, 0)) {
        if (HMODULE mod = GetModuleHandleW(g_dll.c_str())) {
            reinterpret_cast<TestApi* (*)()>(reinterpret_cast<void*>(GetProcAddress(mod, "GetTestApi")))()->printLog();
        }
    }
    printf("CHECKS %d\n", g_assertions);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), result);  // XAML's own threads outlive its shutdown
    return result;
}

struct Result {
    std::string name;
    enum { Skipped, Passed, Failed, TimedOut, Crashed } status = Skipped;
    DWORD code = 0;
    std::string output;
};

int wmain(int argc, wchar_t** argv) {
    SuppressCrashDialogs();
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 6 && std::wstring_view(argv[1]) == L"--scenario") {
        g_work = argv[2];
        g_dll = argv[3];
        return Child(argv[4], winrt::to_string(argv[5]));
    }
    if (argc < 3) return 2;
    std::vector<std::string> wanted;
    for (int i = 3; i < argc; i++) wanted.push_back(winrt::to_string(argv[i]));
    std::vector<Result> results;
    std::vector<size_t> jobs, alone;
    for (const Scenario& scenario : Scenarios()) {
        if (!wanted.empty() && std::none_of(wanted.begin(), wanted.end(), [&](const std::string& part) {
                return scenario.name.find(part) != std::string::npos;
            })) {
            continue;
        }
        (scenario.alone ? alone : jobs).push_back(results.size());
        results.push_back({scenario.name});
    }

    const auto prefix = L"ModUnloadTest-" + std::to_wstring(GetCurrentProcessId()) + L"-";
    wchar_t self[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::mutex launch;
    bool stopped = false;
    auto run = [&](size_t index) {
        Result& result = results[index];
        try {
            if (!length || length >= MAX_PATH) throw std::runtime_error("Cannot locate the test host");
            const auto number = std::to_wstring(index);
            std::wstring id = prefix + number;
            const std::wstring key = L"Software\\" + id;
            const auto work = std::filesystem::path(argv[1]) / number;
            std::filesystem::create_directories(work / L"storage");
            std::wstring command = L"\"" + std::wstring(self) + L"\" --scenario \"" + work.wstring() + L"\" \"" + argv[2] + L"\" " +
                                   key + L" \"" + Wide(result.name) + L"\"";
            std::unique_ptr<std::remove_pointer_t<HDESK>, decltype(&CloseDesktop)> desktop(
                CreateDesktopW(id.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr), CloseDesktop);
            if (!desktop) throw std::system_error(GetLastError(), std::system_category(), "CreateDesktop");

            winrt::handle read, child;
            std::jthread reader;
            {
                // Only this child may inherit the writer. Close it before releasing the launch lock.
                std::lock_guard lock(launch);
                if (stopped) return;
                HANDLE input, output;
                if (!CreatePipe(&input, &output, nullptr, 0)) throw std::system_error(GetLastError(), std::system_category(), "CreatePipe");
                read.attach(input);
                winrt::handle write{output};
                if (!SetHandleInformation(write.get(), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
                    throw std::system_error(GetLastError(), std::system_category(), "SetHandleInformation");
                }
                // A reader startup failure must not leave a live child.
                reader = std::jthread([&] {
                    char buffer[4096];
                    DWORD size = 0;
                    while (ReadFile(read.get(), buffer, sizeof(buffer), &size, nullptr) && size) result.output.append(buffer, size);
                });
                STARTUPINFOW startup{sizeof(startup)};
                startup.lpDesktop = id.data();
                startup.dwFlags = STARTF_USESTDHANDLES;
                startup.hStdOutput = startup.hStdError = write.get();
                PROCESS_INFORMATION process{};
                if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
                    throw std::system_error(GetLastError(), std::system_category(), "CreateProcess");
                }
                child.attach(process.hProcess);
                CloseHandle(process.hThread);
            }

            const DWORD wait = WaitForSingleObject(child.get(), 240000);
            DWORD error = 0;
            if (wait == WAIT_OBJECT_0) {
                // Observe the exit and stop launches in one critical section, before joining the reader.
                std::lock_guard lock(launch);
                if (!GetExitCodeProcess(child.get(), &result.code)) error = GetLastError();
                else if (result.code > 2) {  // Child returns only 0, 1 or 2. CRT abort exits with 3.
                    stopped = true;
                    result.status = Result::Crashed;
                } else result.status = result.code ? Result::Failed : Result::Passed;
            } else {
                if (wait == WAIT_FAILED) error = GetLastError();
                TerminateProcess(child.get(), 3);
                WaitForSingleObject(child.get(), INFINITE);
                result.status = Result::TimedOut;
            }
            RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
            if (error) throw std::system_error(error, std::system_category(), "Waiting for scenario");
        } catch (const std::exception& error) {
            result.status = Result::Failed;
            result.output += std::string("    ") + error.what() + "\n";
        }
    };

    // Work back from the display cases. Only indices move; results stay in catalog order.
    auto worker = [&] {
        for (;;) {
            size_t index;
            {
                std::lock_guard lock(launch);
                if (stopped || jobs.empty()) return;
                index = jobs.back();
                jobs.pop_back();
            }
            run(index);
        }
    };
    {
        const size_t slots = std::min<size_t>(6, jobs.size());
        std::vector<std::jthread> workers;
        try {
            for (size_t i = 1; i < slots; ++i) workers.emplace_back(worker);
        } catch (const std::exception& error) {
            fprintf(stderr, "Running with fewer workers: %s\n", error.what());
        }
        worker();
    }  // Join all workers before either timing scenario.
    for (size_t index : alone) {
        if (stopped) break;
        run(index);
    }

    int passed = 0, failed = 0, checks = 0;
    for (Result& result : results) {
        if (result.status == Result::Skipped) continue;
        auto& output = result.output;
        if (const size_t at = output.rfind("CHECKS "); at != output.npos) {
            checks += atoi(output.c_str() + at + 7);
            output.resize(at);
        }
        const char* name = result.name.c_str();
        result.status == Result::Passed ? passed++ : failed++;
        if (result.status == Result::Passed) printf("PASS %s\n", name);
        else if (result.status == Result::TimedOut) printf("FAIL %s: it never ended\n", name);
        else if (result.status == Result::Crashed) printf("FAIL %s: crashed (0x%08lX)\n", name, result.code);
        else printf("FAIL %s\n", name);
        printf("%s", output.c_str());
        if (!output.empty() && output.back() != '\n') printf("\n");
    }
    printf("RESULT %d passed, %d failed; %d assertions\n", passed, failed, checks);
    return failed ? 1 : 0;
}
