// Taskbar window discovery, UI instance lookup, and marshaling onto taskbar UI threads.

static bool RunFromWindowThread(HWND hWnd, WindowThreadProc proc, void* param, DWORD timeoutMs = 2000);
static QuotaUiInstance* FindUiState(HWND hWnd);

// The bars actually installed, including a temporary placement on the primary taskbar. Repaints
// can start on a taskbar thread: never rediscover displays there.
static std::vector<std::pair<HWND, DWORD>> QuotaTaskbars() {
    std::vector<std::pair<HWND, DWORD>> windows;
    std::lock_guard<std::mutex> lock(g_uiInstancesMutex);
    if (g_uiInstances) {
        for (const auto& state : *g_uiInstances) windows.emplace_back(state->hWnd, state->ownerThreadId);
    }
    return windows;
}

static void PostUiUpdate() {
    // Never resolve XAML refs on the fetch thread; marshal first.
    if (g_unloading || !g_uiInjected.load(std::memory_order_acquire)) return;

    for (auto& window : QuotaTaskbars()) {
        if (g_unloading) break;
        RunFromWindowThread(window.first, [](void* param) -> bool {
            try {
                auto [hWnd, owner] = *static_cast<std::pair<HWND, DWORD>*>(param);
                if (owner != GetCurrentThreadId()) return false;
                auto* state = FindUiState(hWnd);
                if (!g_unloading && state && state->ownerThreadId == owner && state->quotaGrid) UpdateQuotaUi(*state);
            } catch (...) {
                Wh_Log(L"Taskbar update: exception");
            }
            return true;
        }, &window);
    }
}

