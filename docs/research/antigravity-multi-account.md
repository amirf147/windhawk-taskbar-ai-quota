# Antigravity Multi-Account Tracking: Research Spikes & Development Plan

- **Status:** Phase 1 implemented (version `2.31.0`; automated verification complete, live two-account Explorer smoke test pending workstation access)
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

- **Status:** Complete (**GO** for Phase 1)
- **Date:** 2027-01-01
- **Method:** Ran isolated read-only loopback probe (`scratch/probe_antigravity.py`, git-excluded via `.git/info/exclude`) mirroring `src/providers/antigravity.h` discovery (Win32 Toolhelp32 + `NtQueryInformationProcess`, `GetExtendedTcpTable`, PID-matched `hub_<port>.json` CSRF token) without reading Antigravity's OAuth tokens or credential databases. Captured and diffed auto-redacted snapshots across three states: Account A (`account-a`), signed out (`signed-out`), and Account B (`account-b`).
- **Gating Result (`GetUserStatus` identity field):**
  - `userStatus.email` (UTF-8 string) is present and non-empty when signed in, unique per Google account (`#1c95e6956f` len 20 for Account A vs `#6ee27d9a31` len 18 for Account B), and identical across all responding server processes (`language_server.exe` and `agy.exe`) signed into the same account.
  - Across the entire ~100 KB `GetUserStatus` payload (including `cascadeModelConfigData` and `remoteCascadeModelConfigOverride`), excluding per-model `quotaInfo.*`, **only two fields** differed between Account A and Account B: `userStatus.email` and `userStatus.profilePictureUrl`.
  - `userStatus.name` was identical across both accounts owned by the same user, so display name is not unique. `userStatus.profilePictureUrl` is a ~1.8 KB mutable avatar string/data URI and unsuitable as an identity key. No numeric `userId`, `gaiaId`, or `sub` field is exposed.
  - Canonical identity normalization: trim whitespace and ASCII-lowercase `userStatus.email` before comparison/hashing.
- **`RetrieveUserQuotaSummary` identity check:**
  - Contains **zero** identity fields (`response.description` and `response.groups[].buckets[]` only; 0 non-bucket keys differed between Account A and Account B).
  - Therefore `GetUserStatus` must accompany `RetrieveUserQuotaSummary` on every identity-checked poll (already called on every poll in `FetchAntigravityAccount`).
- **Signed-out payload shape (`language_server.exe`):**
  - `RetrieveUserQuotaSummary`: HTTP `500` with `{"code": "internal", "message": "<160-char error>"}`.
  - `GetUserStatus`: HTTP `200` with minimal payload `{"userStatus": {"cascadeModelConfigData": {"errorMessage": "<error>"}}}`; `userStatus.email`, `name`, `planStatus`, `userTier`, `profilePictureUrl`, and `clientModelConfigs` are all **omitted**.
- **Redacted schema summary:**
  - `GetUserStatus` (signed in): `userStatus.{acceptedLatestTermsOfService, cascadeModelConfigData, disableTelemetry, email, name, planStatus, profilePictureUrl, remoteCascadeModelConfigOverride, userTier}`
  - `GetUserStatus` (signed out): `userStatus.{cascadeModelConfigData: {errorMessage}}`
  - `RetrieveUserQuotaSummary` (signed in): `response.{description, groups[{displayName, description, buckets[{bucketId, displayName, description?, remainingFraction, resetTime?, window}]}]}`
  - `RetrieveUserQuotaSummary` (signed out): `{code: "internal", message}` (HTTP `500`)
