# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-08.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #47981998813](https://github.com/husk007/vcmi/actions/runs/47981998813) passed on `c6ad0ee`: full Linux client/server/vcmitest, 113/113 LAN, 2/2 map tests, mixed cached match and stalled TCP write regression. Licensed GUI and broader CTest skipped. | BUILD_PASS / TEST_PASS (validated commit) |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted (unknown stays hidden). Server rejects over-capacity registrations, including legacy clients. Archive-only transfer works in full rooms, freed seats support rejoin and gameplay. `38716f0` rejects oversized local groups before guest mod preparation; CI #46774505322 passed. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog identifies root mods, enabled submods, versions and archive digests; CI #41323542905 passed. | BUILD_PASS / TEST_PASS (prior) |
| M5 two-client LAN acceptance | CI #46908683205 passed the complete generated-map match with authoritative results across three independent peers. [Tested Linux kit](https://github.com/husk007/vcmi/actions/runs/47745243219/artifacts/16030243212). GUI fixture checks match-end screens, restoration and first/repeat payload; tools passed #47610020628. Not run with licensed data yet. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility notes only. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed earlier; GitHub connector and Actions work. Do not repeat DNS checks. Inspect real CI failure logs.

## Next executable tasks

1. M2/M5: Android cancel/failure relaunch and pre-lobby disconnect rollback compiled; runtime untested.
2. M5: [Android CI #47989341306](https://github.com/husk007/vcmi/actions/runs/47989341306) passed on `71c6daf`: [signed isolated ARM64 APK and original map](https://github.com/husk007/vcmi/actions/runs/47989341306/artifacts/16137229164), expires 2026-12-15. Real gameplay remains unverified.
3. M5: [Windows CI #47358599968](https://github.com/husk007/vcmi/actions/runs/47358599968) passed on `cb482c8`: actual MSVC build, 100 passed/0 failed/1 skipped, both generated-map tests passed. [Windows kit](https://github.com/husk007/vcmi/actions/runs/47358599968/artifacts/15856671899) and original two-player map. Second-root retry passed #47391530026.
4. M2/M5: negotiated installed-only and legacy guests completed the generated-map match (#47624677503); actual host telemetry proved zero installed-only payload (#47629798702). M4/M5: CI #47635870009 passed both multi-root real client mount/recovery rounds including nested submod and private root. M4: negotiated archive registration binds the entire approved offer, rejects stale registrations, and downloads only changed roots; legacy UUID remains supported. M3/M5: #47681848887 passed two linked-client recovery/registration rounds with zero payload. #47693939313 passed the recovered-cache complete match with zero payload (test peers, not GUI). Licensed GUI skipped; requires Ubuntu 24.04 x64 runner `vcmi-licensed-lan` with `VCMI_LAN_ASSETS_DIR`. #47804990968 passed cache-backed match, both guests observed TCP loss and restored the preset. Full-room LAN preview now permits archive-only preparation with explicit trust, blocks Join until fresh capacity, then reuses cache. Full Linux #47834708214 passed; GUI unrun. Approved rejoin and legacy renegotiation passed #47847608339/#47871782855. M2/M3: mixed preflight passed #47884712196; live mixed guest rejoin/recovery zero-payload gate passed #47904785694. M1/M4: full-room consent separation validated #47957043248. M5: #47974327348 passed repeat recovery. Linux TCP_USER_TIMEOUT regression passed #47981998813 (stalled write 1470 ms). Android runtime mod/submod load evidence now required for ADB capture; tools CI #47989341283 passed. Guest crash/restart tooling passed #47997004807. Physical two-device test remains open. Pending preview/registration now requires payload; lobby switches to heartbeat policy after registration. New regression checkpoint pending.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