static bool RunFromWindowThread(HWND hWnd, WindowThreadProc proc, void* param, DWORD timeoutMs) {
    static const UINT kMsg = RegisterWindowMessage(L"Windhawk_RunFromWindowThread_" WH_MOD_ID);
    struct Payload {
        WindowThreadProc proc;
        void* param;
        std::atomic<bool> ran{false};
        std::atomic<bool> result{false};

        Payload(WindowThreadProc proc, void* param) : proc(proc), param(param) {}
    };
    using PayloadRef = std::shared_ptr<Payload>;
    static std::mutex pendingPayloadsMutex;
    static std::vector<std::pair<UINT_PTR, PayloadRef>> pendingPayloads;
    static std::atomic<UINT_PTR> nextPayloadId{1};

    // A proc that throws fails the marshal; its exception never reaches Windows' frames or the
    // caller.
    DWORD tid = GetWindowThreadProcessId(hWnd, nullptr);
    if (!tid) return false;
    if (tid == GetCurrentThreadId()) {
        try {
            return proc(param);
        } catch (...) {
            Wh_Log(L"Window-thread marshal: exception");
            return false;
        }
    }

    PayloadRef pay = std::make_shared<Payload>(proc, param);
    UINT_PTR payloadId;
    do {
        payloadId = nextPayloadId.fetch_add(1, std::memory_order_relaxed);
    } while (!payloadId);
    {
        std::lock_guard<std::mutex> lk(pendingPayloadsMutex);
        pendingPayloads.push_back({payloadId, pay});
    }

    HHOOK hook = SetWindowsHookExW(
        WH_CALLWNDPROC,
        [](int code, WPARAM w, LPARAM l) CALLBACK -> LRESULT {
            PayloadRef payload;
            if (code == HC_ACTION) {
                auto* cwp = reinterpret_cast<const CWPSTRUCT*>(l);
                static const UINT kM = RegisterWindowMessage(L"Windhawk_RunFromWindowThread_" WH_MOD_ID);
                if (cwp->message == kM) {
                    {
                        std::lock_guard<std::mutex> lk(pendingPayloadsMutex);
                        auto it = std::find_if(
                            pendingPayloads.begin(), pendingPayloads.end(),
                            [id = (UINT_PTR)cwp->wParam](const auto& entry) {
                                return entry.first == id;
                            });
                        if (it != pendingPayloads.end()) {
                            payload = std::move(it->second);
                            pendingPayloads.erase(it);
                        }
                    }
                    // Multiple concurrent marshals install hooks in the same chain. Only the
                    // first hook that claims this ID may execute and release its payload; `ran`
                    // is published below whatever the proc does, or its sender would wait forever.
                    if (payload) {
                        bool result = false;
                        try {
                            result = payload->proc(payload->param);
                        } catch (...) {
                            Wh_Log(L"Window-thread marshal: exception");
                        }
                        payload->result.store(result, std::memory_order_release);
                    }
                }
            }
            LRESULT result = CallNextHookEx(nullptr, code, w, l);
            if (payload) payload->ran.store(true, std::memory_order_release);
            return result;
        }, nullptr, tid);
    if (!hook) {
        std::lock_guard<std::mutex> lk(pendingPayloadsMutex);
        std::erase_if(pendingPayloads,
                      [payloadId](const auto& entry) { return entry.first == payloadId; });
        return false;
    }

    bool sent = true;
    if (timeoutMs == INFINITE) {
        SendMessageW(hWnd, kMsg, payloadId, 0);
    } else {
        DWORD_PTR ignored = 0;
        // Keep delivering while a responsive target pumps sent messages. A timeout can safely
        // cancel only a payload the target hasn't claimed yet.
        sent = SendMessageTimeoutW(hWnd, kMsg, payloadId, 0,
                                   SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_NOTIMEOUTIFNOTHUNG,
                                   timeoutMs, &ignored) != 0;
    }

    bool ran = pay->ran.load(std::memory_order_acquire);
    bool claimed = false;
    if (!ran) {
        std::lock_guard<std::mutex> lk(pendingPayloadsMutex);
        auto it = std::find_if(
            pendingPayloads.begin(), pendingPayloads.end(),
            [payloadId](const auto& entry) { return entry.first == payloadId; });
        if (it != pendingPayloads.end()) {
            pendingPayloads.erase(it);
        } else {
            // The target claimed the payload before the send timed out. It may still be
            // executing mod code, so don't let the caller proceed until it has returned.
            claimed = true;
        }
    }
    if (claimed) {
        if (!sent) Wh_Log(L"Window-thread marshal timed out after dispatch; waiting");
        while (!pay->ran.load(std::memory_order_acquire)) Sleep(1);
        // The hook tail can still be unwinding. Unload joins every finite-marshal worker,
        // then its synchronous per-taskbar cleanup sends serialize behind that tail.
        ran = true;
    }
    bool result = ran && pay->result.load(std::memory_order_acquire);
    UnhookWindowsHookEx(hook);
    return result;
}

static std::vector<TaskbarDisplayInfo> FindCurrentProcessTaskbarDisplays() {
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr,
        [](HMONITOR hMonitor, HDC, LPRECT, LPARAM lp) CALLBACK -> BOOL {
            reinterpret_cast<std::vector<HMONITOR>*>(lp)->push_back(hMonitor);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&monitors));

    struct EnumContext {
        DWORD pid;
        std::vector<HMONITOR>* monitors;
        std::vector<TaskbarDisplayInfo>* windows;
    } ctx{GetCurrentProcessId(), &monitors, nullptr};

    std::vector<TaskbarDisplayInfo> windows;
    ctx.windows = &windows;
    EnumWindows([](HWND hWnd, LPARAM lp) CALLBACK -> BOOL {
        auto* ctx = reinterpret_cast<EnumContext*>(lp);
        DWORD pid = 0;
        wchar_t cls[64] = {};
        if (!GetWindowThreadProcessId(hWnd, &pid) || pid != ctx->pid ||
            !GetClassNameW(hWnd, cls, ARRAYSIZE(cls))) {
            return TRUE;
        }

        bool primary = _wcsicmp(cls, L"Shell_TrayWnd") == 0;
        bool secondary = _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
        if (!primary && !secondary) return TRUE;

        // An auto-hidden taskbar can overlap the next screen. Prefer Explorer's assignment;
        // if that handle went stale, don't guess its identity from a neighbouring display.
        int monitorNumber = 0;
        auto hMonitor = reinterpret_cast<HMONITOR>(GetPropW(hWnd, L"TaskbarMonitor"));
        if (!hMonitor) hMonitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONULL);
        MONITORINFOEXW monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (!hMonitor || !GetMonitorInfoW(hMonitor, &monitorInfo)) {
            // Preserve the number-only order and size, never a guessed device name.
            hMonitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
            if (!hMonitor || !GetMonitorInfoW(hMonitor, &monitorInfo)) monitorInfo = {};
            monitorInfo.szDevice[0] = L'\0';
        }
        if (hMonitor) {
            for (size_t i = 0; i < ctx->monitors->size(); ++i) {
                if ((*ctx->monitors)[i] == hMonitor) {
                    monitorNumber = (int)i + 1;
                    break;
                }
            }
        }
        ctx->windows->push_back({hWnd, primary, monitorNumber, monitorInfo.rcMonitor, monitorInfo.szDevice, {}});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    std::sort(windows.begin(), windows.end(), [](const auto& a, const auto& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.monitorNumber != b.monitorNumber) {
            if (a.monitorNumber == 0) return false;
            if (b.monitorNumber == 0) return true;
            return a.monitorNumber < b.monitorNumber;
        }
        return reinterpret_cast<UINT_PTR>(a.hWnd) < reinterpret_cast<UINT_PTR>(b.hWnd);
    });
    return windows;
}

