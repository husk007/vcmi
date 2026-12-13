# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-13.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- Keep this summary under ~6 KB; update only on meaningful changes.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [Linux #49078730128](https://github.com/husk007/vcmi/actions/runs/49078730128) on `f7c95aa`: full client/server/vcmitest, 120/120 LAN, 2/2 map, full CTest 1378/1378. Licensed GUI skipped. | BUILD_PASS / TEST_PASS |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted, server rejects over-capacity registration; archive-only transfer works in full rooms. Host preflight and guest unavailable-package/live republication TEST_PASS #48136145642; private conflict preview and cached-join gate TEST_PASS #48159296682. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. Read-only installed-only resolver preflight passed #48170570178; production-gate repeat join passed #48191245474. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog TEST_PASS #41323542905. Native host publication of missing ZIPs is now opt-in via `server.lanShareApprovedRoots` (empty by default); existing shares untouched. Native publication regression passed #48191245474. Host approval dialog `af9a1b1` compiled; CI #48208948667 verified live native publication, digest reuse and actual payload. | BUILD_PASS / TEST_PASS (headless) |
| M5 two-client LAN acceptance | Linux #49053721098 passed the replacement match and same-profile client recovery gate. [Linux kit](https://github.com/husk007/vcmi/actions/runs/49053721098/artifacts/16652832948), [map](https://github.com/husk007/vcmi/actions/runs/49053721098/artifacts/16653026660), [evidence](https://github.com/husk007/vcmi/actions/runs/49053721098/artifacts/16653315533) expire Dec 20. Licensed GUI skipped. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility notes only. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed; GitHub connector and Actions work. Do not repeat DNS checks.

## Next executable tasks

1. M5: #48434692297 passed the independent-server mixed installed/cached interruption during day two before victory; both guests disconnected, restored presets, retained cache and sent no extra archive payload. Use current Linux kit for GUI rounds with owned data.
2. M5: [Android CI #48981926749](https://github.com/husk007/vcmi/actions/runs/48981926749) passed on `908f71e`: [signed isolated ARM64 kit](https://github.com/husk007/vcmi/actions/runs/48981926749/artifacts/16619789500), expires 2026-12-19; v1/v2 verified; includes timer crash, town-loss and remote human movement fixes. [Tools CI #48981926712](https://github.com/husk007/vcmi/actions/runs/48981926712) passed 52 tests. Physical first/repeat gameplay, installed-only and interruption recovery remain unverified.
3. M5: [Windows CI #48993781621](https://github.com/husk007/vcmi/actions/runs/48993781621) passed on `907b757`: full MSVC client/server/vcmitest, timed negotiated/legacy match and abrupt live host loss on day two while a guest awaits turn confirmation, with rollback and zero payload. [Windows kit](https://github.com/husk007/vcmi/actions/runs/48993781621/artifacts/16625752940), [map](https://github.com/husk007/vcmi/actions/runs/48993781621/artifacts/16626505113), [reports](https://github.com/husk007/vcmi/actions/runs/48993781621/artifacts/16626136036), expire 2026-12-19.
4. M5: [Android CI #49084141174](https://github.com/husk007/vcmi/actions/runs/49084141174) on `01b8788`: new [signed ARM64 kit](https://github.com/husk007/vcmi/actions/runs/49084141174/artifacts/16664567273), v1/v2 verified, expires Dec 20. Physical GUI acceptance still requires owned Heroes III data.
5. M0: full CTest 1378/1378 passed; [report](https://github.com/husk007/vcmi/actions/runs/49078730128/artifacts/16663129243), [Linux kit](https://github.com/husk007/vcmi/actions/runs/49078730128/artifacts/16664041757), expire Dec 20.
6. M5 Android: historic two-phone guest stall reported on divergent branch `02f151b` (not evidence for current HEAD). `01b8788` builds with screen-awake and SDL lifecycle diagnostics. Failed turn capture now also requests process-scoped activity/network logs on both phones, preserving NOT_PASS and partial diagnostics if ADB fails. Tool regression pending; no claim that the historic stall is fixed.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

