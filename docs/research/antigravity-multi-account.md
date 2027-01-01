# Antigravity Multi-Account Tracking: Research Spikes & Development Plan

- **Status:** Phase 1 planning (research spikes ready to execute)
- **Base revision:** `upstream/master` `8632a68` (mod version `2.30.0`)
- **Working branch:** `feat/antigravity-multi-account` (fork `origin`)

## Problem Statement

Taskbar AI Usage Quota tracks multiple accounts independently for Anthropic, OpenAI, GitHub Copilot, and OpenCode Go because each configured account owns its own DPAPI-encrypted credential (`auth_<identityHash>`) and queries provider cloud endpoints directly. Google Antigravity works differently and currently behaves as a single-session provider:

1. **No account context passed to the fetcher:** In `src/fetch/fetch-thread.h`, `FetchAccount` calls `FetchAntigravityAccount(d)` without passing `AccountConfig`.
2. **Single global loopback server cache:** In `src/providers/antigravity.h`, `DiscoverAntigravityServer` scans local `agy.exe`, `antigravity-cli.exe`, and `language_server*` processes, caches the first responding `127.0.0.1` endpoint in one static `g_antigravityCachedInfo`, and queries `RetrieveUserQuotaSummary` and `GetUserStatus`. Adding a second Antigravity entry in Settings polls that same endpoint and duplicates identical readings.
3. **No user identity extraction:** Neither `ParseAntigravityQuotaSummary` nor `ParseAntigravityUserStatus` inspects any Google account identifier from the server response.
4. **History contamination across account switches:** Usage history (`src/fetch/fetch-thread.h`, `docs/usage-history.md`) records samples against `AccountConfig::historyId`. When the user signs out of Google Account A and signs into Google Account B in Antigravity, the local server starts returning Account B's quotas and the mod silently appends them into Account A's taskbar state and history timeline.

The only workaround today is configuring two Antigravity entries, setting **Settings > Behavior > Hidden accounts** to **Not polled**, and manually swapping which entry is hidden every time you switch accounts in Antigravity. Because Antigravity polls every minute, forgetting to toggle before switching contaminates the wrong account's history.

## Phased Roadmap

### Phase 1 (Current Target): Identity-Aware Local Session Matching

Allow configuring two or more Antigravity accounts in Settings so the mod automatically knows which account is currently online in the local Antigravity app, with no manual toggling when switching logins:

- Detect which Google account the running Antigravity language server belongs to.
- Update only the matching configured Antigravity entry in the taskbar, details flyout, and usage history.
- Keep any configured Antigravity entry whose Google account is not currently signed in clearly marked as inactive/offline, preserving its last reading as stale rather than overwriting it with the active account's quota.
- Support polling multiple Antigravity accounts concurrently when separate local server instances (for example, distinct `--app_data_dir` profiles or IDE plus CLI sessions) run at the same time.
- Comply strictly with the credential rules in `src/AGENTS.md`: never read Antigravity's stored Google OAuth tokens or credential databases from disk.

### Phase 2 (Future Exploration): Simultaneous Cloud Polling for Signed-Out Accounts

Explore whether standalone Google OAuth and direct cloud quota requests can allow live-polling multiple Google Antigravity accounts even when only one (or neither) is signed into the local Antigravity app. This phase is deferred until Phase 1 spikes complete and upstream maintainer alignment is evaluated.

## Phase 1 Research Spikes

Execute Spikes 1 through 4 before modifying `src/`. Spike 1 is the gating check; its result determines whether the rest of Phase 1 can proceed through the loopback language server alone.

### Spike 1: Local Language Server Identity Payload Inspection (Gating)