// Match each active target to its source's GDI display, including every target of a mirrored
// source. These calls can block: injection worker or settings thread only, outside all locks.
static void IdentifyMonitors(std::vector<TaskbarDisplayInfo>& displays) {
    if (displays.empty() || g_unloading) return;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; result == ERROR_INSUFFICIENT_BUFFER && attempt < 3 && !g_unloading; ++attempt) {
        UINT32 pathCount = 0, modeCount = 0;
        result = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (result != ERROR_SUCCESS) return;
        paths.resize(pathCount);
        modes.resize(modeCount);
        result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (result == ERROR_SUCCESS) paths.resize(pathCount);
    }
    if (result != ERROR_SUCCESS) return;

    std::vector<std::pair<std::wstring, MonitorIdentity>> monitors;
    for (const auto& path : paths) {
        if (g_unloading) return;
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), path.sourceInfo.adapterId, path.sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), path.targetInfo.adapterId, path.targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || !source.viewGdiDeviceName[0]) continue;
        if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS || !target.monitorDevicePath[0]) {
            // Don't offer part of a mirrored group, or discard other displays' valid identities.
            monitors.push_back({source.viewGdiDeviceName, {}});
            continue;
        }
        const std::wstring_view id = target.monitorDevicePath;
        std::wstring name = target.monitorFriendlyDeviceName;
        if (name.empty()) {
            // A built-in panel may have only its model ID, as in \\?\DISPLAY#BOE0A1B#...
            const size_t begin = id.find(L'#') + 1;
            name = id.substr(begin, id.find(L'#', begin) - begin);
        }
        monitors.push_back({source.viewGdiDeviceName, {std::wstring(id), std::move(name)}});
    }

    // Windows can reassign GDI names during the query. Don't join different configurations,
    // even if the display-change message is still waiting on this thread.
    if (g_unloading) return;
    const auto now = FindCurrentProcessTaskbarDisplays();
    if (!std::equal(displays.begin(), displays.end(), now.begin(), now.end(), [](const auto& a, const auto& b) {
            return a.hWnd == b.hWnd && a.device == b.device && a.primary == b.primary;
        })) return;
    for (auto& display : displays) {
        for (const auto& [device, monitor] : monitors) {
            if (device != display.device) continue;
            if (monitor.path.empty()) {
                display.monitors.clear();
                break;
            }
            display.monitors.push_back(monitor);
        }
    }
}

// Only the injection worker remembers a discovery. While Windows can't identify a monitor,
// keep its last known taskbar if still present. Never substitute the old number for a path.
struct QuotaDestinations {
    ULONGLONG generation = 0;
    TaskbarMonitorMode mode = TaskbarMonitorMode::Primary;
    int number = 1;
    std::wstring path;
    std::vector<HWND> windows;
    bool missing = false;  // The primary taskbar stands in after the grace period
    bool unsure = false;   // Retry even if placement succeeded
};

