# VCMI Hourly Runner — current state

**Last management review:** 2026-11-03, Europe/Warsaw. This is a compact checkpoint, not a per-hour transcript. Prior progress reports remain available in the Git history of this file.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- Scheduled task: VCMI ROADMAP Runner (hourly in ChatGPT Tasks).
- 2026-10-29 baseline: **182 commits** ahead of `develop` at that point; commit count is not feature-completion evidence.
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #46957669402](https://github.com/husk007/vcmi/actions/runs/46957669402) passed on `d52fb88`: Linux client/server/vcmitest compiled and **107/107** LAN tests passed from relocated binaries against an independent host across veth; full GUI assets unavailable. | BUILD_PASS / TEST_PASS (validated commit) |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted (unknown stays hidden). Server rejects over-capacity registrations, including legacy clients. Archive-only transfer works in full rooms, freed seats support rejoin and gameplay. `38716f0` rejects oversized local groups before guest mod preparation; CI #46774505322 passed. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Required installed-but-disabled mod activation, guest-only deactivation and exact preset rollback passed independent-server tests. Desktop restart/recovery is integrated. `e2a695e` extends real desktop process recovery to a private root, active submod and alternate preset; CI #46798554553 passed (full-data mod loading remains untested). | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. GUI reuse still untested. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. One-command publisher-to-client integration passed CI #41294799985. Linux launcher XDG config/data alignment passed CI #41303434591. Licensed-data GUI play remains untested. First-use trust dialog identifies root mods, enabled submods, versions and archive digests; CI #41323542905 passed. The host launcher refreshes modified active-root ZIPs automatically; CI #41334098057 and #41344249608 passed. First-use trust and ZIP staging are covered by earlier tests. | BUILD_PASS / TEST_PASS (prior) |
| M5 two-client LAN acceptance | CI #46908683205 passed the complete generated-map match with authoritative results across three independent peers. [Tested Linux kit](https://github.com/husk007/vcmi/actions/runs/46957669402/artifacts/15654391645) expires 2026-12-09. GUI fixture requires match-end screens and exact restoration; manual separate-device host/guest profiles and host archive-payload logs now support first/repeat byte accounting. Production transfer telemetry passed CI #46934721935. Not run with licensed data yet. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility documentation only, no compiled browser client. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Older runs repeatedly failed `git ls-remote` in the task's local container because DNS could not resolve `github.com`. This is **not** proof that GitHub or the connected GitHub tool is unavailable. The runner already reads/writes files via the GitHub connector. The scoped GitHub Actions workflow now supplies the full checkout and build path. **Do not redo identical DNS checks in future hourly runs.** If the CI workflow fails, inspect the job's actual logs and fix the concrete error.

## Next executable tasks

1. M2/M5: Android ARM64 [CI #46998477207](https://github.com/husk007/vcmi/actions/runs/46998477207) passed on `fe1d63d` (native client, Java, signed APK, app ID and private relaunch activity). [APK kit](https://github.com/husk007/vcmi/actions/runs/46998477207/artifacts/15669797159) expires 2026-12-10 00:16 UTC; BUILD_PASS, not device runtime. Linux #46957669402 remains 107/107 on older head. iOS remains gated. `utils/lan_gui_acceptance.py --prepare-android-fixture NEW_DIR` generates separate Android host/guest overlays, pre-publishing only the missing root on the host. Android checker verifies two restorations, ZIP SHA-256 and payload totals. Focused local fixture checks passed with the exact publisher; full suite/device run pending. No APK rebuild needed.
2. M5: use the updated kit for first/repeat matches on separate devices with complete owned assets; preserve host logs, compare payload totals and verify original guest settings. Other-branch Android report records a post-start guest connection stall; do not treat it as evidence for this branch or LAN_PASS.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