- **Early Spike 2 observations captured during Spike 1:**
  - **PID/port/CSRF reuse across account switches:** All 5 running server processes (1 `language_server.exe` + 4 `agy.exe`) kept the **same PID, primary HTTP port, and `hub_<port>.json` CSRF token** across Account A, signed-out, and Account B. Caching `{port, secure, csrfToken}` without re-checking `userStatus.email` on every poll cannot detect in-place account switches.
  - **Multi-process disagreement (CLI `agy.exe` vs desktop `language_server.exe`):**
    1. In the Account A snapshot, `language_server.exe` returned fresh quotas (`gemini-weekly` 0.044, `gemini-5h` 0.831) while all 4 `agy.exe` daemons (same `appDataDir=antigravity`, same `userStatus.email`) returned stale cached quotas (`gemini-weekly` 0.379, `gemini-5h` 1.0 with a prior-day reset timestamp). Today `DiscoverAntigravityServer` sorts `richQuotaLikely = cli || !ide` first and picks the first PID, which can select a stale `agy.exe` daemon ahead of `language_server.exe`.
    2. In the signed-out snapshot, `language_server.exe` immediately reflected sign-out (`Q=500`, `email` absent), while the 4 `agy.exe` processes remained authenticated to Account B and continued updating quota fractions.
    3. `language_server.exe` also opened an ephemeral secondary listening port while signed in that returned HTTP `401` to the hub CSRF token and disappeared when signed out.
- **Decision:** Proceed to Spikes 2, 3, and 4.

### Spike 2 Findings

- **Status:** Complete
- **Date:** 2027-01-01
- **Method:** Ran `scratch/probe_antigravity.py --watch 90 --interval 1.5 --save switch-b-to-a` across a live Account B -> signed out -> Account A switch (`scratch/spike2-outputs/switch-b-to-a.watch.redacted.json`), plus a post-switch convergence check after switching back to Account B and inspection of `hub_<port>.json` port fields.
- **Observed Live Transition Timeline (Account B -> Signed Out -> Account A):**

| Elapsed | Desktop `language_server.exe` (PID 51212, port 52759) | CLI `agy.exe` (4 daemons, same `appDataDir=antigravity`) | Observed Behavior |
| --- | --- | --- | --- |
| `+0.0s` (tick 1) | Account B (`Q=200`, `U=200`) + secondary port `63840` (`HTTP 401`) | All 4 on Account B (`Q=200`, `U=200`) | Steady state; idle `agy.exe` returns cached `Q` on first call and refreshes ~1.5s later. |
| `+5.4s` (tick 3) | **Signed out immediately** (`Q=HTTP 500`, `U=200`, `email` absent, `cascadeModelConfigData.errorMessage`) | All 4 **still report Account B** (`Q=200`, `U=200`) | Desktop language server clears session immediately; CLI daemons lag behind. |
| `+11.8s` (tick 5) | Signed out + temporary port `65264` (`HTTP 404`, OAuth loopback callback) | 3 of 4 signed out; 1 (`PID 19412`) still reports Account B | `agy.exe` propagates sign-out ~6 to 9 seconds late. |
| `+14.1s` (tick 6) | Signed out | All 4 signed out | Full convergence across all 5 processes (~8.7s lag). |
| `+16.3s` (tick 7) | **Warmup tick:** `U=200` has `email=Account A` and `errorMessage`; `Q=HTTP 200` with **empty body/groups** | All 4 still signed out | **Zero cross-account contamination:** Account B's quota is never paired with Account A's email. |
| `+18.6s` (tick 8) | **Account A live** (`Q=200` with fresh weekly/5h buckets, `U=200`) + new secondary port `65529` (`HTTP 401`) | All 4 still signed out | Desktop language server converges ~2.3s after OAuth; CLI daemons also lag on sign-in (post-switch check showed 3 of 4 still signed out while 1 `agy.exe` and `language_server.exe` were live on Account B). |