static QuotaDestinations FindQuotaTaskbars(const QuotaDestinations& last) {
    QuotaDestinations next;
    {
        std::lock_guard<std::mutex> lk(g_settingsMutex);
        next.generation = g_settingsGeneration;
        next.mode = g_settings.taskbarMonitorMode;
        next.number = g_settings.taskbarMonitorNumber;
        next.path = g_settings.taskbarMonitor.path;
    }
    auto displays = FindCurrentProcessTaskbarDisplays();
    if (displays.empty()) return next;
    if (next.mode != TaskbarMonitorMode::Specific) {
        for (const auto& display : displays) {
            if (next.mode == TaskbarMonitorMode::All || display.primary) next.windows.push_back(display.hWnd);
        }
        return next;
    }

    if (next.path.empty()) {
        if (next.number > 0 && size_t(next.number) <= displays.size()) {
            next.windows.push_back(displays[next.number - 1].hWnd);
        }
    } else {
        IdentifyMonitors(displays);
        for (const auto& display : displays) {
            if (HasMonitor(display.monitors, next.path)) {
                next.windows = {display.hWnd};
                next.unsure = false;
                break;
            }
            if (display.monitors.empty()) {
                next.unsure = true;
                if (last.path == next.path && !last.missing && !last.windows.empty() && last.windows[0] == display.hWnd) {
                    next.windows = {display.hWnd};
                }
            }
        }
    }
    if (next.windows.empty() && displays.front().primary) {
        next.missing = true;
        next.windows.push_back(displays.front().hWnd);
    }
    return next;
}

// Registry access is locked, while state contents remain owner-UI-thread-only. Raw pointers stay
// valid after lookup because only that owner thread can erase its state.
static QuotaUiInstance* FindUiState(HWND hWnd) {
    std::lock_guard<std::mutex> lk(g_uiInstancesMutex);
    if (!g_uiInstances) return nullptr;
    for (auto& state : *g_uiInstances) {
        if (state->hWnd == hWnd) return state.get();
    }
    return nullptr;
}

// Whether a state's thread has ended, and with it everything that could still call into the state's
// XAML. One that can't be told counts as running.
static bool OwnerThreadEnded(const QuotaUiInstance& state) {
    return WaitForSingleObject(state.ownerThread.get(), 0) == WAIT_OBJECT_0;
}

static void EraseUiState(HWND hWnd) {
    std::unique_ptr<QuotaUiInstance> removed;
    {
        std::lock_guard<std::mutex> lk(g_uiInstancesMutex);
        if (!g_uiInstances) return;
        auto it = std::find_if(g_uiInstances->begin(), g_uiInstances->end(),
            [hWnd](const auto& state) { return state->hWnd == hWnd; });
        if (it == g_uiInstances->end()) return;
        if ((*it)->ownerThreadId != GetCurrentThreadId()) {
            Wh_Log(L"Refusing to destroy UI state from a non-owner thread");
            return;
        }

        removed = std::move(*it);
        g_uiInstances->erase(it);
        g_uiInjected.store(!g_unloading && !g_uiInstances->empty(),
                           std::memory_order_release);
    }

    // Unless its handle has gone to another thread's window since.
    if (removed->windowSubclassed && GetWindowThreadProcessId(removed->hWnd, nullptr) == GetCurrentThreadId()) {
        RemoveWindowSubclass(removed->hWnd, TaskbarWindowSubclassProc, 0);
        removed->windowSubclassed = false;
    }
    removed.reset();
}

