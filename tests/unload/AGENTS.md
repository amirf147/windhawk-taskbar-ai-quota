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
- **displays**: `displays.hpp` checks the actual XAML trays after display changes, blocked discovery,
  placement failures, settings saves and fresh DLL loads. `carry-over` selects the number-only cases.
  The settings are account-free, in memory. `display-windows.hpp` simulates monitor identities and
  advances only the injection worker's waits and tick clock on demand. No real monitors change;
  testing Windows' device paths and Explorer's behavior on unplug still needs hardware. Keep the
  first XAML thread alive until process exit: ending it before other islands close can crash XAML.

Up to six scenarios run together, starting from the end of the list. The two 60-moment scenarios
run last, alone and one at a time. Results print in catalog order with one summary. The host requests
no crash dialogs. A crash stops new launches but lets running scenarios finish; a 240 s timeout fails
only that scenario.

Each scenario gets its own hidden desktop, `work/<index>/` and redirected HKCU at
`HKCU\Software\ModUnloadTest-<host-pid>-<index>` (deleted afterward; an aborted run can leave it).
Indices start at zero in filtered catalog order. Sign-ins are made up, in memory; `mod.cpp` cuts off
browser launches, tray notifications and process searches. Cut off there whatever new call could reach
the user or a real server. Requests go only where the scenario says. Toasts aren't cut off: never let
a server here answer with a valid reading.

Limits: Windhawk's engine, its hooking and its wait for threads inside the mod are imitated by their
order only. The real taskbar's tree, its several threads, other mods and real servers need Explorer.
