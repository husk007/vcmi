# VCMI Hourly Runner — current state

**Checkpoint:** 2026-12-05. Earlier reports remain in Git history.

## Configuration

- Repo: `husk007/vcmi`; feature branch: `feature/lan-mod-sync-and-web-roadmap`; base: `develop` (read only).
- Rules: [ROADMAP.md](ROADMAP.md) M0–M5, [RUNNER.md](RUNNER.md), [AGENTS.md](AGENTS.md).
- **Do not append another hourly transcript to this file.** Keep it under ~6 KB and update only after a meaningful milestone or blocker change.

## Evidence and verification

| Area | Current evidence | Status |
| --- | --- | --- |
| M0 real vcmitest + LAN GoogleTests | [CI #47433236045](https://github.com/husk007/vcmi/actions/runs/47433236045) passed on `3433d42`: Linux client/server/vcmitest built, 110/110 LAN tests plus both generated-map tests passed; repeat-client, interrupted multi-root retry and failed TCP write/reconnect XML gates passed. Prior CI #47156833075: broader CTest passed 1364, 3 skipped. GUI assets unavailable. | BUILD_PASS / TEST_PASS (validated commit) |
| M1 host preview / capability negotiation | Opt-in TCP preview and legacy fallback integrated; selected-map human slots transmitted (unknown stays hidden). Server rejects over-capacity registrations, including legacy clients. Archive-only transfer works in full rooms, freed seats support rejoin and gameplay. `38716f0` rejects oversized local groups before guest mod preparation; CI #46774505322 passed. | BUILD_PASS / TEST_PASS (validated commit) |
| M2 guest join with installed disabled mods | Installed-only activation and exact rollback passed independent-server tests; desktop recovery CI #46798554553 passed. Latent installed submods: TEST_PASS #47231009727. | TEST_PASS (non-GUI) |
| M3 repeated-session cache reuse | Host manifest SHA-256 binds cache approvals and controlled rejoin. CI #41344249608 passed 103/103 real vcmitest tests including live host refresh: unchanged archive stays a cache hit; changed SHA-256 transfers only the modified root. | TEST_PASS (headless) |
| M4 host-to-guest transfer | [CI #41290727321](https://github.com/husk007/vcmi/actions/runs/41290727321) passed on `d5a4127`: production server serves two active mod roots (including an active submod) to two guests, supports SHA-256-verified cache reuse, and restores temporary presets; 102 tests passed. Licensed-data GUI play remains untested. First-use trust dialog identifies root mods, enabled submods, versions and archive digests; CI #41323542905 passed. | BUILD_PASS / TEST_PASS (prior) |
| M5 two-client LAN acceptance | CI #46908683205 passed the complete generated-map match with authoritative results across three independent peers. [Tested Linux kit](https://github.com/husk007/vcmi/actions/runs/47433236045/artifacts/15898895348) expires 2026-12-11. GUI fixture checks match-end screens, restoration and first/repeat payload. Not run with licensed data yet. | BUILD_PASS / TEST_PASS (headless); no LAN_PASS |
| Browser W0–W4 | Feasibility documentation only, no compiled browser client. | NOT STARTED |

## Specific recurring blocker — resolved as an execution dead end

Container checkout DNS failed earlier; GitHub connector and Actions work. Do not repeat DNS checks. Inspect real CI failure logs.

## Next executable tasks

1. M2/M5: Android cancel/failure relaunch and pre-lobby TCP disconnect rollback compiled (CI #47023001948, #47037750643); graphical runtime untested.
2. M5: [Android CI #47441840469](https://github.com/husk007/vcmi/actions/runs/47441840469) passed on `f362ff9`: signed ARM64 APK with verified two-player map in both profiles, [complete acceptance kit](https://github.com/husk007/vcmi/actions/runs/47441840469/artifacts/15900197447). Use owned data and two phones; real gameplay and interrupted/rejected join remain unverified.
3. M5: [Windows CI #47358599968](https://github.com/husk007/vcmi/actions/runs/47358599968) passed on `cb482c8`: actual MSVC build, 100 passed/0 failed/1 skipped, both generated-map tests passed. [Windows kit](https://github.com/husk007/vcmi/actions/runs/47358599968/artifacts/15856671899), [map](https://github.com/husk007/vcmi/actions/runs/47358599968/artifacts/15855853358), [reports](https://github.com/husk007/vcmi/actions/runs/47358599968/artifacts/15855169010); [Linux map](https://github.com/husk007/vcmi/actions/runs/47347822301/artifacts/15852323048). Use the same map on both devices. [Tools CI #47380595640](https://github.com/husk007/vcmi/actions/runs/47380595640): 29 Python tests passed; [updated Android fixture](https://github.com/husk007/vcmi/actions/runs/47380595640/artifacts/15864125536). M3/M4: real independent-server test retries an interrupted second root without retransferring the verified first root; mandatory Linux XML evidence passed (CI #47391530026).
4. M2/M5: TCP reconnect TEST_PASS #47413227706; gameplay loss skips leave packet; registered lobby loss clears stale transport and restores personal preset (Linux #47433236045, 110/110). Android BUILD_PASS #47441840469. [Tools CI #47449531640](https://github.com/husk007/vcmi/actions/runs/47449531640): 29 tests passed, including loss-active/loss-restored capture; [updated tools](https://github.com/husk007/vcmi/actions/runs/47449531640/artifacts/15901479443). New direct-LAN disconnect visitor closes all dialogs through the actual lobby in one operation, never pops an unrelated menu on duplicate notice. Automated licensed SDL acceptance now exposes --lobby-only for the existing live host-loss test; verify modal closure on real clients. New build and GUI evidence pending.

## Evidence/reporting discipline

- `CODE_ONLY`: code/fixture committed, full build/test unavailable.
- `BUILD_PASS`: full project compiled in a named environment, with commit and run URL.
- `TEST_PASS`: committed `LanModSyncTest.*` executed under actual `vcmitest`.
- `LAN_PASS`: actual two-client join/play/restore verified with proof.
- No empty status-only commits. Do not mark M0–M5 or related L0–L4 checkboxes as complete without the matching evidence.