static void ClearQuotaEventState(QuotaUiInstance& state) {
    // The edge watch goes first, so nothing the cleanup below changes reaches it.
    if (state.dockingStatesToken) {
        try {
            if (auto group = state.dockingStates.get()) group.CurrentStateChanged(state.dockingStatesToken);
        } catch (...) {}
        state.dockingStatesToken = {};
    }
    state.dockingStates = nullptr;
    if (state.taskbarFrameToken) {
        try {
            if (auto frame = state.taskbarFrame.get()) frame.SizeChanged(state.taskbarFrameToken);
        } catch (...) {}
        state.taskbarFrameToken = {};
    }
    state.taskbarFrame = nullptr;
    // Routed event delegates point into this DLL, so revoke before XAML tears down the subtree.
    // Without an account index, closing leaves the tiles' highlight untouched.
    state.flyout.popup.accountIndex = -1;
    CloseAccountFlyout(state);
    auto releaseTimer = [](DispatcherTimer& timer, winrt::event_token& token) {
        try {
            if (timer) timer.Stop();
        } catch (...) {}
        try {
            if (timer && token) timer.Tick(token);
        } catch (...) {}
        timer = nullptr;
        token = {};
    };
    releaseTimer(state.paceTimer, state.paceTimerToken);
    FlyoutUi& flyout = state.flyout;
    releaseTimer(flyout.dwellTimer, flyout.dwellTimerToken);
    releaseTimer(flyout.pollTimer, flyout.pollTimerToken);
    releaseTimer(flyout.countdownTimer, flyout.countdownTimerToken);
    flyout.materialFactory = nullptr;
    releaseTimer(state.keepMenuOpenTimer, state.keepMenuOpenTimerToken);
    releaseTimer(state.submenuCloseTimer, state.submenuCloseTimerToken);
    releaseTimer(state.anchorTimer, state.anchorTimerToken);
    if (state.layoutUpdatedToken) {
        // The projection's revoke drops a failure; this one is logged.
        try {
            if (state.quotaGrid) {
                auto source = state.quotaGrid.as<winrt::Windows::UI::Xaml::IFrameworkElement>();
                auto* abi = static_cast<winrt::impl::abi_t<winrt::Windows::UI::Xaml::IFrameworkElement>*>(
                    winrt::get_abi(source));
                if (FAILED(abi->remove_LayoutUpdated(state.layoutUpdatedToken))) {
                    Wh_Log(L"LayoutUpdated revoke failed");
                }
            }
        } catch (...) {}
        state.layoutUpdatedToken = {};
    }
    flyout.hoverIndex = -1;
    flyout.dwellIndex = -1;
    flyout.hoverSuppressedIndex = -1;
    state.keepMenuOpenToggle = nullptr;
    state.submenuCloseMenu = nullptr;
    state.submenuCloseItem = nullptr;

    for (auto& refs : state.accountRefs) {
        if (!refs.menu) continue;
        if (refs.menuOpeningToken) {
            try { refs.menu.Opening(refs.menuOpeningToken); } catch (...) {}
            refs.menuOpeningToken = {};
        }
        if (refs.menuClosingToken) {
            try { refs.menu.Closing(refs.menuClosingToken); } catch (...) {}
            refs.menuClosingToken = {};
        }
    }

    for (auto& handler : state.routedHandlers) {
        if (!handler.element) continue;
        try { handler.element.RemoveHandler(handler.event, handler.handler); } catch (...) {}
    }
    state.routedHandlers.clear();

    for (auto& handler : state.pointerHandlers) {
        if (!handler.element) continue;

        try { handler.element.Tapped(handler.tappedToken); } catch (...) {}
        try { handler.element.PointerEntered(handler.pointerEnteredToken); } catch (...) {}
        try { handler.element.PointerExited(handler.pointerExitedToken); } catch (...) {}
        try { handler.element.PointerCanceled(handler.pointerCanceledToken); } catch (...) {}
        try { handler.element.ContextFlyout(nullptr); } catch (...) {}
        try {
            ToolTipService::SetToolTip(handler.element, winrt::Windows::Foundation::IInspectable{nullptr});
        } catch (...) {}
    }
    state.pointerHandlers.clear();

    for (auto& handler : state.menuItemClickHandlers) {
        if (!handler.item) continue;
        try { handler.item.Click(handler.token); } catch (...) {}
    }
    state.menuItemClickHandlers.clear();
    state.accountToggleItems.clear();
    state.accountRefs.clear();
}
