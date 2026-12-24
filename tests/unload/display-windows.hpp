// Windows' view of the stand-in taskbars and monitors. Only display scenarios opt in, before init.
#pragma once

// The injection worker alone waits on messages and the two stop/rebuild events. Give it as much time
// as the host grants, spending each timeout in turn. Acknowledge only after draining real wakes, even
// for a grant of zero. A partial wait resumes with its remaining duration on the next grant.
static thread_local ULONGLONG g_displayTick = 0;
static ULONGLONG TestTickCount64() {
    return g_displayTick ? g_displayTick : GetTickCount64();
}
static DWORD TestMsgWait(DWORD count, const HANDLE* handles, BOOL all, DWORD timeout, DWORD mask) {
    if (!g_faults.advance || count != 2 || all || !timeout) {
        return MsgWaitForMultipleObjects(count, handles, all, timeout, mask);
    }
    if (!g_displayTick) g_displayTick = 1;  // Zero means the grace period hasn't started.
    static thread_local bool advancing = false;
    static thread_local DWORD left = 0;
    HANDLE events[] = {handles[0], handles[1], g_faults.advance};
    for (;;) {
        DWORD wake = MsgWaitForMultipleObjects(3, events, FALSE, advancing ? 0 : INFINITE, mask);
        if (wake == WAIT_OBJECT_0 + 2) {
            advancing = true;
            left = g_faults.advanceMs;
        } else if (wake == WAIT_TIMEOUT) {
            const DWORD elapsed = std::min(left, timeout);
            left -= elapsed;
            g_displayTick += elapsed;
            if (timeout != INFINITE) {
                timeout -= elapsed;
                if (!timeout) return WAIT_TIMEOUT;
            }
            advancing = false;
            SetEvent(g_faults.rested);
        } else {
            return wake == WAIT_OBJECT_0 + 3 ? WAIT_OBJECT_0 + 2 : wake;
        }
    }
}

static std::vector<FakeDisplay> g_testDisplays;
static std::vector<FakeDisplay> TestDisplays() {
    if (!g_faults.advance) return {};
    std::lock_guard lock(g_testMutex);
    return g_testDisplays;
}
static BOOL TestEnumDisplayMonitors(HDC dc, LPCRECT clip, MONITORENUMPROC proc, LPARAM data) {
    const auto displays = TestDisplays();
    if (displays.empty()) return EnumDisplayMonitors(dc, clip, proc, data);
    for (const auto& display : displays) {
        RECT bounds{0, 0, 1920, 1080};
        if (!proc(display.handle, nullptr, &bounds, data)) return FALSE;
    }
    return TRUE;
}
static HMONITOR TestMonitorFromWindow(HWND window, DWORD flags) {
    if (window && g_faults.overlapsPrimary == window) return TestDisplays().front().handle;
    for (const auto& display : TestDisplays()) {
        if (window && display.taskbar == window) return display.handle;
    }
    return MonitorFromWindow(window, flags);
}
static BOOL TestGetMonitorInfo(HMONITOR monitor, MONITORINFO* info) {
    for (const auto& display : TestDisplays()) {
        if (display.handle != monitor) continue;
        info->rcMonitor = info->rcWork = {0, 0, 1920, 1080};
        info->dwFlags = display.primary ? MONITORINFOF_PRIMARY : 0;
        if (info->cbSize == sizeof(MONITORINFOEXW)) wcscpy(static_cast<MONITORINFOEXW*>(info)->szDevice, display.device.c_str());
        return TRUE;
    }
    return GetMonitorInfoW(monitor, info);
}
static LONG TestGetDisplayConfigBufferSizes(UINT32 flags, UINT32* paths, UINT32* modes) {
    const auto displays = TestDisplays();
    if (displays.empty()) return GetDisplayConfigBufferSizes(flags, paths, modes);
    *paths = *modes = 0;
    for (const auto& display : displays) *paths += UINT32(display.paths.size());
    return ERROR_SUCCESS;
}
static LONG TestQueryDisplayConfig(UINT32 flags, UINT32* pathCount, DISPLAYCONFIG_PATH_INFO* paths, UINT32* modeCount,
                                   DISPLAYCONFIG_MODE_INFO* modes, DISPLAYCONFIG_TOPOLOGY_ID* topology) {
    // Never block a settings reload. A held worker sees the configuration at release, even if it
    // just enumerated the windows under other GDI names. Later queries can keep failing.
    if (g_displayTick) {
        ++g_faults.workerQueries;
        if (g_faults.holdQuery.exchange(false)) {
            SetEvent(g_faults.paused);
            if (WaitForSingleObject(g_faults.go, 30000) != WAIT_OBJECT_0) g_faults.queryTimedOut = true;
        } else if (g_faults.failQueries) {
            ++g_faults.failedQueries;
            return ERROR_GEN_FAILURE;
        }
    }
    const auto displays = TestDisplays();
    if (displays.empty()) return QueryDisplayConfig(flags, pathCount, paths, modeCount, modes, topology);
    UINT32 count = 0;
    for (size_t i = 0; i < displays.size(); ++i) {
        for (size_t j = 0; j < displays[i].paths.size(); ++j) {
            if (count == *pathCount) return ERROR_INSUFFICIENT_BUFFER;
            paths[count] = {};
            paths[count].flags = DISPLAYCONFIG_PATH_ACTIVE;
            paths[count].sourceInfo.id = UINT32(i);
            paths[count++].targetInfo.id = UINT32(i * 16 + j);
        }
    }
    *pathCount = count;
    *modeCount = 0;
    return ERROR_SUCCESS;
}
static LONG TestDisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER* header) {
    const auto displays = TestDisplays();
    if (displays.empty()) return DisplayConfigGetDeviceInfo(header);
    const bool source = header->type == DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    const size_t i = source ? header->id : header->id / 16, j = source ? 0 : header->id % 16;
    if (i >= displays.size() || j >= displays[i].paths.size()) return ERROR_INVALID_PARAMETER;
    if (source) {
        wcscpy(reinterpret_cast<DISPLAYCONFIG_SOURCE_DEVICE_NAME*>(header)->viewGdiDeviceName, displays[i].device.c_str());
    } else if (header->type == DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME) {
        if (i == 0 && g_faults.firstTargetFails) return ERROR_GEN_FAILURE;
        auto* target = reinterpret_cast<DISPLAYCONFIG_TARGET_DEVICE_NAME*>(header);
        wcscpy(target->monitorDevicePath, displays[i].paths[j].c_str());
        wcscpy(target->monitorFriendlyDeviceName, L"TEST 27");
    } else {
        return ERROR_INVALID_PARAMETER;
    }
    return ERROR_SUCCESS;
}

#define GetTickCount64 TestTickCount64
#define MsgWaitForMultipleObjects TestMsgWait
#define EnumDisplayMonitors TestEnumDisplayMonitors
#define MonitorFromWindow TestMonitorFromWindow
#define GetMonitorInfoW TestGetMonitorInfo
#define GetDisplayConfigBufferSizes TestGetDisplayConfigBufferSizes
#define QueryDisplayConfig TestQueryDisplayConfig
#define DisplayConfigGetDeviceInfo TestDisplayConfigGetDeviceInfo
