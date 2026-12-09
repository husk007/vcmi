# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-09.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #48191245474](https://github.com/husk007/vcmi/actions/runs/48191245474) passed on `99f6cdb`: full Linux client/server/vcmitest, 115/115 LAN, 2/2 map tests, live repeat/mixed cache matches. Prior [full CTest #48063612231](https://github.com/husk007/vcmi/actions/runs/48063612231): 1368 passed, 0 failed, 3 skipped, 3 disabled. Licensed GUI skipped. | BUILD_PASS / TEST_PASS |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted, server rejects over-capacity registration; archive-only transfer works in full rooms. Host preflight and guest unavailable-package/live republication TEST_PASS #48136145642; private conflict preview and cached-join gate TEST_PASS #48159296682. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. Read-only installed-only resolver preflight passed #48170570178; production-gate repeat join passed #48191245474. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog TEST_PASS #41323542905. Native host publication of missing ZIPs is now opt-in via `server.lanShareApprovedRoots` (empty by default); existing shares untouched. Native publication regression passed #48191245474. Host approval dialog `af9a1b1` and independent-server native publication of an active nested mod root now await the next checkpoint. | TEST_PASS (helper); live native publication CODE_ONLY |
| M5 two-client LAN acceptance | CI #46908683205 passed the complete generated-map match with authoritative results across three independent peers. [Tested Linux kit](https://github.com/husk007/vcmi/actions/runs/48191245474/artifacts/16235713442). GUI fixture checks match-end screens, restoration and first/repeat payload; tools passed #47610020628. Not run with licensed data yet. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility notes only. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed earlier; GitHub connector and Actions work. Do not repeat DNS checks. Inspect real CI failure logs.

## Next executable tasks

1. M2/M5: Android cancel/failure relaunch and pre-lobby disconnect rollback compiled; runtime untested.
2. M5: [Android CI #48111612190](https://github.com/husk007/vcmi/actions/runs/48111612190) passed on `71e3673`: [signed ARM64 APK + original map and current loss/rejoin fixture](https://github.com/husk007/vcmi/actions/runs/48111612190/artifacts/16193273006), expires 2026-12-15. Native compilation, Gradle package and APK v1/v2 signature passed; [40/40 tool tests](https://github.com/husk007/vcmi/actions/runs/48111612198). Physical device gameplay, first-download host loss and zero-payload cached match rejoin still pending.
3. M5: [Windows CI #48098086955](https://github.com/husk007/vcmi/actions/runs/48098086955) passed on `ae4ec82`: actual MSVC client/server/vcmitest, 102 passed/0 failed/1 skipped, 2/2 map tests, live TCP mount/recovery, repeat and installed-only zero payload, negotiated/legacy match, TCP retry. [Windows kit](https://github.com/husk007/vcmi/actions/runs/48098086955/artifacts/16185747970), [two-player map](https://github.com/husk007/vcmi/actions/runs/48098086955/artifacts/16185567986), expire 2026-12-15. Real GUI play remains open.
4. M5: installed-only, legacy and mixed cache generated-map matches, recovery, zero payload and TCP timeout/retry/cancellation validated through #48191245474. Desktop acceptance now requires native host root/submod loading during play, private root/submod loading after each restoration and byte-for-byte unchanged installed files. Tools commit `f5805bc`: [40 tests passed](https://github.com/husk007/vcmi/actions/runs/48074788936), [updated tools](https://github.com/husk007/vcmi/actions/runs/48074788936/artifacts/16174076355). Use new isolated profiles with the updated tools and the tested Linux kit; the kit's embedded tool predates this change. GUI remains unverified with licensed game assets. Next: run the two-client generated-map GUI acceptance using owned game data (dedicated Ubuntu runner `vcmi-licensed-lan` with `VCMI_LAN_ASSETS_DIR` or manual desktop kit), record both live results, zero repeat payload and restored runtime mods. No browser work before M5.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

