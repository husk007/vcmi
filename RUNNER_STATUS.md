# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-10.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #48434692297](https://github.com/husk007/vcmi/actions/runs/48434692297) passed on `d98c02e`: full Linux client/server/vcmitest, 116/116 LAN, 2/2 map tests, three additional match runs including active host loss, 46 tool tests; renewed deadline bidirectional TCP regression passed. Prior full CTest #48063612231: 1368 passed, 0 failed, 3 skipped, 3 disabled. Licensed GUI skipped. | BUILD_PASS / TEST_PASS |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted, server rejects over-capacity registration; archive-only transfer works in full rooms. Host preflight and guest unavailable-package/live republication TEST_PASS #48136145642; private conflict preview and cached-join gate TEST_PASS #48159296682. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. Read-only installed-only resolver preflight passed #48170570178; production-gate repeat join passed #48191245474. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog TEST_PASS #41323542905. Native host publication of missing ZIPs is now opt-in via `server.lanShareApprovedRoots` (empty by default); existing shares untouched. Native publication regression passed #48191245474. Host approval dialog `af9a1b1` compiled; CI #48208948667 verified live native publication, digest reuse and actual payload. | BUILD_PASS / TEST_PASS (headless) |
| M5 two-client LAN acceptance | CI #46908683205 passed the generated-map match with authoritative results across three independent peers. [Current Linux kit](https://github.com/husk007/vcmi/actions/runs/48434692297/artifacts/16351929223) and [evidence](https://github.com/husk007/vcmi/actions/runs/48434692297/artifacts/16353641445). Licensed GUI skipped. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility notes only. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed earlier; GitHub connector and Actions work. Do not repeat DNS checks. Inspect real CI failure logs.

## Next executable tasks

1. M5: #48434692297 passed the independent-server mixed installed/cached interruption during day two before victory; both guests disconnected, restored presets, retained cache and sent no extra archive payload. Use current Linux kit and [two-player map](https://github.com/husk007/vcmi/actions/runs/48434692297/artifacts/16354055457) for actual GUI rounds with owned data.
2. M5: [Android CI #48342549411](https://github.com/husk007/vcmi/actions/runs/48342549411) passed on `46d2d1a`: [signed ARM64 APK and acceptance fixture](https://github.com/husk007/vcmi/actions/runs/48342549411/artifacts/16305392272), expires 2026-12-16. Includes host timeout renewal and current ADB tools. Physical gameplay, repeat zero payload, installed-only and interruption recovery remain unverified.
3. M5: [Windows CI #48443123932](https://github.com/husk007/vcmi/actions/runs/48443123932) passed on `ba0415a`: MSVC client/server/vcmitest, 105 passed/0 failed/1 skipped plus 1/1 active-turn host-loss test; both guests disconnected, restored presets, retained cache, zero extra payload. [Windows kit](https://github.com/husk007/vcmi/actions/runs/48443123932/artifacts/16355461393), [map](https://github.com/husk007/vcmi/actions/runs/48443123932/artifacts/16354607463), expire 2026-12-17. Subsequent [CI #48451798571](https://github.com/husk007/vcmi/actions/runs/48451798571) on `79a4d66`: 105 passed, 1 skipped plus 1 active-loss test; repeat-cache registration from persisted target passed with zero payload. Next: mixed installed/cached client root and submod activation, exact rollback and no private file changes (CODE_ONLY). Real GUI play open.
4. M5: licensed SDL workflow now requires separate silent-host timeout and abrupt-host loss scenarios with asset-free JSON evidence, in addition to fresh download and repeat-cache matches (CODE_ONLY). Use owned assets or `vcmi-licensed-lan` with `VCMI_LAN_ASSETS_DIR`. Separate-device play still requires manual proof of root/submod loads, exact restoration, zero repeat payload and unchanged private files. No browser work before M5.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

