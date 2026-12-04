# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-04. Earlier reports remain in Git history.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #47329602916](https://github.com/husk007/vcmi/actions/runs/47329602916) passed on `7f0792e`: Linux client/server/vcmitest built, 109/109 LAN tests passed; mandatory repeat-client XML gate passed. Prior CI #47156833075: broader CTest passed 1364, 3 skipped. GUI assets unavailable. | BUILD_PASS / TEST_PASS (validated commit) |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted (unknown stays hidden). Server rejects over-capacity registrations, including legacy clients. Archive-only transfer works in full rooms, freed seats support rejoin and gameplay. `38716f0` rejects oversized local groups before guest mod preparation; CI #46774505322 passed. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. Explicit staged-root submod selection implemented; desktop process recovery tests passed. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. GUI reuse still untested. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog identifies root mods, enabled submods, versions and archive digests; CI #41323542905 passed. The host launcher refreshes modified active-root ZIPs automatically; CI #41334098057 and #41344249608 passed. | BUILD_PASS / TEST_PASS (prior) |
| M5 two-client LAN acceptance | CI #46908683205 passed the complete generated-map match with authoritative results across three independent peers. [Tested Linux kit](https://github.com/husk007/vcmi/actions/runs/47329602916/artifacts/15842715611) expires 2026-12-11. GUI fixture requires match-end screens and exact restoration; manual separate-device host/guest profiles and host archive-payload logs now support first/repeat byte accounting. Not run with licensed data yet. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility documentation only, no compiled browser client. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed earlier; GitHub connector and Actions work. Do not repeat DNS checks. Inspect real CI failure logs.

## Next executable tasks

1. M2/M5: Android [CI #47023001948](https://github.com/husk007/vcmi/actions/runs/47023001948) passed on `6b2d9f5` (native client, Java, signed ARM64 APK; cancel/failure personal preset reload compiled). BUILD_PASS, not device runtime. iOS manual restart unchanged.
2. M2/M5: handle remote LAN TCP failure and disconnect after preview but before lobby registration, including host capacity races. Clear pending preview/connection, restore preset and return to menu. Host refusal tested; GUI recovery untested. Android [CI #47037750643](https://github.com/husk007/vcmi/actions/runs/47037750643) passed on `db8cc70`; [complete APK + fixtures kit](https://github.com/husk007/vcmi/actions/runs/47037750643/artifacts/15686813732) expires 2026-12-10 05:11 UTC.
3. M5: [Android CI #47109650409](https://github.com/husk007/vcmi/actions/runs/47109650409) passed on `9ccad1d`: signed ARM64 APK, 25 Python tests, [complete acceptance kit](https://github.com/husk007/vcmi/actions/runs/47109650409/artifacts/15723227998) expires 2026-12-10 13:15 UTC. Use owned data and two phones; ADB first/repeat, zero repeat payload, exact rollback and interrupted/rejected join still require device tests.
4. M5: [Windows CI #47310489844](https://github.com/husk007/vcmi/actions/runs/47310489844) passed on `91ff420`: actual MSVC build, 100 passed/0 failed/1 skipped, mandatory XML verifies live TCP archive mount and second real client mount from recovered profile with zero uncached bytes. [Kit](https://github.com/husk007/vcmi/actions/runs/47310489844/artifacts/15831031216), [reports](https://github.com/husk007/vcmi/actions/runs/47310489844/artifacts/15829039678). Linux [CI #47329602916](https://github.com/husk007/vcmi/actions/runs/47329602916) passed 109/109 after listener lifetime fix; [reports](https://github.com/husk007/vcmi/actions/runs/47329602916/artifacts/15842024784). Desktop manual checker now also accepts four client result logs for both matches (CODE_ONLY); licensed-data GUI/device acceptance still required.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