- **Objective:** Verify whether the local Antigravity language server returns a stable, unique Google account identifier on `GetUserStatus` or `RetrieveUserQuotaSummary`.
- **Investigate:**
  - Identify exact JSON field paths in `GetUserStatus` (under `userStatus`, `response`, or top-level keys) that carry user identity (for example, email address, account ID, or obfuscated subject ID).
  - Check whether `RetrieveUserQuotaSummary` also returns any identity field or if `GetUserStatus` must always accompany quota polling to verify identity.
  - Compare identity fields across two distinct Google accounts (Account A and Account B) and verify stability across app restarts and between IDE (`language_server*`) and CLI (`agy.exe`) servers.
  - Capture the response shape when the local language server is running while signed out (HTTP status, `userStatus` presence, and empty vs. omitted identity fields).
- **Method:** Run an isolated read-only loopback probe against the running Antigravity server using the same process/port/`X-Codeium-Csrf-Token` discovery already implemented in `src/providers/antigravity.h`. Run once while signed into Account A, then sign out, observe the signed-out response, sign into Account B, and run again.
- **Guardrails:** Do not inspect Antigravity's Google OAuth tokens, SQLite databases, or other local profile files. Redact all emails, names, tokens, and IDs before writing schema findings into this document.
- **Exit Criteria:** Redacted JSON schema documenting the exact identity fields (or proof that none exist), signed-out payload behavior, and a Phase 1 go/no-go decision.

### Spike 2: Account Switch Lifecycle & Multi-Server Discovery

- **Objective:** Map process lifecycle, port/token reuse, and transition race conditions when switching accounts or running multiple Antigravity servers.
- **Investigate:**
  - Determine whether signing out and signing into a different Google account in Antigravity keeps the same language server PID, port, and CSRF token or spawns a new process and discovery file (`%USERPROFILE%\.gemini\<app_data_dir>\daemon\hub_<port>.json`).
  - Test whether `RetrieveUserQuotaSummary` and `GetUserStatus` can briefly disagree during an account switch (for example, cached quota from Account A paired with Account B's `userStatus`, or vice versa).
  - Check whether two Antigravity processes signed into different accounts (such as IDE + CLI, or separate `--app_data_dir` profiles) can listen simultaneously in one Windows session.
  - Design the replacement for the single static `g_antigravityCachedInfo` in `src/providers/antigravity.h` (for example, caching a list of discovered loopback servers keyed by PID/port, querying each candidate once per fetch round, and matching results to configured accounts by identity).
- **Method:** Observe running Antigravity processes, listening TCP ports, `hub_<port>.json` files, and sequential loopback polls across a full sign-out/sign-in transition.
- **Exit Criteria:** State transition table (startup, active match, sign-out, account switch, concurrent servers), mitigation for switch-time mismatches, and multi-server discovery design.

### Spike 3: Account Binding Model, Persistence & Settings UX

- **Objective:** Define how configured Antigravity entries store and manage their account binding without breaking existing single-account installs or leaking sensitive data into machine-shared storage.
- **Investigate:**
  - Audit `AccountConfig` (`src/core/model.h`), serialization and normalization (`src/settings/storage.h`), edit controller (`src/settings/edits.h`), account commands (`src/settings/account-commands.h`), and the Accounts page builder (`src/settings/page-accounts.h`).
  - Evaluate backward compatibility: an existing Antigravity entry with no bound identity should keep working unchanged ("match any running account" when it is the sole Antigravity entry, or an explicit migration/binding prompt when a second Antigravity entry is added).
  - Evaluate storage privacy and downgrade rules (`src/AGENTS.md`, `docs/usage-history.md`): `settings_v1` is machine-shared JSON readable by all Windows users on the PC. Compare storing a normalized hash of the account identifier versus a raw email or masked hint, and verify how older mod versions handle unknown JSON fields on downgrade.
  - Design the user workflow in **Settings > Accounts** for binding, viewing the bound account state, rebinding, and preventing duplicate bindings to the same Google account.
  - Check localization surface (`src/i18n/AGENTS.md`) for any new labels, status strings, or error messages.
- **Method:** Codebase audit of `src/core/model.h`, `src/settings/`, and `tests/settings/`.
- **Exit Criteria:** Schema specification for `AccountConfig` (and any per-user metadata if needed), upgrade/downgrade behavior table, and Settings UI flow for binding two Antigravity accounts.

### Spike 4: Inactive Account State, Polling & Usage History Semantics

- **Objective:** Specify exact runtime behavior for a bound Antigravity account whose Google account is not currently online on any running local server.
- **Investigate:**
  - Trace how `FetchThreadProc` (`src/fetch/fetch-thread.h`), `AccountData` (`src/core/model.h`), `AccountErrorCode` (`src/core/account-error.h`), `UpdateQuotaUi` (`src/taskbar/quota-update.h`), and `src/taskbar/flyout-content.h` handle an account that was previously read and is now inactive because a different Antigravity account is signed in.
  - Decide whether switching away should keep the last reading visible (marked stale with a dedicated non-alarming status such as "Not signed in to local app" or "Another account active") until its window resets, and whether it should trigger or suppress the stale warning indicator on the taskbar.
  - Audit `src/history/continuity.h`, `src/history/thinning.h`, `src/history/burn-up.h`, and `AppendHistory` (`src/fetch/fetch-thread.h`) to determine whether an inactive bound account should skip appending samples, write one boundary failed sample to break line continuity cleanly, or let timestamp gap rules break continuity without inflating journal size every minute.
  - Verify threshold notification state (`armState` in `src/fetch/fetch-thread.h`) when switching back to an account whose quota window reset while offline.
  - Identify required automated test cases in `tests/history/`, `tests/settings/`, and `tests/unload/`.
- **Method:** Codebase audit of `src/fetch/`, `src/history/`, `src/taskbar/`, and test suites.
- **Exit Criteria:** Complete behavioral specification for offline/inactive Antigravity accounts across taskbar rendering, details flyout, Settings cards, notifications, and usage history continuity.

### Spike 5 (Deferred / Phase 2): Standalone Cloud Auth & Upstream Alignment

- **Objective:** Determine whether true concurrent polling of signed-out Antigravity accounts is viable and acceptable upstream.
- **Investigate:**
  - Evaluate whether Antigravity exposes a public OAuth client flow compatible with the mod's security model (standalone DPAPI-encrypted tokens, no borrowing of other apps' credential files, no embedded confidential client secrets).
  - Identify the cloud quota endpoints, required headers/metadata, and token refresh lifecycle.
  - Draft an upstream issue for `Cleroth/windhawk-taskbar-ai-quota` to confirm maintainer preference between Phase 1 (identity-aware local matching) and Phase 2 (standalone Google OAuth).
