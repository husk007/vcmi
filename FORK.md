# husk007/vcmi: differences from upstream VCMI

This fork of [vcmi/vcmi](https://github.com/vcmi/vcmi) adds LAN mod synchronization: a guest joins a LAN game whose host uses other mods, without installing or toggling mods by hand. The fork also contains planning documents for a browser client and a PlayStation 4 port; neither has code yet.

The rest of the engine is upstream VCMI. Report bugs that also occur in upstream VCMI to upstream, not to this fork.

## Base and branches

- Upstream base: `develop` at `610c3cbe` (2026-10-22, "Merge pull request #8029 from IvanSavenko/build_manifest").
- `develop` of the fork: the upstream base plus the LAN work merged by PR #1.
- `ccr-acf01786-wxedmj`: current work, PR #2 against the fork's `develop`.
- `feature/lan-mod-sync-and-web-roadmap`: the original LAN branch, merged by PR #1.

The diff against the upstream base is about 71 files, 12,400 added lines, of which about 5,600 are the `LanModSyncTest` suite. The version string is unchanged (`1.8.0`), so a fork build reports the same version as an upstream daily build.

## Features

### LAN mod synchronization

Both devices need a fork build; an upstream client or host keeps the upstream behavior.

| Step | What happens |
| --- | --- |
| Discovery | The guest's UDP probe carries `;lanModSync=preview`. A fork host answers with the same suffix; an upstream host ignores it and replies as before. The server list marks such hosts with "LAN mod preview". |
| Host packages | When a host starts listening for LAN players, it packs every active root mod installed in `userData/Mods` into `userData/lan-mod-shares/<root>.zip` on a background thread. An unchanged mod is not packed again. |
| Preview | Before joining, the guest sees the host's version, players and mods. For each mod it shows the status and action: enable or disable for this game, use the verified cache, download from the host, or manual setup. |
| Download | Prepare host mods downloads the missing roots in 64 KiB chunks after a consent dialog. Each archive is verified with SHA-256, stored in a persistent cache and unpacked into a LAN-only staging folder. |
| Temporary preset | The guest's complete mod preset, including submod flags, is saved to a recovery journal. The game switches to a temporary `__vcmi_lan_session` preset with the host's mods. |
| Relaunch | The client restarts with a one-shot `--lan-relaunch-token`, mounts the staged mods and rejoins the same room automatically. On Android a helper activity restarts the app. |
| Restore | Leaving the game, a lost connection or a crash restores the original preset; a crash is recovered at the next start. Downloaded packages stay in the cache, so the next game with the same host transfers nothing. |

Safety rules:

- Original Heroes III data is never sent. The host refuses to pack a mod that contains `.lod`, `.snd`, `.vid`, `.exe`, `.iso` or `.cab` files.
- A downloaded mod never replaces a mod the guest installed; a staged root is not mounted when the same root is installed.
- Archives are checked for size, number of entries, unsafe paths, links and duplicate names before unpacking. Limits: 2 GiB per archive, 2 GiB unpacked, 256 MiB per file, 65535 entries.
- Only a player registered in the host's lobby can request archive bytes.

Details: [docs/developers/Lan_Mod_Synchronization.md](docs/developers/Lan_Mod_Synchronization.md). Player summary: "LAN mod synchronization" in [docs/players/Game_Mechanics.md](docs/players/Game_Mechanics.md).

### Other changes

- Interface scaling: `getSupportedScalingRange` keeps the maximum at or above the minimum when the renderer reports a too small size. Previously `std::clamp` returned 0 and the hardware cursor terminated the client with "invalid scaling dimensions!" (`clientsdl2` and `clientsdl3` `ScreenHandler.cpp`).
- Logging: the client keeps the log of the previous run as `VCMI_Client_log_previous.txt`, which the launcher log export includes; received network heartbeats are traced.

## Compatibility

| Area | Effect |
| --- | --- |
| Network protocol | New lobby packets with IDs 273–276 (`LobbyQueryModSync`, `LobbyModSyncPreview`, `LobbyQueryLanModArchiveChunk`, `LobbyLanModArchiveChunk`). They are sent only after both sides advertised the capability over UDP. Existing packets are unchanged. |
| Upstream clients and hosts | A fork guest and an upstream host, or the reverse, use the upstream preview and join. |
| Saved games | No change to saved game data. |
| Mods | No change to the mod format. |
| Settings | New `server.lanModSharing` (default `true`) in `config/schemas/settings.json`. |
| Mod settings | `modSettings.json` can contain a `lanSession` object and the `__vcmi_lan_session` preset while a LAN game is prepared or running. |
| Command line | New client option `--lan-relaunch-token`, used only by the controlled relaunch. |

## Files the fork creates

| Location | Content |
| --- | --- |
| `userData/lan-mod-shares/` | Host: `<root>.zip` and `<root>.source` (file list used to detect changes) |
| `userData/lan-mod-archives/` | Guest: verified archives by root and SHA-256; `approved-offers/` remembers approved hosts |
| `userData/lan-mod-staged/` | Guest: unpacked host mods, mounted only during a LAN game |
| `userCachePath/lan-mod-incoming/` | Guest: partial downloads, removed after verification or failure |
| `config/modSettings.json.lan-recovery.json` | Copy of the original preset while a LAN game is prepared |
| `VCMI_Client_log_previous.txt` | Log of the previous client run |

Removing `lan-mod-shares`, `lan-mod-archives` and `lan-mod-staged` is safe when no LAN game is running; they are rebuilt or downloaded again when needed.

## Platform support

| Platform | Status |
| --- | --- |
| Linux | Builds; automated tests and a graphical test with licensed data pass |
| Android | Builds; on two phones the host packed its mods, the guest downloaded, relaunched, rejoined and started the game |
| Windows | Builds; not tested on a device |
| macOS (Apple Silicon) | Builds; not tested |
| macOS (Intel), iOS | Do not build: the LAN code uses `std::filesystem`, which their deployment targets lack. iOS has no relaunch path, so it would keep the manual flow |

## Code changes by area

New files:

- `lib/modding/`: `LanHostModPublisher.h`, `LanHostArchiveTransfer.h`, `LanModArchiveCache.h`, `LanModPackageStage.h`, `ModArchiveDigest.h` (SHA-256), `AtomicModSettings.h`, `LanModRecoveryJournal.h`, `LanRejoinTarget.h`, `LanRelaunchToken.h`, `LanRelaunchTokenFormat.h`, `LanRelaunchSupport.h`.
- `lib/network/NetworkDiscoveryProtocol.h`: UDP capability probe and reply.
- `clientapp/LanRelaunchProcess.h`: relaunch on desktop (process spawn, AppImage aware) and Android (JNI).
- `android/.../ActivityLanRelaunch.java`: restarts the Android app after a preset change.
- `utils/lan_mod_share.py`: publishes a mod archive by hand; `utils/lan_gui_acceptance.py`: graphical acceptance test with the owner's game data.
- `test/modding/LanModSyncTest.cpp`: about 105 tests; `test/map/TinyH3MBuilderTest.cpp`: builds a three-player test map.

Changed upstream files:

- `lib/modding/ModManager`, `CModHandler`, `ModVerificationInfo`: temporary preset, recovery, sync plan, host manifest.
- `lib/GameLibrary`, `lib/filesystem/Filesystem.cpp`, `lib/filesystem/CZipLoader`: mount staged mods on a controlled relaunch; bounded ZIP listing and extraction.
- `lib/network/NetworkDiscovery`, `NetworkInterface.h`, `NetworkConnection.cpp`: capability in discovery; heartbeat trace.
- `lib/networkPacks/PacksForLobby.h`, `lib/serializer/RegisterTypes.h`: new lobby packets.
- `server/CVCMIServer`, `server/NetPacksLobbyServer.cpp`: opt-in preview, archive chunks for registered guests, player capacity check, host publishing thread.
- `client/CServerHandler`, `client/NetPacksLobbyClient.cpp`, `client/globalLobby/GlobalLobbyRoomWindow`: preview, download, relaunch and restore.
- `client/mainmenu/CMainMenu`, `CHighScoreScreen`: LAN server list, automatic rejoin, restart with personal mods after leaving.
- `clientapp/EntryPoint.cpp`: relaunch token, rejoin, previous log.
- `android/AndroidManifest.xml`, `NativeMethods.java`, `VcmiSDLActivity.java`: Android relaunch.
- `Mods/vcmi/Content/config/translations/english.json`, `polish.json`: 21 new texts.

## Build and CI

- `.github/workflows/lan-mod-sync-validation.yml`: fork-only. Builds Linux client, server and `vcmitest`, starts a standalone host and runs `LanModSyncTest.*`. It runs on `workflow_dispatch` or when it or `.github/lan-mod-sync-validation-trigger.txt` changes on the feature branch.
- `.github/workflows/github.yml`: the build matrix uses `fail-fast: false`, so a failing iOS build does not cancel the Windows, Linux and Android packages. This is a fork-only change.
- The full upstream CI builds with `-Werror`; the fork builds cleanly with it on GCC and Clang.
- Android packages are signed with the public daily key and install as "VCMI daily" next to a store VCMI. They have their own data folder, so game data and mods are imported separately.

## Known issues

- On two Android phones the guest stopped receiving packets after the game started, without a disconnection on either side. Under investigation; see `RUNNER_STATUS.md`.
- A client can make the server terminate by sending identifiers of a mod that the host does not load, for example in `LobbySetMap`.
- iOS and macOS on Intel do not build.
- Cancelling the join screen after a relaunch on Android shows a restart message instead of restarting (`CSimpleJoinScreen::leaveScreen`).
- Packing a large mod takes time on a phone; guests see it as "manual setup required" until its archive is ready.

## Fork-only files

These files describe the fork's work process and are not intended for upstream: `FORK.md`, the fork note in `docs/Readme.md`, `ROADMAP.md`, `RUNNER.md`, `RUNNER_STATUS.md`, the "Fork workstreams" section of `AGENTS.md`, `.github/workflows/lan-mod-sync-validation.yml`, `.github/lan-mod-sync-validation-trigger.txt` and the `fail-fast` change in `.github/workflows/github.yml`.

## Upstream contribution

Before proposing the feature upstream, the plan is to discuss it on the VCMI Discord, port the LAN code to `boost::filesystem`, and split it into smaller pull requests: the scaling fix, discovery and preview, temporary preset with relaunch, and archive cache with transfer. Upstream accepts pull requests only from contributors who understand and can explain the code; see "Use of AI" in [CONTRIBUTING.md](CONTRIBUTING.md).

## Updating from upstream

```sh
git remote add upstream https://github.com/vcmi/vcmi.git
git fetch upstream
git merge upstream/develop
```

Conflicts are most likely in `client/CServerHandler.cpp`, `lib/modding/ModManager.cpp`, `client/mainmenu/CMainMenu.cpp` and `clientapp/EntryPoint.cpp`. After a merge, run `LanModSyncTest.*` and the full `vcmitest`.

## License

The fork keeps the upstream licenses: GPL version 2 or later for code and CC-BY-SA 4.0 for VCMI assets. Heroes III data is not part of the fork and is never distributed by it.