- **Process, Port, and Discovery Rules:**
  - **PID/port/CSRF reuse:** Both `language_server.exe` and `agy.exe` retain the **same PID, primary port, and `hub_<port>.json` CSRF token** across sign-out and switching to a different Google account. Every poll must re-verify `userStatus.email`.
  - **Direct `hub_<port>.json` port selection:** PID-matched `hub_<port>.json` exposes `httpPort` (for example, `52759`) and `httpsPort` (`0` when HTTP-only). Preferring `hubHttpsPort` / `hubHttpPort` avoids probing ephemeral secondary ports opened by `language_server.exe` (which can sort numerically below the primary port and return `HTTP 401` or `HTTP 404`).
  - **Warmup downgrade guard:** Because `tick 7` returns `RetrieveUserQuotaSummary` HTTP `200` with empty groups while `GetUserStatus` still carries `cascadeModelConfigData.errorMessage`, do **not** downgrade `quotaSource` from `Summary` to `UserStatus` on a transient empty `200` during sign-in warmup. Only downgrade on HTTP `404`/`405`/`501`, or HTTP `200` without `groups` when `GetUserStatus` actually parsed usable `clientModelConfigs` without `errorMessage`.
  - **Switch-time mismatch guard:** Query `GetUserStatus` before `RetrieveUserQuotaSummary`. If a cached server's `emailHash` changed from its stored `lastEmailHash`, re-query `GetUserStatus` once after `RetrieveUserQuotaSummary` to bracket the quota read with identical identity hashes (0 extra calls in steady state; guarantees no stale-quota / new-email pairing if a future server switches in place without an intermediate sign-out).
- **Multi-Server Discovery & `appDataDir`-Grouped 3-Tier Precedence:**
  - Replace single static `g_antigravityCachedInfo` in `src/providers/antigravity.h` with `static std::vector<AntigravityServerEndpoint> g_antigravityCachedServers`, keyed by `{pid, port}` and holding `{pid, port, secure, csrfToken, appDataDir, tier, quotaSource, lastEmailHash, discoveredMs}`.
  - On each `PollAntigravityRound()`, take a lightweight current-session process snapshot of matching Antigravity PIDs, prune exited PIDs from cache, and resolve only newly seen PIDs (`GetExtendedTcpTable` + `hub_<port>.json`).
  - Group endpoints by normalized `appDataDir` (default `"antigravity"`). Within each `appDataDir`, enforce strict tier precedence:
    1. **Tier 1 (`DesktopLanguageServer`, `!cli && !ide`):** Authoritative for its `appDataDir`. Once a Tier 1 server responds (signed in, warming up, or signed out), skip Tier 2/3 servers in the same `appDataDir`. This eliminates lagging `agy.exe` ghosts during sign-out/switch and cuts steady-state loopback traffic to 2 requests per active profile.
    2. **Tier 2 (`Cli`, `agy.exe` / `antigravity-cli.exe`):** Polled only when no Tier 1 server responds in that `appDataDir` (CLI-only workflow). Among multiple CLI daemons in one `appDataDir`, prefer a signed-in daemon over lagging signed-out daemons.
    3. **Tier 3 (`IdeExtension`, `ide`):** Fallback when neither Tier 1 nor Tier 2 provides rich summary quota in that `appDataDir`.
  - Evaluate distinct `--app_data_dir` profiles independently so concurrent multi-profile sessions each contribute to `AntigravityRoundSnapshot::sessions` (deduplicated by `emailHash`, preferring higher tier / richer quota source).

### Spike 3 Findings