- **Exit Criteria:** Go/no-go memo for Phase 2 and optional upstream issue draft.

## Spike Findings Log

Record dated, redacted findings here as each spike completes.

### Spike 1 Findings

- *Status:* Pending

### Spike 2 Findings

- *Status:* Pending

### Spike 3 Findings

- *Status:* Pending

### Spike 4 Findings

- *Status:* Pending

### Spike 5 Findings

- *Status:* Deferred (Phase 2)

## Next-Session Handoff Checklist

When starting a new session on `feat/antigravity-multi-account`:

1. Read `AGENTS.md`, `src/AGENTS.md`, and this document (`docs/research/antigravity-multi-account.md`).
2. Start with **Spike 1** before running Spikes 2 through 4, because Spike 1 validates whether `GetUserStatus` exposes a usable account identifier.
3. Keep live loopback probing (Spikes 1 and 2) in the main agent session where the user can switch Antigravity accounts on cue; codebase-only audits (Spikes 3 and 4) can run in parallel via read-only `research` subagents once Spike 1 passes.
4. Before installing or testing any future code build that writes settings or history, take a baseline snapshot with `pwsh storage-audit.ps1 snapshot`.
5. Never commit local user paths, personal email addresses, raw account payloads, or tokens to the repository, and never push to `upstream` (always target `origin`).
