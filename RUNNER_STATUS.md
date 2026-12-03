# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-03. Earlier reports remain in Git history.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #47119647703](https://github.com/husk007/vcmi/actions/runs/47119647703) passed on `40982bf`: Linux client/server/vcmitest compiled and **107/107** LAN tests passed from relocated binaries against an independent host across veth; full GUI assets unavailable. | BUILD_PASS / TEST_PASS (validated commit) |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted (unknown stays hidden). Server rejects over-capacity registrations, including legacy clients. Archive-only transfer works in full rooms, freed seats support rejoin and gameplay. `38716f0` rejects oversized local groups before guest mod preparation; CI #46774505322 passed. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Required installed-but-disabled mod activation, guest-only deactivation and exact preset rollback passed independent-server tests. Desktop restart/recovery is integrated. `e2a695e` extends real desktop process recovery to a private root, active submod and alternate preset; CI #46798554553 passed (full-data mod loading remains untested). | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. GUI reuse still untested. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog identifies root mods, enabled submods, versions and archive digests; CI #41323542905 passed. The host launcher refreshes modified active-root ZIPs automatically; CI #41334098057 and #41344249608 passed. | BUILD_PASS / TEST_PASS (prior) |
| M5 two-client LAN acceptance | CI #46908683205 passed the complete generated-map match with authoritative results across three independent peers. [Tested Linux kit](https://github.com/husk007/vcmi/actions/runs/47119647703/artifacts/15734899901) expires 2026-12-10. GUI fixture requires match-end screens and exact restoration; manual separate-device host/guest profiles and host archive-payload logs now support first/repeat byte accounting. Not run with licensed data yet. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility documentation only, no compiled browser client. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Older runs repeatedly failed `git ls-remote` in the task's local container because DNS could not resolve `github.com`. This is **not** proof that GitHub or the connected GitHub tool is unavailable. The GitHub connector and Actions work. **Do not redo identical DNS checks in future hourly runs.** If the CI workflow fails, inspect the job's actual logs and fix the concrete error.

## Next executable tasks

1. M2/M5: Android [CI #47023001948](https://github.com/husk007/vcmi/actions/runs/47023001948) passed on `6b2d9f5` (native client, Java, signed ARM64 APK; cancel/failure personal preset reload compiled). BUILD_PASS, not device runtime. iOS manual restart unchanged.
2. M2/M5: handle remote LAN TCP failure and disconnect after preview but before lobby registration, including host capacity races. Clear pending preview/connection, restore preset and return to menu. Host refusal tested; GUI recovery untested. Android [CI #47037750643](https://github.com/husk007/vcmi/actions/runs/47037750643) passed on `db8cc70`; [complete APK + fixtures kit](https://github.com/husk007/vcmi/actions/runs/47037750643/artifacts/15686813732) expires 2026-12-10 05:11 UTC.
3. M5: [Android CI #47109650409](https://github.com/husk007/vcmi/actions/runs/47109650409) passed on `9ccad1d`: signed ARM64 APK, 25 Python tests, [complete acceptance kit](https://github.com/husk007/vcmi/actions/runs/47109650409/artifacts/15723227998) expires 2026-12-10 13:15 UTC. Maven packaging blocker resolved for this build. Use owned data and two phones, ADB baseline/first/repeat, zero repeat payload, exact restoration, cancel/interruption and rejected join; physical tests still required.
4. M4/M5: CI #47119647703 passed 107/107, including mounting the actual live TCP download in a linked desktop process, crash recovery and cache reuse. `341a040` aligns the two-GUI test with the manual fixture: second guest has the first root installed/disabled but lacks the second root and its enabled submod. One verified ZIP serves both; assert submod activation/loading, repeat cache reuse and exact rollback. CODE_ONLY for this test change; licensed data still required for GUI execution.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