- **Status:** Complete
- **Date:** 2027-01-01
- **Data Model & Storage Design (Recommended: Per-User DPAPI Map `antigravityBindings_<SID>`):**
  - Keep `AccountIdentityHash` (`src/core/model.h:639-647`, 64-bit FNV-1a over `provider + "\n" + label`) completely unchanged so OAuth token keys (`auth_<identityHash>`), `g_data` preservation, `g_refreshRequests`, `hiddenAccounts`, and `storage-audit.ps1` remain intact.
  - Add pure, in-memory fields to `AccountConfig` (`src/core/model.h:20-34`, skipped in machine-shared `settings_v1` JSON):
    - `boundAccountHash`: empty (unbound) or 64 lowercase ASCII hex characters = `SHA-256("taskbar-ai-quota:antigravity-account:v1\n" + trim_lower(email))` via existing CNG `BCrypt*` (`src/core/crypto.h`).
    - `boundAccountHint`: optional masked display hint (for example, `a***e@example.com`, max 64 UTF-16 chars); never persists raw email even inside DPAPI.
  - Persist bindings per Windows user in Windhawk LocalStorage under `antigravityBindings_<SID>` (serialized by `UserPreferencesLock(sid)` in `src/core/user-storage.h:114-130`, DPAPI-encrypted via `DpapiProtect`/`DpapiUnprotect`, JSON payload `{"v":1,"b":{"<16-hex-historyId>":{"h":"<64-hex>","m":"<masked-hint>"}}}`, deleted via `Wh_DeleteValue` when no Antigravity account is bound).
  - Keying by `historyId` survives account renames, reorders, and downgrades. Do **not** reuse the `auth_` prefix because `AddAccount`, `RemoveAccountCommand`, and `storage-audit.ps1` treat `auth_*` strictly as OAuth credentials.
  - Advantages over a `settings_v1` field: (1) zero PII or offline-confirmable email hash in machine-shared `HKLM` `settings_v1`, (2) per-Windows-user isolation matching `ProcessIdToSessionId`, `recordHistory_<SID>`, and `language_<SID>`, (3) **survives v2.30.0 downgrades intact** even after saving settings in v2.30.0 (whereas v2.30.0 silently drops unknown `settings_v1` keys on save), and (4) safely stores a redacted hint for Settings cards.
  - Follow `src/AGENTS.md` per-user persistence rules: hydrate in `LoadSettings` after `NormalizeSettings`; mask binding fields from `saveShared` in `ApplyOwnedSettings` (saving `settings_v1` first when `g_historyIdsPendingSave` is set); deduplicate duplicate hashes in `NormalizeSettings`; add `boundAccountHash`/`boundAccountHint` to `onlyBarSelectionChanged` (`src/settings/account-commands.h`) and `KeepQuotaGrids` (`src/taskbar/inject.h`) so binding repaints in place; update `storage-audit.ps1` to record only `bytes` + `sha256` for `antigravityBindings_*`.
  - When `boundAccountHash` changes to a different Google account (or unbinds when `antigravityCount >= 2`), call `BumpSignInGenerationLocked` + `ClearPublishedReadingLocked` under `g_authEpochMutex` and bump `g_historyContinuityGeneration`.
- **Upgrade / Downgrade Compatibility:**
  - **Upgrade with 1 existing unbound Antigravity entry:** zero user action; sole unbound entry continues matching any signed-in local server identically to v2.30.0.
  - **Adding a 2nd Antigravity entry (`1 -> 2+`):** new entry starts unbound (`ShowLabel` flow); does not silently mutate the first entry. While `antigravityCount >= 2`, unbound entries never match any server (`Not bound` + Accent `Bind` button) so neither entry can contaminate the other.
  - **Duplicate binding prevention:** enforced at probe completion (`AntigravityAlreadyBound`), in `EditAccountCommand` under `g_configEditMutex`, and in `NormalizeSettings`.
  - **Removing down to 1 entry (`2 -> 1`):** removes deleted entry's `historyId` from `antigravityBindings_<SID>`. Remaining bound entry stays bound (user can click `Unbind` to return to match-any); remaining unbound entry immediately resumes sole-entry match-any mode.
  - **Downgrade to v2.30.0:** `settings_v1` loads cleanly and saves do not touch `antigravityBindings_<SID>`, so bindings restore automatically on re-upgrade.
- **Settings > Accounts UX & Non-Blocking Probe:**
  - Never run Toolhelp32/WinHTTP on the Settings UI thread. `FetchThreadProc` publishes discovered sessions (`{accountHash, emailHint, plan}`) and runs a loopback-only discovery pass on demand when Settings sets `g_antigravityProbeRequested = true` and signals `g_refreshEvent`, posting a refresh message back to `g_settingsWindow` (no extra thread needed).
  - Collapsed header: sole unbound entry unchanged; multi-Antigravity unbound (`bindNeeded`) suppresses meter and shows Accent `Bind` (`part = 0`) + `"Not bound"` (`UiInk::Caution`); bound entries show meter and `"Local app running"` or Spike 4 status.
  - Expanded card: new Antigravity-only `Google account` status row (`Active ({account})`, `Bound ({account})`, `Any signed-in account`, `Not bound`) plus left-aligned footer actions (`part = 1`: `Bind to current` for sole unbound; `Rebind` + `Unbind` for bound), routing through `SettingsEdits::AccountAction` -> `FlushAccount`. If 2+ distinct signed-in sessions are active concurrently during Bind, let the user pick among unclaimed sessions.
