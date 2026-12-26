// Keep crash and debugger prompts off the user's desktop, even for tests on a hidden desktop.
#pragma once

#include <windows.h>
#include <werapi.h>
#include <stdlib.h>

inline void SuppressCrashDialogs() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    // Windhawk's bundled headers declare both functions, but its import libraries lack them.
    const auto wer = reinterpret_cast<decltype(&WerSetFlags)>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "WerSetFlags"));
    const auto onAbort = reinterpret_cast<decltype(&_set_abort_behavior)>(
        GetProcAddress(GetModuleHandleW(L"ucrtbase.dll"), "_set_abort_behavior"));
    if (wer) wer(WER_FAULT_REPORTING_NO_UI);
    if (onAbort) onAbort(0, _CALL_REPORTFAULT);

    // The runner needs the original exception code to report the crash.
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* fault) WINAPI -> LONG {
        TerminateProcess(GetCurrentProcess(), fault->ExceptionRecord->ExceptionCode);
        return EXCEPTION_EXECUTE_HANDLER;
    });
}
