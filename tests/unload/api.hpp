// What the test build of the mod's DLL (mod.cpp) offers the process that loads it (host.cpp): Windhawk's calls,
// what the mod is made to do, and the failures injected into it.
#pragma once

#include <windows.h>

#include <atomic>

// Where the stand-in taskbar keeps what the mod reads through taskbar.dll's private symbols: the first two
// pointers of its "task band", of which the mod compares the first and passes the band to GetTaskbarHost.
struct FakeTaskBand {
    void* vftable;
    BYTE* host;  // Holds the XAML root element at kElementOffset
};
static constexpr UINT_PTR kFakeVftable = 0x7A5CBA2D;
static constexpr size_t kElementOffset = 0x48;

struct Faults {
    std::atomic<int> hooksFail{0};           // This many of the next temporary marshal hooks can't be installed
    std::atomic<int> cleanupsLost{0};        // This many of the next cleanup messages never arrive
    std::atomic<DWORD> pausedThread{0};      // Stops as it signals the event chosen with pauseAt, ...
    HANDLE paused = nullptr, go = nullptr;   // ... saying so, until told to go on
    std::atomic<int> closedSignals{0};       // Signals of an event that was closed
    std::atomic<int> lateSignals{0};         // That thread's signals to the fetch thread once unload began
    std::atomic<int> lateCalls{0};           // Calls into Windhawk after it freed its part of the mod
    std::atomic<int> foreignSocketCloses{0}; // Listeners closed by another thread than the one that opened them
};

struct HttpCounts {
    int opened, open, foreignCloses, busyCloses, strayCalls, callsInUnload;
    int callers;  // Threads with a call under way at the time
    double longestMs, longestCloseMs;
};

struct TestApi {
    // Before init: a storage folder of the test's own, and accounts with made-up sign-ins, one per provider or
    // `only` that one's.
    void (*prepare)(PCWSTR storage, PCWSTR only);
    // Windhawk's part
    BOOL (*init)();
    void (*afterInit)();
    void (*uninit)();
    void (*engine)(bool there);
    void (*startTaskbar)();  // TrayUI::StartTaskbar, hooked
    void (*pauseAt)(bool fetchThread);  // The hook's signal to the fetch thread, or its earlier one to the worker
    // Requests go to 127.0.0.1:`port` or, without one, to `host`; `plain`: without TLS.
    void (*serve)(INTERNET_PORT port, bool plain, PCWSTR host);
    HttpCounts (*http)();
    void (*refresh)();  // On a taskbar thread, as its tile's click
    void (*showFlyout)();  // On a taskbar thread: its tile's details
    int (*listeners)();  // Its sockets that are open
    int (*states)();  // Taskbars it has UI on, or -1 once it gave up its registry
    unsigned (*references)();  // Its callbacks and objects WinRT still holds
    void (*printLog)();
    Faults* faults;
    // Sign-ins
    void (*signIn)(PCWSTR provider);  // On a taskbar thread
    HWND (*signInWindow)();
    bool (*signingIn)();
    int (*callback)(char* request, int size);  // The window's loopback callback: its port, and its request
};