- **Localization & Test Impact:**
  - Add all new button, state, binding-detail, and `SettingsNoticeCode` keys across all 7 catalogs (`src/i18n/lang-*.h`) via `tests/i18n/insert.py` and verify with `tests/i18n/check.py`.
  - Update `tests/settings/fixtures/{edits.inc, accounts.inc, i18n-settings.inc, i18n-layout.inc}` (note: `NineAccountsView` and `I18nAccountsView` already contain 2 Antigravity accounts and must set `boundAccountHash` or assert `bindNeeded` explicitly) and `tests/settings/coverage.md`.

### Spike 4 Findings

- **Status:** Complete
- **Date:** 2027-01-01
- **Once-Per-Round Fetch & Dispatch:**
  - In `FetchThreadProc` (`src/fetch/fetch-thread.h:538-695`), compute one lazy `std::optional<AntigravityRoundSnapshot>` per fetch round on the first eligible Antigravity account (respecting `pollMinutes > 0`, `refreshSelected`, `retryDeadlineMs`, `nextPollDeadlineMs`, and `IsTaskbarOwnerProcess()`). Zero loopback I/O occurs when all Antigravity accounts are unpolled or a manual refresh targets another provider.
  - `PollAntigravityRound()` queries all discovered local servers once, extracts normalized `userStatus.email` hash per responding server, deduplicates per email hash using Spike 2's server precedence rule, and tracks `{foundAnyServer, anySignedOutServer, sessions[], fallbackError}`.
  - Pure `ApplyAntigravityRoundSnapshot(acc, antigravityCount, round, d)` dispatches readings per configured entry. Keep `needsLogin = false` for all Antigravity states so tile clicks always trigger `RefreshQuotaByIdentity` instead of OAuth sign-in.
- **`AccountErrorCode`, `stale`, and Quiet-State Matrix:**
  - Add three `AccountErrorCode` values (`src/core/model.h`, `src/core/account-error.h`):
    1. `AntigravityNotActive` (bound account not present on any active server while another account is signed in): `stale = true`, `lastSuccessMs` preserved, classified via `IsQuietAccountState(code) == true`.
    2. `AntigravityNotSignedIn` (running server signed out: `GetUserStatus` omits `userStatus.email` / `RetrieveUserQuotaSummary` HTTP 500): `stale = true`, `lastSuccessMs` preserved, actionable error (`warn = true`).
    3. `AntigravityNotBound` (`antigravityCount >= 2` and entry unbound): `stale = true`, `lastSuccessMs` preserved, actionable error (`warn = true`).
  - Keep `AntigravityNotRunning` when no local server exists, and existing network/HTTP/parse errors when a signed-in server fails.
- **Taskbar, Flyout, and Settings Rendering:**
  - **Taskbar (`src/taskbar/meter-model.h:1471`):** suppress warning badges on quiet state: `meters.warn = display.showStaleWarning && meters.stale && bool(data.error) && !IsQuietAccountState(data.error.code)`. Keep `stale = true` (0.45 opacity, grey `0xFF9E9E9E` bars, no pace/projection) and keep `failedUnread = !barMask && bool(data.error)`.
  - **Window-reset expiration (`src/core/model.h`, `meter-model.h`, `flyout-content.h`):** extract shared pure helper `WindowUsageResetPassed(usage, lastSuccessMs, now)` (`usage.resetUnixMs > lastSuccessMs && now >= usage.resetUnixMs`, already in `AccountUsageSummaryFor`) and apply it at presentation time for inactive/stale readings so expired 5h bars drop at reset while still-valid weekly/Argon bars stay visible in stale grey until their own reset passes.
  - **Flyout (`src/taskbar/flyout-content.h`):** `AntigravityNotActive` hides `popup.staleMarker`, leaves red `popup.error` empty, and renders `AccountErrorText(..., Alone)` as muted secondary text in `popup.extraLines`. Update `FormatUpdated` (`src/core/helpers.h:192-199`) to use `FormatReadingTime(unixMs, now)` so multi-day stale readings include the weekday/date.
  - **Settings cards (`src/settings/page-accounts.h`):** render `AntigravityNotActive` as `"Another account active"` in `UiInk::Secondary`; render `AntigravityNotSignedIn` and `AntigravityNotBound` in `UiInk::Caution`.
