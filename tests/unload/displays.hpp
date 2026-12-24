// Show on, as seen in the XAML trays of the stand-in Explorer. A, B and C are identical monitors
// on different connectors. "BC" means that B and C mirror one display, with one taskbar.
#pragma once

#include <winrt/Windows.Data.Json.h>

#include <map>
#include <memory>

struct Displays {
    static constexpr UINT_PTR kFirstMonitor = 0x7E570001;
    Mod mod;
    bool running = false;
    std::vector<std::string> order;  // Enumeration order, not necessarily primary first
    std::string primary;
    std::map<std::string, std::unique_ptr<Taskbar>> bars;
    winrt::handle advance{CreateEventW(nullptr, FALSE, FALSE, nullptr)}, rested{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    winrt::handle paused{CreateEventW(nullptr, FALSE, FALSE, nullptr)}, go{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    DWORD elapsed = 0;

    explicit Displays(std::vector<std::string> monitors = {"A", "B", "C"}, bool shell = true)
        : order(std::move(monitors)), primary(order.front()) {
        if (shell) {
            // DesktopWindowXamlSource::Close can crash on another thread once the first XAML
            // thread ends. Keep that first thread independent of the taskbars until process exit.
            static Taskbar xaml(L"TestXaml");
            for (const auto& name : order) Open(name);
        }
    }
    ~Displays() {
        // Also on an assertion failure, release the worker and tear XAML down on its own threads.
        if (running) {
            SetEvent(go.get());
            Fault().unreachable = 0;
            mod.Stop();
        }
        for (auto& [name, bar] : bars) bar->Close();
    }

    // ---- Taskbars and the configuration Windows reports
    static std::wstring Path(char monitor) {
        return L"\\\\?\\DISPLAY#TST0001#5&1a2b3c4d&0&UID" + std::to_wstring(4000 + monitor) + L"#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    }
    void Tell() const {
        std::vector<FakeDisplay> displays;
        for (const auto& name : order) {
            const size_t n = displays.size() + 1;
            FakeDisplay display{reinterpret_cast<HMONITOR>(kFirstMonitor + n - 1), L"\\\\.\\DISPLAY" + std::to_wstring(n), name == primary, {}};
            for (char monitor : name) display.paths.push_back(Path(monitor));
            if (auto it = bars.find(name); it != bars.end()) display.taskbar = it->second->Window();
            displays.push_back(std::move(display));
        }
        mod.api->displays(displays);
    }
    // No notification: Explorer can create a taskbar long after the display change.
    void Open(const std::string& name) {
        auto& bar = bars[name];
        bar = std::make_unique<Taskbar>(name == primary ? L"Shell_TrayWnd" : L"Shell_SecondaryTrayWnd");
        CHECK(Within(15000, [&] { return bar->LaidOut(); }));
        if (running) Tell();
    }
    void Close(const std::string& name) {
        bars.at(name)->Close();
        bars.erase(name);
        Tell();
    }
    void Changed() const {
        // Deliver to the taskbars before granting time. The worker's hidden window can be blocked
        // in QueryDisplayConfig, so its own copy waits in the queue.
        for (const auto& [name, bar] : bars) SendMessageW(bar->Window(), WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080));
        HWND topology = FindWindowW(L"AiQuotaTopology_unload-test", nullptr);
        DWORD pid = 0;
        CHECK(topology && GetWindowThreadProcessId(topology, &pid) && pid == GetCurrentProcessId());
        CHECK(PostMessageW(topology, WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080)));
    }
    void Change(std::vector<std::string> next, std::string nextPrimary = {}) {
        if (nextPrimary.empty()) nextPrimary = std::find(next.begin(), next.end(), primary) != next.end() ? primary : next.front();
        // Explorer's main window moves with the primary role. Keep surviving secondary windows.
        auto gone = std::move(bars);
        bars.clear();
        bars[nextPrimary] = std::move(gone.at(primary));
        gone.erase(primary);
        for (const auto& name : next) {
            if (name != nextPrimary && gone.contains(name)) bars.insert(gone.extract(name));
        }
        order = std::move(next);
        primary = std::move(nextPrimary);
        for (auto& [name, bar] : gone) bar->Close();
        for (const auto& name : order) {
            if (!bars.contains(name)) Open(name);
        }
        if (running) {
            Tell();
            Changed();
        }
    }

    // ---- Worker and DLL lifetime
    Faults& Fault() const { return *mod.api->faults; }
    void Grant(DWORD ms) {
        Fault().advanceMs = ms;
        CHECK(SetEvent(advance.get()));
        elapsed += ms;
    }
    void Rest() const { CHECK(WaitForSingleObject(rested.get(), 15000) == WAIT_OBJECT_0); }
    void Start(const TestSettings& seed = {}) {
        if (!mod.module) mod = Mod{};
        Fault().advance = advance.get();
        Fault().rested = rested.get();
        Fault().paused = paused.get();
        Fault().go = go.get();
        elapsed = 0;
        Tell();
        mod.Start(0, false, nullptr, nullptr, &seed);
        running = true;
        Grant(0);
        Rest();
    }
    void Stop() {
        if (running) mod.Stop();
        running = false;
        CHECK(!Fault().queryTimedOut && mod.api->http().opened == 0);
        CHECK(On().empty());
        mod.CheckStopped();
        CHECK(mod.api->references() == 0 && mod.api->states() == -1);
        CHECK(mod.Free());
    }
    void Block(const std::string& name) const {
        Fault().unreachable = GetWindowThreadProcessId(bars.at(name)->Window(), nullptr);
        CHECK(Fault().unreachable != 0);
    }
    void HoldDiscovery() const {
        CHECK(Fault().workerQueries > 0);
        Fault().holdQuery = true;
        mod.api->startTaskbar();
        CHECK(WaitForSingleObject(paused.get(), 15000) == WAIT_OBJECT_0);
    }

    // ---- The trays and the settings window
    std::string On() const {
        std::string on;
        for (const auto& [name, bar] : bars) {
            for (int n = bar->Tiles(); n > 0; --n) on += (on.empty() ? "" : " ") + name;
        }
        return on;
    }
    void Expect(const std::string& wanted, DWORD afterMs = 0) {
        Grant(afterMs);
        Rest();
        const std::string on = On();
        if (on != wanted) printf("    At %lu ms expected bars on '%s', got '%s'\n", elapsed, wanted.c_str(), on.c_str());
        CHECK(on == wanted);
    }
    void Choose(int number, const std::string& wanted) {
        CHECK(mod.api->showOn(number) == 0);
        Expect(wanted);
    }
    // Inspect the actual JSON independently of the reader, including what a downgrade would see.
    void Saved(int number, char monitor = 0) const {
        const auto root = winrt::Windows::Data::Json::JsonObject::Parse(mod.api->stored().json);
        CHECK(root.GetNamedNumber(L"version") == 1);
        CHECK(root.GetNamedString(L"monitorMode") == (number > 0 ? L"specific" : number < 0 ? L"all" : L"primary"));
        if (number > 0) CHECK(root.GetNamedNumber(L"monitorNumber") == number);
        CHECK(root.HasKey(L"monitorPath") == bool(monitor) && root.HasKey(L"monitorName") == bool(monitor));
        if (monitor) {
            CHECK(std::wstring_view(root.GetNamedString(L"monitorPath")) == Path(monitor));
            CHECK(root.GetNamedString(L"monitorName") == L"TEST 27");
        }
    }
};

// A display change settles for two seconds. Only then does the five-second grace period begin.
static constexpr DWORD kSettle = 2000, kGrace = 5000;
static const TestSettings kOldSecond{LR"({"version":1,"accounts":[],"monitorMode":"specific","monitorNumber":2})"};
static const TestSettings kOldThird{LR"({"version":1,"accounts":[],"monitorMode":"specific","monitorNumber":3})"};

static void PrimaryAndAll() {
    Displays d;
    d.Start();
    d.Expect("A");
    d.Choose(-1, "A B C");
    d.Saved(-1);
    d.Change({"A", "C"});
    d.Expect("A C", kSettle);
    d.Change({"A", "B", "C"}, "C");
    d.Expect("A B C", kSettle);
    d.Choose(0, "C");
    d.Saved(0);
    d.Change({"A", "B", "C"}, "B");
    d.Expect("B", kSettle);
    CHECK(d.Fault().workerQueries == 0);
    d.Stop();
}

static void ThirdBecomesSecond() {
    Displays d;
    d.Start();
    d.Choose(3, "C");
    d.Change({"A", "C"});
    d.Expect("C", kSettle);
    d.Expect("C", kGrace);
    d.Change({"B", "A", "C"});
    d.Expect("C", kSettle);
    d.Stop();
}

static void SecondGoes() {
    Displays d;
    d.Start();
    d.Choose(2, "B");
    d.Change({"A", "C"});
    d.Expect("", kSettle);  // C is now 2, but isn't the chosen monitor.
    d.Expect("", kGrace - 1);
    d.Expect("A", 1);
    d.Change({"A", "C", "B"});
    d.Expect("B", kSettle);
    d.Saved(2, 'B');
    d.Stop();
}

static void PrimaryChanges() {
    Displays d;
    d.Start();
    d.Choose(3, "C");
    d.Change({"A", "B", "C"}, "C");
    d.Expect("C", kSettle);
    d.Change({"A", "B", "C"}, "B");
    d.Expect("C", kSettle);
    d.Choose(1, "B");  // The specific monitor that is primary now, not the primary role.
    d.Change({"A", "B", "C"}, "A");
    d.Expect("B", kSettle);
    d.Stop();
}

static void DisconnectAndReturn() {
    Displays d({"A", "B"});
    d.Start();
    d.Choose(2, "B");
    d.Change({"A"});
    d.Expect("A", kSettle + kGrace);
    d.Changed();
    d.Expect("A", kSettle);  // No second grace period for the same absence.
    d.Change({"A", "B"});
    d.Expect("B", kSettle);
    d.Stop();
}

static void IdenticalModels() {
    Displays d;
    d.Start();
    d.Choose(2, "B");
    d.Change({"A", "C", "B"});
    d.Expect("B", kSettle);
    d.Choose(2, "C");  // Same number and model as the last save, different path.
    d.Saved(2, 'C');
    d.Change({"A", "B", "C"});
    d.Expect("C", kSettle);
    d.Choose(-1, "A B C");
    d.Saved(-1);
    d.Stop();
}

static void MirroredDisplays() {
    Displays d;
    d.Start();
    d.Choose(3, "C");
    d.Change({"A", "BC"});
    d.Expect("BC", kSettle);
    d.Change({"AC", "B"});
    d.Expect("AC", kSettle);
    d.Change({"A", "B", "C"});
    d.Expect("C", kSettle);
    d.Choose(0, "A");
    d.Saved(0);
    d.Change({"A", "BC"});
    d.Expect("A", kSettle);
    d.Choose(2, "BC");
    d.Change({"A", "C", "B"});
    d.Expect("B", kSettle);  // A new choice on the shared taskbar follows its first monitor.
    d.Stop();
}

static void AssignedMonitor() {
    Displays d;
    HWND second = d.bars.at("B")->Window();
    // Explorer still names a monitor handle Windows has retired. A number-only choice
    // retains the window's slot, but that row can't be used to pin a path.
    const auto stale = reinterpret_cast<HANDLE>(Displays::kFirstMonitor + 30);
    CHECK(SetPropW(second, L"TaskbarMonitor", stale));
    d.Start(kOldSecond);
    d.Expect("B");
    d.Choose(2, "B");
    d.Saved(2);
    // An auto-hidden window overlaps A, but Explorer assigned it to B. A's own target
    // failing to identify itself must not prevent a choice on B.
    d.Fault().overlapsPrimary = second;
    d.Fault().firstTargetFails = true;
    CHECK(SetPropW(second, L"TaskbarMonitor", reinterpret_cast<HANDLE>(Displays::kFirstMonitor + 1)));
    d.Choose(2, "B");
    d.Saved(2, 'B');
    CHECK(d.mod.api->showOn(1) == 0);
    d.Saved(2, 'B');
    CHECK(SetPropW(second, L"TaskbarMonitor", stale));
    d.Changed();
    d.Expect("B", kSettle + kGrace);
    d.Stop();
}

static void RebuildingSideTaskbar() {
    Displays d;
    d.Start();
    d.Choose(2, "B");
    const auto& second = d.bars.at("B");
    second->Do([&] { d.mod.api->side(second->Window()); });
    CHECK(d.mod.api->sideNote() == 2);
    d.HoldDiscovery();
    CHECK(d.On().empty() && d.mod.api->sideNote() == 2);
    SetEvent(d.go.get());
    d.Expect("B");
    CHECK(d.mod.api->sideNote() == 0);  // The stand-in actually lays out across the screen.
    d.Stop();
}

static void LateTaskbar() {
    Displays d({"A", "B"});
    d.Start();
    d.Choose(2, "B");
    // No display-change or taskbar-start event. The taskbar disappears briefly, then for longer.
    d.Close("B");
    d.Expect("", kSettle + 3000);
    d.Open("B");
    d.Expect("B", kGrace);
    d.Close("B");
    d.Expect("A", kSettle + kGrace);
    d.Block("A");
    d.Open("B");
    d.Expect("A", kGrace);  // The fallback must come off before B gets its tile back.
    CHECK(d.Fault().refusedCleanups > 0);
    d.Fault().unreachable = 0;
    d.Expect("B", kGrace);

    // With no primary taskbar, a surviving secondary never substitutes for it.
    d.Choose(1, "A");
    d.Close("A");
    d.Expect("", kSettle + kGrace);
    d.Open("A");
    d.mod.api->startTaskbar();
    d.Expect("A");
    d.Stop();
}

static void FailingDiscovery() {
    Displays d;
    d.Start();
    d.Choose(3, "C");
    d.Fault().failQueries = true;
    d.Change({"A", "C"});
    d.Expect("C", kSettle);
    d.Expect("C", 2 * kGrace);
    CHECK(d.Fault().failedQueries > 1);
    d.Change({"A", "B"});  // Its last known window vanished too.
    d.Expect("A", kSettle + kGrace);
    d.Change({"A", "C", "B"});
    d.Expect("A", kSettle + kGrace);
    d.Fault().failQueries = false;
    d.Expect("C", kGrace);  // Windows answers again, without sending another notification.
    d.Saved(3, 'C');
    d.Stop();
}

static void SupersededDiscovery() {
    Displays d;
    d.Start();
    d.Choose(3, "C");
    d.Fault().failQueries = true;
    d.Changed();
    d.Expect("C", kSettle);
    CHECK(d.Fault().failedQueries > 0);

    // Hold a background check between window enumeration and Windows' answer. The answer has
    // C on B's former GDI device. It mustn't poison the last known taskbar across later failures.
    d.Fault().holdQuery = true;
    d.Grant(kGrace);
    CHECK(WaitForSingleObject(d.paused.get(), 15000) == WAIT_OBJECT_0);
    d.Change({"A", "C", "B"});
    d.mod.api->startTaskbar();
    SetEvent(d.go.get());
    d.Rest();
    d.Expect("C", kSettle);
    d.Expect("C", kGrace);
    // Windows finally identifies C on a different surviving taskbar. A worker that stopped
    // checking or simply stuck to the last window would now leave the tile on B.
    std::swap(d.bars.at("B"), d.bars.at("C"));
    d.Tell();
    d.Fault().failQueries = false;
    d.Expect("C", kGrace);
    d.Stop();
}

static void SettingsDuringDiscovery() {
    Displays d;
    d.Start();
    d.Choose(2, "B");
    d.HoldDiscovery();
    CHECK(d.On().empty());
    CHECK(d.mod.api->showOn(3) == 0);
    d.Block("B");  // No stale placement there, not even one immediately undone.
    SetEvent(d.go.get());
    d.Expect("C");
    CHECK(d.Fault().refusedWorkerHooks == 0);
    d.Fault().unreachable = 0;
    d.Saved(3, 'C');
    d.Stop();
}

static void UnloadDuringDiscovery() {
    Displays d;
    d.Start();
    d.Choose(2, "B");
    d.HoldDiscovery();
    std::thread unload([&] { d.mod.Stop(); });
    const bool began = Within(5000, [&] { return d.mod.api->unloading(); });
    const bool waited = WaitForSingleObject(unload.native_handle(), 100) == WAIT_TIMEOUT;
    SetEvent(d.go.get());
    unload.join();
    d.running = false;
    CHECK(began && waited);
    d.Stop();
}

static void PersistentPlacementRetry() {
    Displays d({"A"});
    d.Block("A");
    d.Start();
    d.Expect("", 70000);  // Still failing beyond the fast startup retries.
    CHECK(d.Fault().refusedWorkerHooks > 0);
    d.Fault().unreachable = 0;
    d.Expect("A", kGrace);
    d.Stop();
}

static void FailedRemovalOnSwitch() {
    Displays d({"A", "B"});
    d.Start();
    d.Choose(2, "B");
    d.Block("B");  // A is reachable throughout. Don't add a second grid there.
    CHECK(d.mod.api->showOn(0) == 0);
    d.Expect("B", 1000);
    CHECK(d.Fault().refusedCleanups > 0);
    d.Fault().unreachable = 0;
    d.Expect("A", kGrace);
    CHECK(d.mod.api->states() == 1);
    d.Stop();
}

// ---- Fresh DLLs with just settings_v1 and its length, never a remembered taskbar or a settings draft

static void StoredChoiceAfterRestart() {
    Displays d;
    d.Start();
    d.Choose(3, "C");
    const auto saved = d.mod.api->stored();
    CHECK(d.Fault().settingsWrites == 1 && saved.length == int(saved.json.size()));
    d.Stop();

    d.Change({"C", "B", "A"}, "B");
    d.Start(saved);
    d.Expect("C");  // Now second; the old number belongs to A.
    d.Saved(3, 'C');
    CHECK(d.mod.api->stored() == saved);
    d.Stop();

    d.Change({"A", "B"});
    d.Start(saved);
    d.Expect("", kGrace - 1);
    d.Expect("B", 1);
    d.Change({"C", "A", "B"});
    d.Expect("C", kSettle);
    CHECK(d.mod.api->stored() == saved);
    d.Stop();
}

static void NumberOnlyChoice() {
    Displays d;
    d.Start(kOldSecond);
    d.Expect("B");
    d.Change({"A", "C", "B"});
    d.Expect("C", kSettle);
    CHECK(d.Fault().settingsWrites == 0 && d.mod.api->stored() == kOldSecond);
    // Opening settings discovers all three paths; saving a different field still pins none of them.
    CHECK(d.mod.api->toggleHover() == 0);
    d.Expect("C");
    CHECK(d.Fault().settingsWrites == 1);
    d.Saved(2);
    d.Change({"A", "B", "C"});
    d.Expect("B", kSettle);
    const auto saved = d.mod.api->stored();
    d.Stop();

    d.Start(saved);
    d.Expect("B");
    d.Saved(2);
    // Choosing even that same row explicitly is what finally binds it.
    d.Choose(2, "B");
    d.Saved(2, 'B');
    d.Change({"A", "C", "B"});
    d.Expect("B", kSettle);
    d.Stop();
}

static void MissingNumber() {
    Displays d({"A", "B"});
    d.Start(kOldThird);
    d.Expect("", kGrace - 1);
    d.Expect("A", 1);
    CHECK(d.Fault().settingsWrites == 0 && d.mod.api->stored() == kOldThird);
    CHECK(d.mod.api->toggleHover() == 0);
    d.Expect("A");
    d.Saved(3);  // A save during fallback mustn't make the primary taskbar permanent.
    d.Change({"A", "B", "C"});
    d.Expect("C", kSettle);
    d.Change({"A", "C", "B"});
    d.Expect("B", kSettle);
    d.Saved(3);
    d.Stop();
}

static void NoShellTaskbar() {
    Displays d({"A", "B"}, false);
    d.Start(kOldSecond);
    d.Expect("", 70000);
    CHECK(d.Fault().settingsWrites == 0 && d.mod.api->stored() == kOldSecond);
    d.Stop();
}

static void FailedJsonSave() {
    Displays d;
    d.Start(kOldSecond);
    d.Fault().failJson = true;
    CHECK(d.mod.api->showOn(3) == 1 && !d.Fault().failJson);
    d.Expect("B");
    CHECK(d.mod.api->stored() == kOldSecond);
    d.Change({"A", "C", "B"});
    d.Expect("C", kSettle);
    const auto numberOnly = d.mod.api->stored();
    d.Stop();

    d.Start(numberOnly);
    d.Expect("C");
    d.Saved(2);
    d.Choose(3, "B");
    const auto bound = d.mod.api->stored();
    d.Fault().failJson = true;
    CHECK(d.mod.api->showOn(2) == 1 && !d.Fault().failJson);
    d.Expect("B");
    const auto after = d.mod.api->stored();
    CHECK(after == bound);
    d.Stop();

    d.Change({"A", "B", "C"});
    d.Start(after);
    d.Expect("B");
    d.Saved(3, 'B');
    d.Stop();
}

static void FailedLengthSave() {
    Displays d;
    d.Start(kOldSecond);
    d.Fault().failLength = true;
    CHECK(d.mod.api->toggleHover() == 0 && !d.Fault().failLength);
    d.Expect("B");
    d.Saved(2);
    const auto numberOnly = d.mod.api->stored();
    CHECK(numberOnly.length == kOldSecond.length && numberOnly.length != int(numberOnly.json.size()));
    d.Stop();

    d.Change({"A", "C", "B"});
    d.Start(numberOnly);
    d.Expect("C");
    d.Saved(2);
    // The sentinel is best effort. The single successful JSON write is authoritative, not the
    // stale length or the monitor that will take over the saved number.
    d.Fault().failLength = true;
    d.Choose(3, "B");
    const auto after = d.mod.api->stored();
    CHECK(!d.Fault().failLength && d.Fault().settingsWrites == 1);
    CHECK(after.length == int(numberOnly.json.size()) && after.length != int(after.json.size()));
    d.Saved(3, 'B');
    d.Stop();

    d.Change({"A", "B", "C"});
    d.Start(after);
    d.Expect("B");
    d.Saved(3, 'B');
    const auto repaired = d.mod.api->stored();
    CHECK(repaired.json == after.json && repaired.length == int(after.json.size()));
    d.Stop();
}
