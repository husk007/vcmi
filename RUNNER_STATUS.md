# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-11.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #48758473334](https://github.com/husk007/vcmi/actions/runs/48758473334) passed on `794d430`: full Linux client/server/vcmitest, 120/120 LAN, 2/2 map tests and three additional match runs including active host loss. Prior full CTest #48063612231: 1368 passed, 0 failed, 3 skipped, 3 disabled. Licensed GUI skipped. | BUILD_PASS / TEST_PASS |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted, server rejects over-capacity registration; archive-only transfer works in full rooms. Host preflight and guest unavailable-package/live republication TEST_PASS #48136145642; private conflict preview and cached-join gate TEST_PASS #48159296682. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. Read-only installed-only resolver preflight passed #48170570178; production-gate repeat join passed #48191245474. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog TEST_PASS #41323542905. Native host publication of missing ZIPs is now opt-in via `server.lanShareApprovedRoots` (empty by default); existing shares untouched. Native publication regression passed #48191245474. Host approval dialog `af9a1b1` compiled; CI #48208948667 verified live native publication, digest reuse and actual payload. | BUILD_PASS / TEST_PASS (headless) |
| M5 two-client LAN acceptance | CI #46908683205 passed the generated-map match with authoritative results across three independent peers. [Current Linux kit](https://github.com/husk007/vcmi/actions/runs/48758473334/artifacts/16512953531) and [evidence](https://github.com/husk007/vcmi/actions/runs/48758473334/artifacts/16513302833). Licensed GUI skipped. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility notes only. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed earlier; GitHub connector and Actions work. Do not repeat DNS checks. Inspect real CI failure logs.

## Next executable tasks

1. M5: #48434692297 passed the independent-server mixed installed/cached interruption during day two before victory; both guests disconnected, restored presets, retained cache and sent no extra archive payload. Use current Linux kit and [two-player map](https://github.com/husk007/vcmi/actions/runs/48758473334/artifacts/16513128305) for actual GUI rounds with owned data.
2. M5: [Android CI #48777551967](https://github.com/husk007/vcmi/actions/runs/48777551967) passed on `8139db6`: [signed ARM64 APK and acceptance fixture](https://github.com/husk007/vcmi/actions/runs/48777551967/artifacts/16521537874), expires 2026-12-18. [Acceptance tools #48777552035](https://github.com/husk007/vcmi/actions/runs/48777552035) passed 49 tests. Physical gameplay, repeat zero payload, installed-only and interruption recovery remain unverified.
3. M5: [Windows CI #48459967377](https://github.com/husk007/vcmi/actions/runs/48459967377) passed on `a702df3`: full MSVC client/server/vcmitest, mixed locally installed/cached root and disabled submod activation, exact restoration, unchanged private files and zero repeat payload. [Windows kit](https://github.com/husk007/vcmi/actions/runs/48459967377/artifacts/16362772847), [map](https://github.com/husk007/vcmi/actions/runs/48459967377/artifacts/16363105877), expire 2026-12-17. After first/repeat matches, `--manual-round loss` and `--capture-desktop-loss active/restored` now cover cached and installed-only guests, checking exact rollback, retained cache or no archive, and zero payload. Operator witnesses loss.
4. M5: #48758473334 passed full build, 120 LAN tests, 2 map tests and 3 additional match runs. The checkpoint includes guest loading UI completion before gameplay and a real server initialization failure with retry on the same sockets. The signed Android APK includes first-turn diagnostics. The collector adds a repeat-turn checkpoint for zero payload after a completed first match; tool regression CI pending. Owned assets or `vcmi-licensed-lan`/`VCMI_LAN_ASSETS_DIR` and separate-device proof remain required. No browser work before M5.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