- **Usage History, Burn-Up Continuity, and Notifications:**
  - **Recommended history transition:** emit **one boundary `failed = 1` sample** when an Antigravity account transitions active -> inactive (only when `results[i].lastSuccessMs != 0` in the current session, avoiding noise for never-active accounts across Explorer restarts). `AppendHistory` (`src/history/journal.h:841-846`) already deduplicates consecutive `failed = 1` markers per `(accountId, session)` (240 bytes per switch), guaranteeing clean `HistoryBreak::Unavailable` even across short switches (`<= 2 * intervalMs`, including hidden 60m polling), preserving pre-inactive stale curves in `BuildBurnUpCurve` (`burn-up.h:134`), breaking segments cleanly on resume (`burn-up.h:154`), and converging in one pass under 15-day Antigravity thinning (`src/history/thinning.h`).
  - **Performance fix:** return admitted `accountId`s from `AppendHistory` so `FetchThreadProc` (`fetch-thread.h:781-796`) only rebuilds burn-up curves when a sample was actually admitted rather than every minute for deduplicated inactive accounts.
  - **Notifications (`armState`):** while inactive, `fetchedOk[i] == false` skips `AdvanceQuotaNotification` so stale data never notifies; returning after a window reset below threshold re-arms `{0, 0}` cleanly; rebinding to a different Google account resets `armState` to `{-1, -1}` via `BumpSignInGenerationLocked`.
- **Required Test Coverage:**
  - `tests/history/`: `continuity.inc` (short/hidden switches + resets), `thinning.inc` (two alternating Antigravity accounts > 15 days), `burn-up.inc` (trailing failed marker, same-window resume, reset resume, interleaved tails), `journal-file.inc` (dedupe + admitted-ID reporting), `model.inc` (`coverageMs`/`nearLimitMs` exclusion).
  - `tests/settings/`: `meter.inc` (quiet state, `warn == false`, presentation-time window expiry, `ProjectUsage`), `i18n-errors.inc` (new error codes + `AdvanceQuotaNotification` offline reset/rebind), `accounts.inc` + `i18n-layout.inc` (all 5 card states across 9 locales), plus pure `ApplyAntigravityRoundSnapshot` unit tests.
  - `tests/unload/`: update `tests/unload/mod.cpp:259` from single `g_antigravityCachedInfo` to the multi-server cache and add a 2-account / 2-server mid-round unload scenario.

### Spike 5 Findings

- *Status:* Deferred (Phase 2)

## Next-Session Handoff Checklist

When starting Phase 1 implementation on `feat/antigravity-multi-account`:

1. Read `AGENTS.md`, `src/AGENTS.md`, `src/i18n/AGENTS.md`, and this document (`docs/research/antigravity-multi-account.md`).
2. Implement Phase 1 in ordered vertical slices:
   - **Slice 1 (Core & Storage):** `AccountConfig` binding fields + pure helpers (`NormalizeAntigravityEmail`, `MaskAntigravityEmail`, `IsValidAntigravityAccountHash`, `IsQuietAccountState`, `WindowUsageResetPassed`), CNG `AntigravityAccountHash`, per-user DPAPI `antigravityBindings_<SID>` persistence, `NormalizeSettings` deduplication, `PublishSettings` / `EditAccountCommand` generation barrier, `storage-audit.ps1` support.
   - **Slice 2 (Multi-Server Fetch & Dispatch):** `g_antigravityCachedServers`, `appDataDir`-grouped 3-tier `PollAntigravityRound()`, switch-time `GetUserStatus` bracket check, warmup downgrade guard, lazy per-round `FetchThreadProc` dispatch, `AppendHistory` admitted-ID return + boundary `failed = 1` marker, `g_antigravityActiveSessions` / `g_antigravityProbeRequested` bridge.
   - **Slice 3 (Taskbar, Flyout, Settings UX & i18n):** `AntigravityNotActive` quiet state, presentation-time window expiry, `FormatUpdated` date support, Settings > Accounts `Bind` / `Rebind` / `Unbind` UI + `Google account` status row, all 7 `src/i18n/lang-*.h` catalogs + `docs/` updates.
   - **Slice 4 (Generation & Verification):** `pwsh generate-mod.ps1`, `pwsh check-mod.ps1 -Link`, `python tests/i18n/check.py`, `python tests/history/run.py`, `python tests/settings/run.py`, `python tests/unload/run.py`, and baseline `pwsh storage-audit.ps1 snapshot` before live `explorer.exe` testing.
