# Unload verification

The mod's whole generated file, built as a DLL (`mod.cpp`) that `host.cpp` loads, runs and unloads
as Windhawk 1.7.3 does: the production entry, threads, requests, injection and `Wh_ModUninit`, with
a fresh image per load and the code really unmapped after. Each scenario is a process of its own, so
a callback into unmapped code shows as a crash.

```text
python tests/unload/run.py [NAME-PART...]
```

Options: `--source PATH` (default: the repo-root generated file, checked against `src/` first; another
build, such as an older one that should fail, isn't), `--compiler PATH`, `--output DIRECTORY`
(default: `tests/unload/.out/`, the parent for a new, never pruned `run-.../` of about 100 MB).
Prerequisites: those of [tests/settings](../settings/AGENTS.md#run). Success is exit 0. `OBSERVE`
lines are measurements, never checked. `UNLOAD_TEST_LOG=1` prints the mod's log for passes too.

- **requests**, **sign-in**: unload, or a cancelled sign-in, while real WinHTTP waits on a local
  server that never answers, drips or answers, or on 192.0.2.1 (nobody's). Checked: every handle and
  listener was closed by its own thread, outside of calls.
- **taskbar**: `taskbar.hpp`'s stand-in, a `Shell_TrayWnd` with a real XAML tree reached through fake
  taskbar.dll symbols. Cleanup fails for a while or for good, or the taskbar's thread is gone.
- **restart**: the `TrayUI::StartTaskbar` hook during unload, held right before its signal, and at
  random.

Side effects: none on the user's desktop, sign-ins or storage. It runs on a hidden desktop, with
HKCU redirected to `HKCU\Software\ModUnloadTest-<pid>` (deleted after each scenario; an aborted run
leaves it), made-up sign-ins in memory, and browser launches, tray notifications and process searches
cut off in `mod.cpp`. Cut off there whatever new call could reach the user or a real server. Requests
go only where the scenario says. Toasts aren't cut off: never let a server here answer with a valid
reading.

Limits: Windhawk's engine, its hooking and its wait for threads inside the mod are imitated by their
order only. The real taskbar's tree, its several threads, other mods and real servers need Explorer.

Open owner decision: whether an unload that logs `WinRT still holds ... callbacks or objects of the mod`
keeps the code loaded, as one whose UI can't be removed does. Never logged here. To settle it, turn the
mod off in Explorer with its Windhawk logging on: if the line doesn't appear, keeping the code loaded is
safe to add; if it does, find out what is held first, or the mod can't be turned back on after a normal
turn-off until Explorer restarts.