3. Never commit local user paths, personal email addresses, raw account payloads, or tokens to the repository, and never push to `upstream` (always target `origin`). Local `.git/hooks/pre-commit` and `.git/hooks/pre-push` enforce both rules automatically.

## Phase 1 Implementation Summary

Implemented on `feat/antigravity-multi-account` in four verified vertical slices (mod version `2.31.0`):

1. **Core model and binding storage:** added `AccountConfig::{boundAccountHash, boundAccountHint}`, `AntigravityActiveSession`, `NormalizeAntigravityEmail`, `MaskAntigravityEmail`, `IsValidAntigravityAccountHash`, `IsQuietAccountState`, `WindowUsageResetPassed`, CNG `AntigravityAccountHash`, per-user DPAPI `antigravityBindings_<SID>` storage, `NormalizeSettings` validation/deduplication, `PublishSettings` and `EditAccountCommand` binding-invalidation barriers, and `storage-audit.ps1` DPAPI-safe diffing.
2. **Multi-server polling and history boundaries:** replaced single-endpoint `g_antigravityCachedInfo` with `g_antigravityCachedServers`, PID-matched `hub_<port>.json` port priority, `appDataDir`-grouped 3-tier `PollAntigravityRound()`, switch-time `GetUserStatus` bracket check, warmup downgrade guard, lazy once-per-round `FetchThreadProc` dispatch via pure `ApplyAntigravityRoundSnapshot`, deduplicated active-to-inactive `failed = 1` history boundary markers, admitted-ID return from `AppendHistory`, on-demand session probe signaling, and two-server mid-round unload testing.
3. **Taskbar, flyout, Settings UX, and localization:** suppressed `!` warning markers for quiet `AntigravityNotActive`, applied `WindowUsageResetPassed` presentation-time expiration in taskbar meters and details flyout, upgraded `FormatUpdated` via `FormatReadingTime`, added Settings > Accounts `Bind` / `Bind to current` / `Rebind` / `Unbind` controls, `Google account` status row, `SettingsTaskDialog` multi-session command-link picker, all 7 language catalogs (871 keys total), and layout audits across all 9 locales.
4. **Documentation and release prep:** bumped `@version` to `2.31.0`, updated `WindhawkModReadme`, `README.md`, and `docs/{accounts,settings,taskbar,usage-history}.md`, and verified all automated test suites.

### Deferred Workstation Verification

Because implementation ran while working remotely without interactive Antigravity account sign-in/out access, run these final integration steps on the workstation with Explorer:

1. Run `pwsh storage-audit.ps1 snapshot` before installing.
2. Install via Administrator PowerShell (`pwsh install-windhawk.ps1`) and reload the mod in Windhawk.
3. Verify single-account backward compatibility (existing unbound entry continues polling).
4. Add a second Antigravity entry, bind Account A, switch Google accounts in Antigravity, bind Account B, switch back and forth, and verify quiet stale grey state, flyout muted note, expired 5h hiding, and separate Usage History timelines with clean breaks.
5. Run `pwsh storage-audit.ps1 compare -Baseline <snapshot.json> -Edited antigravityBindings` to confirm no unintended storage mutations.
