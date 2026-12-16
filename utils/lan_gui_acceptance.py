#!/usr/bin/env python3
"""Run the opt-in two-desktop-client LAN test using the owner's local Heroes III assets.

Links to the owner's assets on Linux; copies them locally for manual Windows tests.
All mod settings, generated fixture mods,
downloaded archives, cache and logs live in a disposable workspace.
"""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path, PurePosixPath
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
import zipfile


def write_fixture_mods(user_data: Path):
    mods = user_data / "Mods"
    first = mods / "lan-ci-fixture"
    second = mods / "lan-ci-extra"
    (first / "assets").mkdir(parents=True)
    (second / "assets").mkdir(parents=True)
    (second / "Mods" / "units").mkdir(parents=True)
    mod_definitions = (
        (first / "mod.json", "LAN CI installed-only fixture", "1.0"),
        (second / "mod.json", "LAN CI second gameplay fixture", "2.0"),
        (second / "Mods" / "units" / "mod.json", "LAN CI second mod units", "2.0"),
    )
    for path, name, version in mod_definitions:
        path.write_text(json.dumps({
            "name": name, "author": "VCMI LAN integration tests",
            "version": version, "modType": "Mechanics", "keepDisabled": True, "settings": {}
        }), encoding="utf-8")
    # The real server must transfer several chunks, not a tiny trivial ZIP.
    payload = b"".join(hashlib.sha256(f"vcmi-lan-fixture-{i}".encode()).digest() for i in range(2200))
    (first / "assets" / "payload.bin").write_bytes(payload)
    (second / "assets" / "payload.bin").write_bytes(payload)


def stage_fixture(assets: Path, workspace: Path, *, copy_game_assets=False) -> tuple[Path, Path]:
    assets = assets.expanduser().resolve(strict=True)
    if not assets.is_dir():
        raise ValueError("assets must be an existing VCMI user-data directory")
    source_dirs = {p.name.lower(): p for p in assets.iterdir() if p.is_dir()}
    game_data = source_dirs.get("data")
    if game_data is None or not any(p.suffix.lower() == ".lod" for p in game_data.iterdir() if p.is_file()):
        raise ValueError("assets must contain Data/ with the owner's original Heroes III .lod archives")
    if workspace.exists():
        raise ValueError("workspace must not already exist")
    user_data = workspace / "share" / "vcmi"
    user_data.mkdir(parents=True)
    # Use only owned game resources, not personal Mods, Saves or configuration.
    for name in ("data", "maps", "mp3", "video", "music"):
        source = source_dirs.get(name)
        if source:
            destination = user_data / source.name
            if copy_game_assets:
                shutil.copytree(source, destination)
            else:
                destination.symlink_to(source, target_is_directory=True)

    write_fixture_mods(user_data)

    host_config = workspace / "config"
    settings = host_config / "vcmi" / "modSettings.json"
    settings.parent.mkdir(parents=True)
    settings.write_text(json.dumps({
        "activePreset": "default",
        "presets": {"default": {
            "mods": ["vcmi", "lan-ci-fixture", "lan-ci-extra"],
            "settings": {"lan-ci-extra": {"units": True}}
        }}
    }), encoding="utf-8")
    return user_data, host_config


def owned_map_resource(assets: Path, requested: str) -> str:
    """Resolve an optional game-start map only from linked owner assets."""
    name = PurePosixPath(requested)
    parts = name.parts
    if not parts or name.is_absolute() or chr(92) in requested or ":" in requested or ".." in parts:
        raise ValueError("start map must be a relative file under the owner's Maps directory")
    if parts[0].lower() == "maps":
        parts = parts[1:]
    if not parts or PurePosixPath(parts[-1]).suffix.lower() not in (".h3m", ".vmap"):
        raise ValueError("start map must name an owned .h3m or .vmap file")
    maps = next((p for p in assets.expanduser().resolve(strict=True).iterdir()
                 if p.is_dir() and p.name.lower() == "maps"), None)
    if maps is None:
        raise ValueError("start map requires the owner's Maps directory")
    root = maps.resolve(strict=True)
    selected = maps.joinpath(*parts).resolve(strict=True)
    if not selected.is_relative_to(root) or not selected.is_file():
        raise ValueError("start map must be inside the owner's Maps directory")
    return "Maps/" + "/".join(parts)



def generate_synthetic_start_map(binaries: Path, user_data: Path, workspace: Path,
                                 env: dict[str, str]) -> str:
    """Build the existing three-human LAN map into the disposable game directory.

    If the owner's Maps directory was linked by stage_fixture, remove only the
    sandbox symlink. Never write generated data into the owner's installation.
    """
    maps = user_data / "Maps"
    if maps.is_symlink():
        maps.unlink()
    maps.mkdir(parents=True, exist_ok=True)
    cache = workspace / "generated-map-cache"
    # vcmitest initializes settings.json even when only generating a map.
    # Keep that config separate from the real host publication approvals.
    map_env = dict(env, XDG_CACHE_HOME=str(cache),
                   XDG_CONFIG_HOME=str(workspace / "generated-map-config"))
    report = workspace / "generated-map.log"
    with report.open("w", encoding="utf-8") as output:
        subprocess.run([
            str(binaries / "vcmitest"),
            "--gtest_filter=TinyH3MBuilderTest.ThreeHumanLanStartMap",
            "--gtest_color=no"
        ], cwd=binaries, env=map_env, stdout=output,
           stderr=subprocess.STDOUT, timeout=120, check=True)
    generated = list(cache.rglob("LanThreeHumanStartMap.h3m"))
    if len(generated) != 1 or not generated[0].is_file() or generated[0].stat().st_size == 0:
        raise ValueError(f"vcmitest did not generate the three-player LAN map; inspect {report}")
    shutil.copyfile(generated[0], maps / "LanThreeHumanStartMap.h3m")
    return "Maps/LanThreeHumanStartMap.h3m"


def stage_host_runtime(binaries: Path, user_data: Path, host_config: Path,
                       workspace: Path) -> Path:
    """Match vcmitest's entity library in the real host, without sharing guest data.

    The test executable always loads vcmi-test. The standalone host must resolve
    the same entity IDs when it serializes gameplay state to the GUI guests.
    Publish the two generated LAN packages before calling this function: the
    test library is local fixture data, not a third transferable LAN mod.
    """
    test_mod = binaries / "test" / "testdata" / "vcmi-test"
    if not (test_mod / "mod.json").is_file():
        raise ValueError("build bin/ needs staged test/testdata/vcmi-test for LAN gameplay")
    host_data = workspace / "host-share" / "vcmi"
    host_data.mkdir(parents=True)
    shutil.copytree(user_data / "Mods", host_data / "Mods")
    shutil.copytree(test_mod, host_data / "Mods" / "vcmi-test")
    shutil.copytree(user_data / "lan-mod-shares", host_data / "lan-mod-shares")
    for entry in user_data.iterdir():
        if entry.is_dir() and entry.name.lower() in ("data", "maps", "mp3", "video", "music"):
            (host_data / entry.name).symlink_to(entry.resolve(), target_is_directory=True)
    settings_path = host_config / "vcmi" / "modSettings.json"
    settings = json.loads(settings_path.read_text(encoding="utf-8"))
    settings["presets"][settings["activePreset"]]["mods"].append("vcmi-test")
    settings_path.write_text(json.dumps(settings), encoding="utf-8")
    return host_data


def prepare_native_host_share(host_data: Path, host_config: Path):
    """Keep the first Python ZIP, but require the real server to publish the second."""
    shares = host_data / "lan-mod-shares"
    native = shares / "lan-ci-extra.zip"
    if native.is_symlink() or not native.is_file():
        raise ValueError("isolated host must have the generated second fixture ZIP")
    settings = host_config / "vcmi" / "settings.json"
    if settings.exists() or settings.is_symlink():
        raise ValueError("native publication requires a fresh isolated host configuration")
    native.unlink()
    with settings.open("x", encoding="utf-8") as target:
        json.dump({"server": {"lanShareApprovedRoots": ["lan-ci-extra"]}}, target)


def native_host_archive_digest(host_data: Path) -> str:
    archive = host_data / "lan-mod-shares" / "lan-ci-extra.zip"
    if archive.is_symlink() or not archive.is_file() or archive.stat().st_size <= 65536:
        raise ValueError("native host did not publish the second multi-chunk fixture ZIP")
    return hashlib.sha256(archive.read_bytes()).hexdigest()


def verify_native_host_payload(host_data: Path, host_log: str, digest: str):
    """Require actual transfer of the native ZIP, not just its existence."""
    if native_host_archive_digest(host_data) != digest:
        raise ValueError("native host ZIP changed during GUI acceptance")
    offers = re.findall(r"LAN archive offer: root=lan-ci-extra sha256=([0-9a-f]{64})(?![0-9a-f])", host_log)
    chunks = re.findall(r"LAN archive payload: root=lan-ci-extra sha256=([0-9a-f]{64}) bytes=([0-9]+)", host_log)
    if digest not in offers or not any(root_digest == digest and 0 < int(size) <= 65536
                                      for root_digest, size in chunks):
        raise ValueError("no verified payload from the native host ZIP")


REQUIRED_GUI_TESTS = (
    "LanModSyncTest.RealDesktopClientProcessesResumeInstalledModThenRecoverAfterCrash",
    "LanModSyncTest.RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview",
    "LanModSyncTest.RealDesktopClientMountsCachedHostZipThenRecoversPersonalPreset",
)


def required_gui_tests_passed(log: str) -> bool:
    """A green exit code is insufficient when mandatory GoogleTests were skipped."""
    passed = set()
    prefix = "[       OK ] "
    for line in log.splitlines():
        if line.startswith(prefix):
            test_name = line[len(prefix):].split(" ", 1)[0]
            if test_name in REQUIRED_GUI_TESTS:
                passed.add(test_name)
    return len(passed) == len(REQUIRED_GUI_TESTS)


# An OK line alone does not establish that the generated-map GUI branch ran.
# These properties are emitted by the real independent-host GoogleTest only
# after the corresponding gameplay, transfer and rollback assertions.
REQUIRED_GUI_MATCH_PROPERTIES = frozenset({
    "guiFirstAndRepeatArchivePayload",
    "guiInstalledOnlyJoinZeroPayload",
    "guiInstalledOnlyFreshPreview",
    "guiInstalledOnlyManualRefresh",
    "guiFullRoomInstalledOnlyPlanRefresh",
    "guiInstalledOnlyCapacityRaceExplicitJoin",
    "guiDirectCapacityRaceExplicitJoin",
    "guiUnapprovedArchiveManualRefresh",
    "guiStaleArchiveConsentRefresh",
    "guiArchiveTrustDeclineThenRetry",
    "guiStoppedArchivePreviewRetry",
    "guiCancelledPreviewPersonalReload",
    "guiChangedGameplayContentPersonalReload",
    "guiInactiveContentMismatchBeforeRelaunch",
    "guiFullRoomRejoinPersonalReload",
    "guiFullRoomRecoveredProfileExplicitJoin",
    "guiRefusedPreviewPersonalReload",
    "guiRefusedProfileExplicitJoin",
    "guiApprovedCachedFreshPreview",
    "guiInstalledOnlyArchiveWithdrawalZeroPayload",
    "guiRejectedOfferThenExplicitJoin",
    "guiDownloadedGuestCompletedMatch",
    "guiBothGuestsReloadedPersonalResourcesAfterMatch",
    "guiPreparedArchivesFreshPreview",
    "guiNoArchivePayloadDuringMatch",
    "guiBothGuestsRecoveredRejectedStart",
    "guiBothGuestsFinishedLoadingBeforeGameplay",
    "guiBothGuestsAppliedHostMovement",
    "guiBothGuestsAppliedSecondDayMovement",
    "guiRepeatSimultaneousTurns",
    "guiRepeatTimedWaitingGuests",
})


FRESH_GUI_MATCH_PROPERTIES = (REQUIRED_GUI_MATCH_PROPERTIES
                              - {"guiFirstAndRepeatArchivePayload", "guiApprovedCachedFreshPreview",
                                 "guiInstalledOnlyArchiveWithdrawalZeroPayload", "guiRejectedOfferThenExplicitJoin",
                                 "guiArchiveTrustDeclineThenRetry", "guiStoppedArchivePreviewRetry", "guiCancelledPreviewPersonalReload",
                                 "guiStaleArchiveConsentRefresh", "guiChangedGameplayContentPersonalReload",
                                 "guiInactiveContentMismatchBeforeRelaunch", "guiFullRoomRejoinPersonalReload",
                                 "guiFullRoomInstalledOnlyPlanRefresh", "guiInstalledOnlyCapacityRaceExplicitJoin",
                                 "guiDirectCapacityRaceExplicitJoin",
                                 "guiFullRoomRecoveredProfileExplicitJoin",
                                 "guiRefusedPreviewPersonalReload", "guiRefusedProfileExplicitJoin",
                                 "guiRepeatSimultaneousTurns", "guiRepeatTimedWaitingGuests"}
                              | {"guiFreshArchivePayload", "guiFreshDownloadCompletedMatch",
                                 "guiFreshInstalledOnlyDirectJoin", "guiFreshArchiveCapacityPauseManualJoin",
                                 "guiFreshArchiveCapacityChangedBeforeConsent",
                                 "guiFullRoomPrepareOnlyRefresh", "guiFullRoomStoppedPrepareOnlyRetry"})


def required_gui_match_properties(*, fresh_match=False, interruption=None):
    if fresh_match and interruption not in (None, "abrupt"):
        raise ValueError("first-download interruption requires abrupt host loss")
    required = FRESH_GUI_MATCH_PROPERTIES if fresh_match else REQUIRED_GUI_MATCH_PROPERTIES
    if interruption is not None:
        marker = {"silent": "guiSilentHostLossPersonalReload",
                  "abrupt": "guiAbruptHostLossPersonalReload"}[interruption]
        required = (required - {"guiDownloadedGuestCompletedMatch",
                                "guiBothGuestsReloadedPersonalResourcesAfterMatch",
                                "guiNoArchivePayloadDuringMatch", "guiRepeatSimultaneousTurns",
                                "guiRepeatTimedWaitingGuests"}) | {marker}
        if fresh_match:
            required = (required - {"guiFreshDownloadCompletedMatch"}) | {
                "guiFreshDownloadHostLossPersonalReload", "guiFreshDownloadHostLossRejoinedZeroPayload", "guiFreshDownloadHostLossReplacementMatchCompleted"}
        elif interruption == "abrupt":
            required = required | {"guiRepeatHostLossRejoinedZeroPayload",
                                   "guiRepeatHostLossReplacementMatchCompleted"}
    return required


def missing_gui_match_evidence(report: Path, *, fresh_match=False, interruption=None) -> set[str]:
    required = required_gui_match_properties(fresh_match=fresh_match, interruption=interruption)
    try:
        root = ET.parse(report).getroot()
    except (OSError, ET.ParseError):
        return set(required)
    cases = [case for case in root.iter("testcase")
             if case.get("classname") == "LanModSyncTest"
             and case.get("name") == "RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview"]
    if len(cases) != 1:
        return set(required)
    case = cases[0]
    if any(case.find(tag) is not None for tag in ("failure", "error", "skipped")):
        return set(required)
    passed = {prop.get("name") for prop in case.findall("./properties/property")
              if prop.get("value") == "passed"}
    return required - passed


def write_gui_match_evidence(report: Path, log: str, output: Path, *, fresh_match=False,
                             interruption=None, native_host_digest=None):
    """Export only fixed test identifiers and verified properties, never raw logs or assets."""
    required = required_gui_match_properties(fresh_match=fresh_match, interruption=interruption)
    if not required_gui_tests_passed(log) or missing_gui_match_evidence(
            report, fresh_match=fresh_match, interruption=interruption):
        raise ValueError("cannot export incomplete GUI match evidence")
    mode = {"silent": "silent-host-loss", "abrupt": "abrupt-host-loss"}.get(interruption)
    if fresh_match and interruption == "abrupt":
        mode = "first-download-host-loss"
    evidence = {
        "schema": 1,
        "mode": mode or ("fresh-match" if fresh_match else "repeat-cache"),
        "topology": "same-machine SDL clients",
        "separate_device_lan_verified": False,
        "passed_tests": sorted(REQUIRED_GUI_TESTS),
        "passed_properties": sorted(required),
    }
    if native_host_digest is not None:
        if not re.fullmatch(r"[0-9a-f]{64}", native_host_digest):
            raise ValueError("invalid native host digest")
        evidence["native_host_archive_sha256"] = native_host_digest
    with output.open("x", encoding="utf-8") as target:
        json.dump(evidence, target, indent=2)
        target.write("\n")


def acceptance_environment(workspace: Path, host_config: Path) -> dict[str, str]:
    """Run only against isolated paths, checking actual mod loading with licensed data."""
    env = os.environ.copy()
    env.pop("VCMI_LAN_TEST_START_MAP", None)
    env.pop("VCMI_LAN_TEST_SILENT_HOST_PID", None)
    env.pop("VCMI_LAN_TEST_GUI_HOST_PID", None)
    env.pop("VCMI_LAN_TEST_DROP_HOST_PID", None)
    env.pop("VCMI_LAN_TEST_GUI_FRESH_MATCH", None)
    env.pop("VCMI_LAN_TEST_GUI_REPLACEMENT_HOST_DATA", None)
    env.pop("VCMI_LAN_TEST_GUI_REPLACEMENT_HOST_CONFIG", None)
    env.update({
        "XDG_CONFIG_HOME": str(host_config),
        "XDG_DATA_HOME": str(workspace / "share"),
        "XDG_CACHE_HOME": str(workspace / "cache"),
        "VCMI_LAN_TEST_SERVER_HOST": "127.0.0.1",
        "VCMI_LAN_TEST_REQUIRED_MOD": "lan-ci-fixture",
        "VCMI_LAN_TEST_SECOND_MOD": "lan-ci-extra",
        "VCMI_LAN_TEST_SECOND_SUBMOD": "lan-ci-extra.units",
        "VCMI_LAN_TEST_GUI_CLIENT": "1",
        "VCMI_LAN_TEST_GUI_WORKSPACE": str(workspace / "gui-clients"),
        "VCMI_LAN_TEST_HOST_LOG": str(workspace / "host-cache" / "vcmi" / "VCMI_Server_log.txt"),
        "VCMI_LAN_TEST_COMPLETE_H3_DATA": "1",
        "VCMI_LAN_TEST_SHARE_REFRESH": "1",
        "SDL_AUDIODRIVER": "dummy",
    })
    return env


def select_gui_start_map(binaries: Path, user_data: Path, workspace: Path,
                         env: dict[str, str], assets: Path, *, lobby_only=False,
                         start_map=None) -> str | None:
    if lobby_only:
        if start_map:
            raise ValueError("lobby-only acceptance cannot start a map")
        return None
    if start_map:
        return owned_map_resource(assets, start_map)
    return generate_synthetic_start_map(binaries, user_data, workspace, env)


def run(args: argparse.Namespace) -> int:
    binaries = args.bin_dir.expanduser().resolve(strict=True)
    for name in ("vcmitest", "vcmiserver", "vcmiclient"):
        exe = binaries / name
        if not exe.is_file() or not os.access(exe, os.X_OK):
            raise ValueError(f"missing built executable: {exe}")
    if not (binaries / "config" / "filesystem.json").is_file() or not (binaries / "Mods").is_dir():
        raise ValueError("build bin/ needs staged VCMI config/ and Mods/ runtime assets")
    xvfb = shutil.which("xvfb-run")
    if not xvfb or not shutil.which("xdotool"):
        raise ValueError("install xvfb, xauth and xdotool to run the real SDL consent and LAN tests")

    if args.match_evidence and (args.match_evidence.exists() or args.match_evidence.is_symlink()):
        raise ValueError("match evidence output already exists")
    workspace = Path(tempfile.mkdtemp(prefix="vcmi-lan-gui-"))
    # stage_fixture intentionally requires a fresh path.
    workspace.rmdir()
    success = False
    try:
        user_data, host_config = stage_fixture(args.assets_dir, workspace)
        env = acceptance_environment(workspace, host_config)
        if args.fresh_match:
            env["VCMI_LAN_TEST_GUI_FRESH_MATCH"] = "1"
        # No map is intentional for the live lobby-loss/rollback fixture.
        # The default still exercises the generated playable three-human map.
        resource = select_gui_start_map(binaries, user_data, workspace, env, args.assets_dir,
                                        lobby_only=args.lobby_only, start_map=args.start_map)
        if resource:
            env["VCMI_LAN_TEST_START_MAP"] = resource
        publisher = Path(__file__).with_name("lan_mod_share.py")
        subprocess.run([
            sys.executable, str(publisher), "--active-from-settings",
            str(host_config / "vcmi" / "modSettings.json"),
            "--user-data", str(user_data), "--confirm-redistributable"
        ], env=env, cwd=binaries, check=True)
        for mod in ("lan-ci-fixture", "lan-ci-extra"):
            if (user_data / "lan-mod-shares" / (mod + ".zip")).stat().st_size <= 65536:
                raise ValueError(f"host ZIP for {mod} is too small for the multi-chunk test")
        host_data = stage_host_runtime(binaries, user_data, host_config, workspace)
        prepare_native_host_share(host_data, host_config)
        # Keep the live host and the test runner on distinct data/config/cache
        # roots, including the share directory modified by the refresh test.
        host_env = dict(env, XDG_DATA_HOME=str(host_data.parent),
                        XDG_CACHE_HOME=str(workspace / "host-cache"))
        env["XDG_CONFIG_HOME"] = str(workspace / "test-config")
        env["VCMI_LAN_TEST_HOST_SHARE_DIR"] = str(host_data / "lan-mod-shares")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        env["VCMI_LAN_TEST_SERVER_PORT"] = str(port)
        server_log = workspace / "server.log"
        test_log = workspace / "vcmitest.log"
        test_xml = workspace / "vcmitest.xml"
        with server_log.open("w", encoding="utf-8") as server_out:
            server = subprocess.Popen(
                [str(binaries / "vcmiserver"), "--port", str(port)],
                cwd=binaries, env=host_env, stdout=server_out, stderr=subprocess.STDOUT)
            try:
                time.sleep(10)  # Avoid probing an empty lobby: it may shut down the server.
                if server.poll() is not None:
                    raise RuntimeError(f"vcmiserver exited early; inspect {server_log}")
                # Do not open a readiness TCP connection: an empty lobby can exit.
                native_archive = host_data / "lan-mod-shares" / "lan-ci-extra.zip"
                deadline = time.monotonic() + 60
                while not native_archive.exists() and server.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.25)
                if server.poll() is not None:
                    raise RuntimeError(f"vcmiserver exited during native publication; inspect {server_log}")
                native_digest = native_host_archive_digest(host_data)
                env["VCMI_LAN_TEST_GUI_HOST_PID"] = str(server.pid)
                if args.silent_host:
                    env["VCMI_LAN_TEST_SILENT_HOST_PID"] = str(server.pid)
                if args.drop_host:
                    env["VCMI_LAN_TEST_DROP_HOST_PID"] = str(server.pid)
                    env["VCMI_LAN_TEST_GUI_REPLACEMENT_HOST_DATA"] = host_env["XDG_DATA_HOME"]
                    env["VCMI_LAN_TEST_GUI_REPLACEMENT_HOST_CONFIG"] = host_env["XDG_CONFIG_HOME"]
                with test_log.open("w", encoding="utf-8") as test_out:
                    completed = subprocess.run([
                        xvfb, "--auto-servernum", "--server-args=-screen 0 1280x720x24",
                        str(binaries / "vcmitest"), "--gtest_filter=LanModSyncTest.*",
                        "--gtest_color=no", f"--gtest_output=xml:{test_xml}"
                    ], cwd=binaries, env=env, stdout=test_out,
                       stderr=subprocess.STDOUT, timeout=args.timeout)
                # GoogleTest may exit 0 after skipping required tests. Do not
                # report two GUI clients or real mod loading without both OK lines.
                log_text = test_log.read_text(encoding="utf-8", errors="replace")
                required_pass = required_gui_tests_passed(log_text)
                missing = set()
                interruption = "abrupt" if args.drop_host else ("silent" if args.silent_host else None)
                if not args.lobby_only and not args.start_map:
                    missing = missing_gui_match_evidence(test_xml, fresh_match=args.fresh_match,
                                                         interruption=interruption)
                host_dropped = not args.drop_host or server.poll() == -signal.SIGKILL
                # The silent-host XML marker checks liveness during recovery.
                # vcmitest resumes the process afterwards, so it may exit normally.
                passed = completed.returncode == 0 and required_pass and not missing and host_dropped
                if not host_dropped:
                    print("Isolated host did not terminate with the expected injected SIGKILL", file=sys.stderr)
                if passed and not (args.lobby_only or args.start_map):
                    host_log = Path(env["VCMI_LAN_TEST_HOST_LOG"]).read_text(encoding="utf-8", errors="replace")
                    verify_native_host_payload(host_data, host_log, native_digest)
                if passed and args.match_evidence:
                    write_gui_match_evidence(test_xml, log_text, args.match_evidence,
                                             fresh_match=args.fresh_match, interruption=interruption,
                                             native_host_digest=native_digest)
                success = passed
                if missing:
                    print("Missing generated-map GUI match evidence: " + ", ".join(sorted(missing)),
                          file=sys.stderr)
                if not success:
                    print(f"LAN acceptance failed (vcmitest exit {completed.returncode}; "
                          f"required GUI tests passed: {required_pass}): {test_log}", file=sys.stderr)
                else:
                    print("Real vcmitest LAN fixtures passed, including both GUI lobby clients "
                          "and licensed-data mod-loading checks.")
                    if args.lobby_only:
                        print("Live host loss in the registered lobby and personal-preset rollback "
                              "were checked without starting gameplay.")
                        if args.silent_host:
                            print("The live guest recovered after a native TCP receive timeout while "
                                  "the isolated host remained alive.")
                    elif args.silent_host:
                        print("Both GUI guests completed their first turn, detected the silent "
                              "host, and restored and reloaded their own presets without closing the host.")
                    elif args.drop_host:
                        print("Both GUI guests completed their first turn, lost the isolated host "
                              "abruptly, and restored and reloaded their personal presets with zero extra payload.")
                        print("Both recovered guest profiles joined a replacement server, completed "
                              "another match and restored their own presets without archive payload.")
                    elif not args.start_map:
                        print("The generated three-player map completed a full match: both GUI "
                              "guests received defeat results and restored their own presets.")
                        if args.fresh_match:
                            print("The initial archive download guest played without an intervening "
                                  "crash or repeat join; no additional archive bytes during gameplay.")
                        print("This covers two desktop GUI processes on one machine; separate-device "
                              "LAN acceptance remains to be verified.")
                    else:
                        print("Custom-map mode verifies gameplay startup and disconnect, "
                              "not completion of a full match.")
                return 0 if success else (completed.returncode or 1)
            finally:
                if server.poll() is None:
                    # A cancelled-preview fixture can suspend the isolated host even
                    # without --silent-host. Resume it if vcmitest was interrupted.
                    server.send_signal(signal.SIGCONT)
                    server.terminate()
                    try:
                        server.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        server.kill()
                        server.wait()
    finally:
        if args.keep or not success:
            print(f"LAN test workspace (diagnostics and linked owned assets): {workspace}")
        else:
            shutil.rmtree(workspace)



def write_guest_fixture(data: Path, settings: Path, *, installed_only=False):
    # Neither the cache nor a controlled relaunch token is pre-populated.
    if not installed_only:
        shutil.rmtree(data / "Mods" / "lan-ci-extra")
    private = data / "Mods" / "lan-guest-private"
    private.mkdir()
    (private / "mod.json").write_text(json.dumps({
        "name": "LAN guest personal fixture", "version": "1.0",
        "author": "VCMI LAN integration tests", "modType": "Mechanics",
        "keepDisabled": True, "settings": {}
    }), encoding="utf-8")
    original = {
        "activePreset": "personal",
        "presets": {
            "personal": {
                "mods": ["vcmi", "core", "lan-guest-private"],
                "settings": {"lan-ci-extra": {"units": False}}
            },
            "alternate": {
                "mods": ["vcmi", "core", "lan-ci-fixture"],
                "settings": {}
            }
        }
    }
    private_submod = private / "Mods/units/mod.json"
    private_submod.parent.mkdir(parents=True)
    private_submod.write_text(json.dumps({
        "name": "LAN guest personal units", "version": "1.0",
        "author": "VCMI LAN integration tests", "modType": "Mechanics",
        "keepDisabled": True, "settings": {}
    }), encoding="utf-8")
    original["presets"]["personal"]["settings"]["lan-guest-private"] = {"units": True}
    original["presets"]["alternate"]["settings"]["lan-guest-private"] = {"units": False}
    settings.write_text(json.dumps(original), encoding="utf-8")


def manual_session(assets: Path, workspace: Path, role: str, *, existing_only=False,
                   fresh_only=False, installed_only=False, native_host_publication=False):
    """Prepare a persistent, isolated profile for a real player on a LAN device."""
    assets = assets.expanduser().resolve(strict=True)
    workspace = workspace.expanduser().resolve()
    if workspace == assets or workspace.is_relative_to(assets):
        raise ValueError("manual workspace must be outside the owned game directory")
    marker = workspace / "manual-session.json"
    baseline = workspace / "original-modSettings.json"
    identity = {"role": role, "assets": str(assets)}
    if installed_only:
        if role != "guest":
            raise ValueError("installed-only profile is a guest profile")
        identity["installed_only"] = True
    if native_host_publication:
        if role != "host":
            raise ValueError("native publication requires a host profile")
        identity["native_host_publication"] = True
    data = workspace / "share" / "vcmi"
    config = workspace / "config"
    settings = config / "vcmi" / "modSettings.json"
    if workspace.exists():
        if fresh_only:
            raise ValueError("first join requires a new workspace without a cache or staged preset")
        if not marker.is_file() or json.loads(marker.read_text(encoding="utf-8")) != identity:
            raise ValueError("workspace is not a matching manual LAN profile")
        if not settings.is_file() or not baseline.is_file():
            raise ValueError("manual profile is incomplete")
        return data, config, baseline
    if existing_only:
        raise ValueError("manual profile does not exist")
    data, config = stage_fixture(assets, workspace, copy_game_assets=os.name == "nt")
    if role == "guest":
        write_guest_fixture(data, settings, installed_only=installed_only)
    if role == "guest":
        (workspace / "original-installed-mods.json").write_text(
            json.dumps(installed_mod_hashes(data), indent=2), encoding="utf-8")
    baseline.write_bytes(settings.read_bytes())
    marker.write_text(json.dumps(identity), encoding="utf-8")
    return data, config, baseline


def stage_manual_acceptance_map(data: Path, source: Path) -> Path:
    """Stage the generated two-player map without writing into linked owned Maps."""
    source = source.expanduser().resolve(strict=True)
    name = "LanTwoHumanAcceptanceMap.h3m"
    if source.name != name or not source.is_file() or source.stat().st_size == 0:
        raise ValueError(f"manual map must be the generated {name}")
    content = source.read_bytes()
    folders = [entry for entry in data.iterdir() if entry.name.lower() == "maps"]
    if len(folders) > 1:
        raise ValueError("ambiguous Maps directory in isolated profile")
    maps = folders[0] if folders else data / "Maps"
    # Linux profiles link the owner's Maps; detach only the isolated link.
    if maps.is_symlink():
        maps.unlink()
    maps.mkdir(exist_ok=True)
    destination = maps / name
    if destination.is_symlink():
        raise ValueError("manual acceptance map must not be a symlink")
    if destination.exists():
        if destination.read_bytes() != content:
            raise ValueError("manual acceptance map differs from the existing round fixture")
    else:
        with destination.open("xb") as output:
            output.write(content)
    return destination


def verify_restored_guest_preset(config: Path, baseline: Path):
    original = json.loads(baseline.read_text(encoding="utf-8"))
    actual = json.loads((config / "vcmi" / "modSettings.json").read_text(encoding="utf-8"))
    if (actual.get("lanSession") is not None
            or actual.get("activePreset") != original["activePreset"]
            or actual.get("presets") != original["presets"]):
        raise ValueError("guest personal preset was not fully restored")


def installed_mod_hashes(data: Path) -> dict:
    mods = data / "Mods"
    return {path.relative_to(mods).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
            for path in sorted(mods.rglob("*")) if path.is_file()}


def verify_installed_only_content(data: Path, baseline: Path):
    original = json.loads((baseline.parent / "original-installed-mods.json").read_text(encoding="utf-8"))
    if installed_mod_hashes(data) != original:
        raise ValueError("guest installed mods differ from their original content")
    if any((data / "lan-mod-archives").rglob("*.zip")):
        raise ValueError("installed-only guest unexpectedly has cached archives")


def verify_installed_only_state(data: Path, config: Path, baseline: Path):
    verify_restored_guest_preset(config, baseline)
    verify_installed_only_content(data, baseline)


def verify_installed_only_guest(data: Path, config: Path, baseline: Path,
                                host_evidence: Path, expected_digest: str, *, round_name="first") -> dict:
    """Verify a completed installed-only match without an archive download."""
    verify_installed_only_state(data, config, baseline)
    host_result = host_evidence / round_name / "result"
    guest_result = baseline.parent / "desktop-evidence" / round_name / "result"
    payload = read_host_payload_bytes(host_result / "server.log", expected_digest.lower(), "lan-ci-extra")
    if payload != 0:
        raise ValueError(f"installed-only match transferred {payload} archive bytes")
    return {"preset_restored": True, "installed_mods_unchanged": True, "host_payload_bytes": payload,
            "client_match_results": verify_client_match_pair(
                host_result / "client.log", guest_result / "client.log")}


def verify_manual_guest_content(data: Path, baseline: Path, expected_digest: str) -> dict:
    """Check the original installed files and verified cache, including during a match."""
    expected_digest = expected_digest.lower()
    if len(expected_digest) != 64 or any(c not in "0123456789abcdef" for c in expected_digest):
        raise ValueError("expected SHA-256 must be the host's 64-character lan-ci-extra digest")
    inventory = baseline.parent / "original-installed-mods.json"
    if not inventory.is_file():
        raise ValueError("use a new manual guest profile with an original installed-mod inventory")
    if installed_mod_hashes(data) != json.loads(inventory.read_text(encoding="utf-8")):
        raise ValueError("guest installed mods differ from their original content")
    if (data / "Mods" / "lan-ci-extra").exists():
        raise ValueError("host-only mod appeared in the guest's private installed Mods")
    for mod in ("lan-ci-fixture", "lan-guest-private"):
        if not (data / "Mods" / mod / "mod.json").is_file():
            raise ValueError(f"guest's original installed mod is missing: {mod}")
    root = data / "lan-mod-archives"
    folder = root / hashlib.sha256(b"lan-ci-extra").hexdigest()
    archive = folder / (expected_digest + ".zip")
    if (root.is_symlink() or folder.is_symlink() or archive.is_symlink()
            or not archive.is_file()):
        raise ValueError("expected host archive is not present in the persistent guest cache")
    with archive.open("rb") as source:
        actual_digest = hashlib.file_digest(source, "sha256").hexdigest()
    if actual_digest != expected_digest:
        raise ValueError("cached host archive SHA-256 does not match")
    metadata = archive.stat()
    return {"sha256": actual_digest, "bytes": metadata.st_size,
            "cache_mtime_ns": metadata.st_mtime_ns, "archive": str(archive)}


def verify_manual_guest(data: Path, config: Path, baseline: Path, expected_digest: str) -> dict:
    """Check restoration and the actual content-addressed cache after a real match."""
    verify_restored_guest_preset(config, baseline)
    return dict(verify_manual_guest_content(data, baseline, expected_digest), preset_restored=True)


def capture_manual_guest_round(data: Path, config: Path, baseline: Path,
                               expected_digest: str, *, record_first=False) -> dict:
    """Record the first restored session and compare it with the repeat session."""
    evidence = verify_manual_guest(data, config, baseline, expected_digest)
    first_record = baseline.parent / "first-round-evidence.json"
    if record_first:
        # Never replace the first-round evidence with a later match.
        with first_record.open("x", encoding="utf-8") as output:
            json.dump(evidence, output, indent=2)
        return dict(evidence, first_round_recorded=True)
    if first_record.is_file():
        first = json.loads(first_record.read_text(encoding="utf-8"))
        if first != evidence:
            raise ValueError("first and repeat guest cache evidence differs")
        return dict(evidence, preset_restored_after_both_rounds=True,
                    cache_unchanged_after_repeat=True)
    return dict(evidence, preset_restored_after_both_rounds=False)


def read_host_payload_bytes(path: Path, expected_digest: str, root_id: str) -> int:
    """Read the offered archive and payload total from a single-guest host log."""
    offer = re.compile(r"LAN archive offer: root=" + re.escape(root_id) + r" sha256=([0-9a-f]{64})(?![0-9a-f])")
    payload = re.compile(r"LAN archive payload: root=([a-z0-9_-]+) sha256=([0-9a-f]{64}) bytes=([0-9]+)")
    content = path.read_text(encoding="utf-8", errors="replace")
    if expected_digest not in offer.findall(content):
        raise ValueError(f"host log does not show the expected archive offer: {path}")
    records = payload.findall(content)
    if content.count("LAN archive payload:") != len(records):
        raise ValueError(f"incomplete archive payload log: {path}")
    if any(root != root_id or digest != expected_digest
           or not 0 < int(size) <= 65536 for root, digest, size in records):
        raise ValueError(f"unexpected archive payload in single-guest match: {path}")
    return sum(int(size) for _, _, size in records)


def verify_manual_host_transfers(first_log: Path, repeat_log: Path, expected_digest: str,
                                 archive_bytes: int, root_id: str = "lan-ci-extra") -> dict:
    """Compare complete server logs from two separate, single-guest matches."""
    if first_log.resolve(strict=True) == repeat_log.resolve(strict=True):
        raise ValueError("first and repeat host logs must be separate files")
    first = read_host_payload_bytes(first_log, expected_digest, root_id)
    repeat = read_host_payload_bytes(repeat_log, expected_digest, root_id)
    if first != archive_bytes or repeat != 0:
        raise ValueError(f"expected {archive_bytes} first-session and 0 repeat payload bytes; "
                         f"host logs show {first} and {repeat}")
    return {"first_host_payload_bytes": first, "repeat_host_payload_bytes": repeat}


def read_client_match(content: str, path: Path) -> dict:
    humans = list(re.finditer(r"Player ([^\r\n]+?) will be lead by human\b", content))
    results = list(re.finditer(r"Scenario result screen opened: (victory|defeat)\b", content))
    if (len(humans) != 1 or len(results) != 1
            or humans[0].end() > results[0].start()):
        raise ValueError(f"expected one human interface followed by one result screen: {path}")
    return {"color": humans[0].group(1), "result": results[0].group(1)}


def verify_client_match_pair(host_log: Path, guest_log: Path) -> dict:
    """Check that both GUI clients reached complementary results in one match."""
    if host_log.resolve(strict=True).samefile(guest_log.resolve(strict=True)):
        raise ValueError("separate host and guest client logs are required")

    host, guest = (read_client_match(path.read_text(encoding="utf-8", errors="replace"), path)
                   for path in (host_log, guest_log))
    if host["color"] == guest["color"] or host["result"] == guest["result"]:
        raise ValueError("match must have distinct human colors and complementary results")
    return {"host": host, "guest": guest}


def verify_manual_client_matches(first_host: Path, first_guest: Path,
                                 repeat_host: Path, repeat_guest: Path) -> dict:
    """Verify gameplay and complementary result screens in four captured client logs."""
    paths = [path.resolve(strict=True) for path in
             (first_host, first_guest, repeat_host, repeat_guest)]
    if len(set(paths)) != 4 or any(
            paths[i].samefile(paths[j]) for i in range(4) for j in range(i)):
        raise ValueError("four separate client log files are required")

    rounds = {}
    for name, host_log, guest_log in (("first", paths[0], paths[1]),
                                      ("repeat", paths[2], paths[3])):
        rounds[name] = verify_client_match_pair(host_log, guest_log)
    return {"client_match_results": rounds}


def desktop_round_logs(workspace: Path, role: str) -> dict[str, Path]:
    log_dir = workspace / "logs" if os.name == "nt" else workspace / "cache" / "vcmi"
    logs = {"client": log_dir / "VCMI_Client_log.txt"}
    if role == "host":
        logs["server"] = log_dir / "VCMI_Server_log.txt"
    return logs


def begin_desktop_round(workspace: Path, role: str, round_name: str):
    """Record pre-launch log contents so a previous match cannot satisfy capture."""
    folder = workspace / "desktop-evidence" / round_name
    if round_name == "repeat" and not (folder.parent / "first" / "result" / "client.log").is_file():
        raise ValueError("capture the first desktop result before launching the repeat round")
    if round_name == "loss":
        if not (folder.parent / "repeat" / "result" / "client.log").is_file():
            raise ValueError("complete the repeat desktop match before the interruption round")
        if role == "guest" and not (folder.parent / "repeat" / "restored.log").is_file():
            raise ValueError("capture the repeat guest restoration before the interruption round")
    if round_name == "recovery":
        checkpoint = folder.parent / "loss" / ("active" if role == "host" else "restored") / "evidence.json"
        if not checkpoint.is_file():
            raise ValueError("capture the host loss and guest restoration before launching the replacement match")
    if folder.exists():
        raise ValueError(f"desktop round already started: {folder}; keep its evidence or use a new profile")
    before = {name: hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else None
              for name, path in desktop_round_logs(workspace, role).items()}
    folder.mkdir(parents=True)
    (folder / "started.json").write_text(json.dumps({"role": role, "before": before}),
                                         encoding="utf-8")


def native_publication_evidence(workspace: Path, round_name: str, server_log: str) -> dict:
    """Bind the host's actual native ZIPs to its first and repeat match evidence."""
    shares = workspace / "share" / "vcmi" / "lan-mod-shares"
    evidence = {}
    for root in ("lan-ci-fixture", "lan-ci-extra"):
        archive = shares / (root + ".zip")
        if archive.is_symlink() or not archive.is_file():
            raise ValueError(f"missing native host ZIP: {archive}")
        content = archive.read_bytes()
        if len(content) <= 65536:
            raise ValueError(f"native host ZIP too small: {archive}")
        evidence[root] = {"sha256": hashlib.sha256(content).hexdigest(), "bytes": len(content)}
        if round_name == "first" and f"LAN mod '{root}': published approved installed root" not in server_log:
            raise ValueError(f"missing native publication log for {root}")
    digest = evidence["lan-ci-extra"]["sha256"]
    offer = re.compile(r"LAN archive offer: root=lan-ci-extra sha256=" + digest + r"(?![0-9a-f])")
    if not offer.search(server_log):
        raise ValueError("host did not offer the native lan-ci-extra digest")
    if round_name in ("repeat", "recovery"):
        first = workspace / "desktop-evidence" / "first" / "result" / "native-publication.json"
        if not first.is_file() or json.loads(first.read_text(encoding="utf-8")) != evidence:
            raise ValueError("native host archives differ from first round")
    return evidence


def read_desktop_round_logs(workspace: Path, role: str, round_name: str) -> dict:
    started = json.loads((workspace / "desktop-evidence" / round_name / "started.json").read_text(encoding="utf-8"))
    logs = desktop_round_logs(workspace, role)
    if started.get("role") != role or set(started["before"]) != set(logs):
        raise ValueError("desktop round does not match the launched role")
    snapshots = {}
    for name, path in logs.items():
        content = path.read_bytes()
        if hashlib.sha256(content).hexdigest() == started["before"][name]:
            raise ValueError(f"desktop log is unchanged since round launch: {path}")
        snapshots[name] = content
    return snapshots


def capture_desktop_result(workspace: Path, role: str, round_name: str) -> dict:
    """Capture live result and host transfer logs before a normal client relaunch."""
    folder = workspace / "desktop-evidence" / round_name
    destination = folder / "result"
    if destination.exists():
        raise ValueError(f"desktop result already captured: {destination}")
    logs = desktop_round_logs(workspace, role)
    snapshots = read_desktop_round_logs(workspace, role, round_name)
    match = read_client_match(snapshots["client"].decode("utf-8", errors="replace"), logs["client"])
    if role == "guest":
        # The result screen alone does not prove that the host's required
        # gameplay mods and submod were actually loaded by the guest.
        verify_guest_runtime_mod_loads(logs["client"], personal=False,
                                       content=snapshots["client"].decode("utf-8", errors="replace"))
    if role == "host" and b"LAN archive offer:" not in snapshots["server"]:
        raise ValueError("host log does not contain a LAN archive offer")
    native = None
    marker = workspace / "manual-session.json"
    if role == "host" and marker.is_file() and json.loads(marker.read_text(encoding="utf-8")).get("native_host_publication"):
        native = native_publication_evidence(workspace, round_name,
                                              snapshots["server"].decode("utf-8", errors="replace"))
    # Validate all snapshots before publishing any result files.
    with tempfile.TemporaryDirectory(prefix=".capture-", dir=folder) as temp:
        staging = Path(temp) / "result"
        staging.mkdir()
        for name, content in snapshots.items():
            (staging / (name + ".log")).write_bytes(content)
        if native is not None:
            (staging / "native-publication.json").write_text(json.dumps(native, indent=2), encoding="utf-8")
        staging.rename(destination)
    result = {"round": round_name, "role": role, **match, "evidence": str(destination)}
    if native is not None:
        result["native_publication"] = native
    return result


def capture_desktop_guest_restoration(workspace: Path, round_name: str):
    """Preserve native personal initialization after a captured real match."""
    folder = workspace / "desktop-evidence" / round_name
    match_log = folder / "result" / "client.log"
    verify_guest_runtime_mod_loads(match_log, personal=False)
    destination = folder / "restored.log"
    if destination.exists():
        verify_guest_runtime_mod_loads(destination, personal=True)
        return
    live = desktop_round_logs(workspace, "guest")["client"]
    # Read once so the evidence is the same bytes that were validated.
    content = live.read_bytes()
    with tempfile.TemporaryDirectory(prefix=".restore-", dir=folder) as temp:
        staging = Path(temp) / "restored.log"
        staging.write_bytes(content)
        verify_guest_runtime_mod_loads(staging, personal=True)
        # Exclusive publication: never replace evidence from an earlier match.
        with destination.open("xb") as output:
            output.write(content)


def verify_captured_desktop_rounds(host_evidence: Path, guest_evidence: Path,
                                   digest: str, archive_bytes: int) -> dict:
    def captured(root, round_name, name):
        return root / round_name / "result" / (name + ".log")

    for round_name in ("first", "repeat"):
        verify_guest_runtime_mod_loads(captured(guest_evidence, round_name, "client"), personal=False)
        verify_guest_runtime_mod_loads(guest_evidence / round_name / "restored.log", personal=True)
    evidence = verify_manual_host_transfers(
        captured(host_evidence, "first", "server"), captured(host_evidence, "repeat", "server"),
        digest, archive_bytes)
    evidence.update(verify_manual_client_matches(
        captured(host_evidence, "first", "client"), captured(guest_evidence, "first", "client"),
        captured(host_evidence, "repeat", "client"), captured(guest_evidence, "repeat", "client")))
    evidence["guest_host_and_personal_mods_loaded_after_both_rounds"] = True
    first_native = host_evidence / "first" / "result" / "native-publication.json"
    repeat_native = host_evidence / "repeat" / "result" / "native-publication.json"
    if first_native.exists() or repeat_native.exists():
        if not first_native.is_file() or not repeat_native.is_file():
            raise ValueError("native publication evidence requires both host rounds")
        first = json.loads(first_native.read_text(encoding="utf-8"))
        repeat = json.loads(repeat_native.read_text(encoding="utf-8"))
        if first != repeat or first.get("lan-ci-extra") != {"sha256": digest, "bytes": archive_bytes}:
            raise ValueError("native host archive evidence does not match the guest cache")
        evidence["native_host_publication_verified"] = True
    return evidence


def desktop_unfinished_player(content: str) -> str:
    humans = re.findall(r"Player ([^\r\n]+?) will be lead by human\b", content)
    if len(humans) != 1 or "Scenario result screen opened:" in content:
        raise ValueError("capture an unfinished desktop match with one human player")
    return humans[0]


def capture_desktop_loss(data: Path, config: Path, baseline: Path, role: str, phase: str,
                         *, expected_digest=None, host_evidence=None, installed_only=False) -> dict:
    """Capture an unfinished separate-device match and the guest after restoration."""
    workspace = baseline.parent
    folder = workspace / "desktop-evidence" / "loss"
    destination = folder / phase
    if destination.exists():
        raise ValueError(f"desktop loss phase already captured: {destination}")
    if role == "guest":
        expected_digest = (expected_digest or "").lower()
        if not re.fullmatch(r"[0-9a-f]{64}", expected_digest):
            raise ValueError("expected SHA-256 must be the host's 64-character lan-ci-extra digest")
        if installed_only:
            first = json.loads((workspace / "first-installed-only-evidence.json").read_text(encoding="utf-8"))
            if (first.get("sha256") != expected_digest
                    or first["first"].get("host_payload_bytes") != 0
                    or first["first"].get("preset_restored") is not True):
                raise ValueError("installed-only interruption must reuse the first verified host offer")
            verify_installed_only_content(data, baseline)
    if phase == "active":
        snapshots = read_desktop_round_logs(workspace, role, "loss")
        content = snapshots["client"].decode("utf-8", errors="replace")
        evidence = {"role": role, "color": desktop_unfinished_player(content)}
        if role == "guest":
            original = json.loads(baseline.read_text(encoding="utf-8"))
            current = json.loads((config / "vcmi" / "modSettings.json").read_text(encoding="utf-8"))
            session = current.get("lanSession")
            active = current["presets"][current["activePreset"]]
            if (not isinstance(session, dict) or session.get("relaunchToken") is not None
                    or session.get("originalPresetName") != original["activePreset"]
                    or current["activePreset"] == original["activePreset"]
                    or not {"lan-ci-fixture", "lan-ci-extra"} <= set(active["mods"])
                    or "lan-guest-private" in active["mods"]
                    or active.get("settings", {}).get("lan-ci-extra", {}).get("units") is not True):
                raise ValueError("guest must use the temporary host preset during the unfinished match")
            verify_guest_runtime_mod_loads(desktop_round_logs(workspace, role)["client"],
                                           personal=False, content=content)
            evidence["temporary_preset_active"] = True
            if installed_only:
                evidence.update(installed_only=True, installed_mods_unchanged=True, sha256=expected_digest)
            else:
                cache = verify_manual_guest_content(data, baseline, expected_digest)
                first = json.loads((workspace / "first-round-evidence.json").read_text(encoding="utf-8"))
                if first != dict(cache, preset_restored=True):
                    raise ValueError("interruption round did not reuse the original verified cache")
                evidence["cache"] = cache
    elif phase == "restored" and role == "guest":
        active = folder / "active"
        previous = json.loads((active / "evidence.json").read_text(encoding="utf-8"))
        host_active = host_evidence / "loss" / "active"
        host = json.loads((host_active / "evidence.json").read_text(encoding="utf-8"))
        guest_color = desktop_unfinished_player((active / "client.log").read_text(encoding="utf-8", errors="replace"))
        host_color = desktop_unfinished_player((host_active / "client.log").read_text(encoding="utf-8", errors="replace"))
        if (previous.get("role") != "guest" or previous.get("color") != guest_color
                or host.get("role") != "host" or host.get("color") != host_color or host_color == guest_color):
            raise ValueError("interruption evidence requires two distinct human clients")
        verify_guest_runtime_mod_loads(active / "client.log", personal=False)
        if not previous.get("temporary_preset_active") or bool(previous.get("installed_only")) != installed_only:
            raise ValueError("interruption evidence does not match the active guest mode")
        if installed_only:
            if previous.get("sha256") != expected_digest or not previous.get("installed_mods_unchanged"):
                raise ValueError("installed-only interruption evidence does not match the original offer")
        else:
            cache = verify_manual_guest_content(data, baseline, expected_digest)
            if previous.get("cache") != cache:
                raise ValueError("guest cache changed since the active interruption checkpoint")
        if read_host_payload_bytes(host_active / "server.log", expected_digest, "lan-ci-extra") != 0:
            raise ValueError("interruption match transferred archives before host loss")
        verify_restored_guest_preset(config, baseline)
        live = desktop_round_logs(workspace, "guest")["client"]
        snapshots = {"client": live.read_bytes()}
        verify_guest_runtime_mod_loads(live, personal=True,
                                       content=snapshots["client"].decode("utf-8", errors="replace"))
        evidence = {"role": role, "host_color": host_color, "guest_color": guest_color,
                    "preset_restored": True, "personal_mods_loaded": True,
                    "installed_mods_unchanged": True,
                    "host_payload_bytes_before_interruption": 0,
                    "host_loss_requires_operator_confirmation": True}
        if installed_only:
            evidence.update(installed_only=True, cache_empty=True)
        else:
            evidence["cache_unchanged"] = True
    else:
        raise ValueError("invalid desktop loss capture phase or role")
    with tempfile.TemporaryDirectory(prefix=".loss-", dir=folder) as temp:
        staging = Path(temp) / phase
        staging.mkdir()
        for name, content in snapshots.items():
            (staging / (name + ".log")).write_bytes(content)
        (staging / "evidence.json").write_text(json.dumps(evidence, indent=2), encoding="utf-8")
        staging.rename(destination)
    return evidence


def verify_desktop_recovery(data: Path, config: Path, baseline: Path,
                            host_evidence: Path, expected_digest: str, *, installed_only=False) -> dict:
    """Verify a finished replacement match after the witnessed desktop host loss."""
    workspace = baseline.parent
    guest_evidence = workspace / "desktop-evidence"
    digest = expected_digest.lower()
    loss = json.loads((guest_evidence / "loss" / "restored" / "evidence.json").read_text(encoding="utf-8"))
    if (loss.get("preset_restored") is not True or loss.get("personal_mods_loaded") is not True
            or loss.get("installed_mods_unchanged") is not True
            or bool(loss.get("installed_only")) != installed_only):
        raise ValueError("replacement match requires the verified restoration after host loss")
    if read_host_payload_bytes(host_evidence / "loss" / "active" / "server.log", digest, "lan-ci-extra") != 0:
        raise ValueError("host-loss match did not reuse the original offer without transfer")
    host_result = host_evidence / "recovery" / "result"
    guest_result = guest_evidence / "recovery" / "result"
    matches = verify_client_match_pair(host_result / "client.log", guest_result / "client.log")
    verify_guest_runtime_mod_loads(guest_result / "client.log", personal=False)
    payload = read_host_payload_bytes(host_result / "server.log", digest, "lan-ci-extra")
    if payload != 0:
        raise ValueError(f"replacement match transferred {payload} archive bytes")
    if installed_only:
        original = json.loads((workspace / "first-installed-only-evidence.json").read_text(encoding="utf-8"))
        if original.get("sha256") != digest or loss.get("cache_empty") is not True:
            raise ValueError("replacement installed-only match does not match the original offer")
        verify_installed_only_state(data, config, baseline)
        content = {"installed_only": True, "cache_empty": True}
    else:
        original = json.loads((workspace / "first-round-evidence.json").read_text(encoding="utf-8"))
        current = verify_manual_guest(data, config, baseline, digest)
        if current != original or loss.get("cache_unchanged") is not True:
            raise ValueError("replacement match changed the original verified cache")
        content = dict(current, cache_unchanged=True)
    capture_desktop_guest_restoration(workspace, "recovery")
    return dict(content, preset_restored=True, personal_mods_loaded=True,
                installed_mods_unchanged=True, replacement_host_payload_bytes=payload,
                client_match_results=matches, host_loss_requires_operator_confirmation=True)


def prepare_android_fixture(workspace: Path, *, native_publication=False) -> dict:
    """Generate separate host/guest overlays, without accessing any owned game data."""
    workspace = workspace.expanduser().resolve()
    workspace.mkdir(parents=True, exist_ok=False)
    host = workspace / "host"
    guest = workspace / "guest"
    for data in (host, guest):
        write_fixture_mods(data)
        (data / "config").mkdir()
    host_settings = host / "config" / "modSettings.json"
    host_settings.write_text(json.dumps({
        "activePreset": "default",
        "presets": {"default": {
            "mods": ["vcmi", "lan-ci-fixture", "lan-ci-extra"],
            "settings": {"lan-ci-extra": {"units": True}}
        }}
    }), encoding="utf-8")
    guest_settings = guest / "config" / "modSettings.json"
    write_guest_fixture(guest, guest_settings)

    # Publish only the missing root. The other root must be activated locally,
    # and the guest must begin without any cache or pre-staged archive.
    root = "lan-ci-extra"
    evidence = {"root": root, "android_package": "is.xyz.vcmi.lanacceptance",
                "android_relative_data": "files/vcmi-data"}
    if native_publication:
        source_root = host / "Mods" / root
        evidence["native_publication"] = True
        evidence["native_files"] = {
            root + "/" + path.relative_to(source_root).as_posix(): {
                "bytes": path.stat().st_size,
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
            for path in sorted(source_root.rglob("*")) if path.is_file()
        }
    else:
        subprocess.run([
            sys.executable, str(Path(__file__).with_name("lan_mod_share.py")),
            root, "--user-data", str(host), "--confirm-redistributable"
        ], check=True)
        archive = host / "lan-mod-shares" / (root + ".zip")
        with archive.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        evidence.update(sha256=digest, bytes=archive.stat().st_size)
    (workspace / "expected.json").write_text(json.dumps(evidence, indent=2) + "\n",
                                              encoding="utf-8")
    (workspace / "README.txt").write_text(
        "Use only the isolated VCMI LAN acceptance APK, never the ordinary installation.\n"
        "On both phones import your own game assets first, then exit/force-stop the app.\n"
        "Use adb -s SERIAL shell ls to inspect the acceptance app data directory.\n"
        "Typical path: /sdcard/Android/data/is.xyz.vcmi.lanacceptance/files/vcmi-data\n"
        "Use fresh test profiles without existing private mods, cache or LAN sessions.\n"
        "Copy the CONTENTS of host/ to the host data directory, guest/ to the guest.\n"
        "Do not replace Data/ or other original game assets. Do not mix the overlays.\n"
        "With a complete APK kit, use --deploy-android-fixture PATH --host-serial HOST\n"
        "--guest-serial GUEST to stage and hash-check both stopped isolated profiles.\n"
        "For a direct LAN control match, use the prepared kit with --android-direct-control\n"
        "on deployment and baseline, first-turn and first-result captures in a new workspace.\n"
        "Both clients start with matching active host mods. Join normally, move a hero on each\n"
        "phone, capture first-turn after both accept, then first-result at both result screens.\n"
        "To compare a second-day stall with the sync match, move both heroes again on day two\n"
        "and add --require-android-second-turn to the first-turn capture in both scenarios.\n"
        "No mod transfer, temporary preset or process restart is expected. This isolates\n"
        "network turn stalls from the mod-sync/relaunch path; it is not sync acceptance.\n"
        "For a separate installed-only M2 match, use the prepared (not native) APK kit and\n"
        "add --android-installed-only to deployment and every capture. Both host roots will\n"
        "be installed but disabled on the guest. Complete both normal rounds, then the\n"
        "loss-active/loss-restored and crash-active/crash-restored scenarios below. The\n"
        "verifier requires zero archive payload, no cached ZIP, unchanged installed files\n"
        "and exact preset restoration throughout. Ignore cache/download instructions in\n"
        "this mode: the installed-only scenario never needs an archive.\n"
        + ("Native publication: neither ZIP nor approval is preinstalled. Open the LAN host\n"
         "lobby, approve only lan-ci-extra and decline lan-ci-fixture. Wait for publication.\n"
         "Capture baseline with ADB before the guest joins. The collector binds the actual\n"
         "host ZIP digest and verifies its generated contents and publication log.\n"
         if native_publication else
         "The host already has the explicitly redistributable test ZIP; no shell publisher\n"
         "is required on the phone. Start both apps and capture the guest modSettings.json\n"
         "after initialization, before joining. Keep this as baseline.json.\n")
        + "Play and finish two LAN matches using the same profiles. Preserve the first\n"
        "restored guest preset and both complete host server logs separately.\n"
        "Android's host runs in the client process: its log is cache/VCMI_Client_log.txt.\n"
        "Capture after each match before restarting the host; restart the host before round two\n"
        "so its log covers only that round. Do not clear the guest cache.\n"
        "Optional first-turn checkpoint: after the host ends its first turn and the guest\n"
        "accepts its turn, use --capture-android first-turn before either player wins.\n"
        "It checks the live temporary preset, archive bytes and both human turn handlers.\n"
        "For current APKs, move a hero on each phone before capturing first-turn and repeat-turn\n"
        "with --require-android-direct-turn --require-android-remote-movement. Both logs must\n"
        "confirm application of the other player\'s move, not just local movement.\n"
        "For a two-day match, end both first turns, move a hero on both phones in their\n"
        "second turns, and add --require-android-second-turn to the first-turn and repeat-turn\n"
        "captures. Movement before the second remote turn is not accepted as evidence.\n"
        "For the hidden-map regression, use simultaneous turns in both direct-control\n"
        "and synced matches. End the guest turn while the host remains active. Cover\n"
        "the guest adventure map during host hero movement, then move the host hero\n"
        "again, finish the host turn and accept the next guest turn. Move both heroes\n"
        "again if using --require-android-second-turn. Capture the live turn with\n"
        "--require-android-map-resume before victory; do not combine this with\n"
        "--require-android-waiting-guest-movement (which expects the guest still waiting).\n"
        "Finish the same match without restarting either app, then capture its result.\n"
        "Repeat with the cached archive; each synced result must extend the live logs.\n"
        "For the timed simultaneous-turn scenario, enable a five-minute turn timer in the host\n"
        "lobby and keep both turns open for several seconds after both players accept. Add\n"
        "--require-android-timed-turn to both live captures. The client debug logs must show\n"
        "decreasing positive turn-clock updates for both colors on both phones after local\n"
        "acceptance. Keep network debug logging enabled for this scenario.\n"
        "For simultaneous turns, have the guest end its turn while the host stays active.\n"
        "Move the host hero at least two tiles after the guest ends, then capture with\n"
        "--require-android-waiting-guest-movement before the host ends its turn. Both\n"
        "client logs must show two fresh host movement packets in that waiting interval.\n"
        "If a player has not accepted a turn, the failed capture retains both client logs\n"
        "in a separate first-turn-failed-* directory; it does not count as acceptance.\n"
        "After first-result and first, join again and capture repeat-turn when both players\n"
        "have accepted a turn. This requires zero archive payload and the same verified\n"
        "cache (or unchanged installed mods), before either player wins again.\n"
        "For full evidence use --capture-android baseline, first-result, first, repeat-result,\n"
        "repeat from a computer connected to both phones. Capture each -result while both\n"
        "result screens are open, before leaving the game and restoring the guest preset.\n"
        "Wait for the guest's personal client initialization to finish before first/repeat.\n"
        "The ADB collector checks actual loading of both host roots and the required submod,\n"
        "then checks the personal root and its enabled submod load after each restart.\n"
        "The original three checkpoints or --android-data still check restoration and transfer\n"
        "but do not establish that both clients reached the end of both matches.\n"
        "After preserving both rounds' evidence, start another join. Interrupt the host\n"
        "during the guest's automatic rejoin, or cancel from the guest's connecting screen.\n"
        "The guest must reload its personal mods without a manual restart, return to its\n"
        "own preset and retain the same cache ZIP. Record the guest process restart and\n"
        "compare config/modSettings.json with baseline.json.\n"
        "If a host becomes full after the preview, the guest must leave the connecting\n"
        "screen on registration rejection, restore its personal preset and be able to\n"
        "select a host again. Verify the same behavior if TCP fails after preview.\n"
        "In a separate lobby-only attempt, open a guest town/hero selection or options dialog\n"
        "above the registered lobby, then interrupt the host. Both the dialog and lobby must\n"
        "close; the main menu must remain usable after the personal preset is restored.\n"
        "Also interrupt the host during active gameplay, after the guest's first turn.\n"
        "The guest must leave gameplay without waiting for a reply from the lost host,\n"
        "reload its personal preset and retain the verified cache ZIP. Compare the full\n"
        "modSettings.json with baseline.json, then rejoin the restarted host.\n"
        "For machine-checked evidence of gameplay interruption, restart both clients normally\n"
        "after the repeat capture, join and start a third match, then capture loss-active\n"
        "before interrupting the host. Once the guest has returned to its personal mods,\n"
        "capture loss-restored without manually reopening the guest. The verifier requires\n"
        "a new game PID, a fresh Android relaunch-helper event for the old PID and a\n"
        "completed native initialization log. Still observe the actual host interruption.\n"
        "Alternatively, use --capture-android loss-active --interrupt-android-host to\n"
        "capture the match, force-stop only the isolated host and verify automatic guest recovery.\n"
        "To test a silent connection instead of a closed socket, select --require-android-receive-timeout\n"
        "with loss-active. Drop LAN traffic between the test peers externally while keeping both apps\n"
        "running and ADB reachable; do not force-stop the host. Allow over three minutes, then use\n"
        "loss-restored normally. It requires a new native timeout log from the old guest PID,\n"
        "in addition to the automatic relaunch, exact preset and cache checks.\n"
        "For a separate guest crash test, start another fresh match with the same cache, then\n"
        "use --capture-android crash-active --interrupt-android-guest. This force-stops only\n"
        "the isolated guest package. Open that game normally (do not change mod settings),\n"
        "wait for native initialization, and capture crash-restored. It verifies the new PID,\n"
        "exact original preset, loaded personal mods, unchanged private files and cached ZIP.\n",
        encoding="utf-8")
    return evidence


def verify_android_evidence(data: Path, baseline: Path, first_restored: Path,
                            first_log: Path, repeat_log: Path, root_id: str,
                            expected_digest: str) -> dict:
    """Check two completed single-guest Android rounds using a read-only data directory."""
    if not re.fullmatch(r"[a-z0-9_-]+", root_id):
        raise ValueError("expected a canonical root mod ID")
    if not re.fullmatch(r"[0-9a-f]{64}", expected_digest):
        raise ValueError("expected a lowercase host SHA-256")
    repeat_restored = data / "config" / "modSettings.json"
    if len({p.resolve(strict=True) for p in (baseline, first_restored, repeat_restored)}) != 3:
        raise ValueError("three separate preset snapshots are required")
    original, first, repeat = (json.loads(p.read_text(encoding="utf-8"))
                               for p in (baseline, first_restored, repeat_restored))
    for settings in (original, first, repeat):
        if (not isinstance(settings, dict) or settings.get("lanSession") is not None
                or not isinstance(settings.get("presets"), dict)
                or settings.get("activePreset") not in settings["presets"]):
            raise ValueError("invalid or unrestored personal preset")
    for settings in (first, repeat):
        if (settings["activePreset"] != original["activePreset"]
                or settings["presets"] != original["presets"]):
            raise ValueError("guest personal preset was not fully restored in both rounds")
    if not (data / "Mods").is_dir():
        raise ValueError("guest data directory must include Mods")
    if any(p.name.lower() == root_id for p in (data / "Mods").iterdir()):
        raise ValueError("host-only mod appeared in the guest's private installed Mods")
    cache = data / "lan-mod-archives"
    folder = cache / hashlib.sha256(root_id.encode("utf-8")).hexdigest()
    archive = folder / (expected_digest + ".zip")
    if (cache.is_symlink() or folder.is_symlink() or archive.is_symlink()
            or not archive.is_file()):
        raise ValueError("expected host archive is not present in the persistent guest cache")
    with archive.open("rb") as source:
        actual_digest = hashlib.file_digest(source, "sha256").hexdigest()
    if actual_digest != expected_digest:
        raise ValueError("cached host archive SHA-256 does not match")
    evidence = {"preset_restored_after_both_rounds": True, "root": root_id,
                "sha256": actual_digest, "bytes": archive.stat().st_size}
    evidence.update(verify_manual_host_transfers(first_log, repeat_log, expected_digest,
                                                 evidence["bytes"], root_id))
    return evidence



ANDROID_ACCEPTANCE_DATA = "/sdcard/Android/data/is.xyz.vcmi.lanacceptance/files/vcmi-data"



def android_adb(serial, *args):
    return subprocess.run(["adb", "-s", serial, *args], check=True,
                          capture_output=True, text=True, timeout=30).stdout


def android_installed_apk_digest(serial):
    paths = android_adb(serial, "shell", "pm", "path", "is.xyz.vcmi.lanacceptance").splitlines()
    if len(paths) != 1 or not re.fullmatch(r"package:/data/app/[A-Za-z0-9._~=/+-]+/base\.apk", paths[0]):
        raise ValueError("expected the isolated single-APK acceptance installation")
    apk_path = paths[0].removeprefix("package:")
    fields = android_adb(serial, "shell", "sha256sum", apk_path).split()
    if len(fields) != 2 or not re.fullmatch(r"[0-9a-f]{64}", fields[0]) or fields[1] != apk_path:
        raise ValueError("unable to identify installed acceptance APK")
    return fields[0]


def deploy_android_fixture(fixture: Path, host_serial: str, guest_serial: str, *, installed_only=False,
                           direct_control=False) -> dict:
    """Stage a generated acceptance kit on two stopped, fresh, isolated installations."""
    if not host_serial or not guest_serial or host_serial == guest_serial:
        raise ValueError("select two different ADB device serials")
    fixture = fixture.expanduser().resolve()
    expected = json.loads((fixture / "expected.json").read_text(encoding="utf-8"))
    digest = expected.get("apk_sha256")
    if (expected.get("root") != "lan-ci-extra" or not isinstance(digest, str)
            or not re.fullmatch(r"[0-9a-f]{64}", digest)):
        raise ValueError("use a complete Android acceptance APK kit with its bound APK digest")
    native = expected.get("native_publication") is True
    if direct_control and installed_only:
        raise ValueError("direct control and installed-only are separate scenarios")
    if (installed_only or direct_control) and native:
        raise ValueError("installed-only and direct control require the prepared host archive kit")
    common = ("Mods/lan-ci-fixture/mod.json", "Mods/lan-ci-fixture/assets/payload.bin",
              "Maps/LanTwoHumanAcceptanceMap.h3m")
    host_files = common + ("Mods/lan-ci-extra/mod.json", "Mods/lan-ci-extra/assets/payload.bin",
                           "Mods/lan-ci-extra/Mods/units/mod.json")
    if not native:
        host_files += ("lan-mod-shares/lan-ci-extra.zip",)
    guest_files = common + ("Mods/lan-guest-private/mod.json",
                            "Mods/lan-guest-private/Mods/units/mod.json")
    extra_files = ("Mods/lan-ci-extra/mod.json", "Mods/lan-ci-extra/assets/payload.bin",
                   "Mods/lan-ci-extra/Mods/units/mod.json")
    if installed_only or direct_control:
        guest_files += extra_files

    def fixture_file(source, relative):
        if source == fixture / "guest" and ((installed_only or direct_control) and relative in extra_files
                or direct_control and relative == "config/modSettings.json"):
            return fixture / "host" / relative
        return source / relative

    settings = "config/modSettings.json"
    plans = ((host_serial, fixture / "host", host_files + (settings,)),
             (guest_serial, fixture / "guest", guest_files + (settings,)))
    map_source = (fixture / "MAP_SOURCE.txt").read_text(encoding="utf-8")
    match = re.search(r"^SHA-256: ([0-9a-f]{64})$", map_source, re.MULTILINE)
    if not match:
        raise ValueError("missing generated map digest in acceptance kit")

    # Verify both overlays and devices before pushing anything to either phone.
    for serial, source, paths in plans:
        for relative in paths:
            path = fixture_file(source, relative)
            if (not path.is_file() or path.is_symlink() or
                    any(parent.is_symlink() for parent in path.parents if parent != fixture)):
                raise ValueError(f"missing or linked fixture file: {path}")
        if hashlib.sha256((source / common[-1]).read_bytes()).hexdigest() != match[1]:
            raise ValueError("generated map does not match the kit digest")
        if android_adb(serial, "get-state").strip() != "device":
            raise ValueError(f"ADB device not ready: {serial}")
        if android_installed_apk_digest(serial) != digest:
            raise ValueError(f"installed APK does not match the acceptance kit: {serial}")
        data = ANDROID_ACCEPTANCE_DATA
        checks = (
            "if pidof is.xyz.vcmi.lanacceptance >/dev/null || "
            "pidof is.xyz.vcmi.lanacceptance:lanrelaunch >/dev/null; then exit 1; fi; "
            f"test -d '{data}' && "
            f"(test -d '{data}/Data' || test -d '{data}/data') && "
            f"test ! -e '{data}/lan-mod-archives' && test ! -e '{data}/lan-mod-shares' && "
            f"test ! -e '{data}/config/modSettings.before-lan-fixture.json' && "
            f"if [ -d '{data}/Mods' ]; then ls -1a '{data}/Mods'; fi"
        )
        inventory = set(android_adb(serial, "shell", checks).splitlines())
        if inventory - {".", "..", "core", "vcmi"}:
            raise ValueError(f"acceptance profile already contains installed mods: {serial}")
        for relative in paths:
            if relative != settings:
                android_adb(serial, "shell", f"test ! -e '{data}/{relative}' && test ! -L '{data}/{relative}'")
        # Never replace an outstanding LAN preset in the isolated app.
        with tempfile.TemporaryDirectory(prefix="lan-android-preflight-") as temp:
            existing = Path(temp) / "modSettings.json"
            state = android_adb(serial, "shell", f"if [ -f '{data}/{settings}' ]; then echo present; else echo absent; fi").strip()
            if state == "present":
                android_adb(serial, "pull", f"{data}/{settings}", str(existing))
                if json.loads(existing.read_text(encoding="utf-8")).get("lanSession") is not None:
                    raise ValueError(f"acceptance profile still has an active LAN session: {serial}")
            elif state != "absent":
                raise ValueError("unable to inspect isolated mod settings")

    # Only the isolated application is modified. Preserve its initialized preset
    # and write the generated replacement last, after all mod/map files.
    for serial, source, paths in plans:
        data = ANDROID_ACCEPTANCE_DATA
        android_adb(serial, "shell",
                    f"if [ -f '{data}/{settings}' ]; then "
                    f"cp -n '{data}/{settings}' '{data}/config/modSettings.before-lan-fixture.json'; fi")
        for relative in paths:
            local = fixture_file(source, relative)
            remote = f"{data}/{relative}"
            android_adb(serial, "shell", "mkdir", "-p", remote.rsplit("/", 1)[0])
            android_adb(serial, "push", str(local), remote)
            fields = android_adb(serial, "shell", "sha256sum", remote).split()
            if fields != [hashlib.sha256(local.read_bytes()).hexdigest(), remote]:
                raise ValueError(f"fixture verification failed on {serial}: {relative}")
    return {"host": host_serial, "guest": guest_serial, "apk_sha256": digest,
            "native_publication": native, "installed_only": installed_only, "fixture_files_verified": True,
            "direct_control": direct_control}


def verify_guest_runtime_mod_loads(log: Path, *, personal: bool, content=None):
    if content is None:
        content = log.read_text(encoding="utf-8", errors="replace")
    host_mods = {"lan-ci-fixture", "lan-ci-extra", "lan-ci-extra.units"}
    private_mods = {"lan-guest-private", "lan-guest-private.units"}
    loaded = set(re.findall(r"Loading mod: OK \(([^)]+)\)", content))
    required, excluded = (private_mods, host_mods) if personal else (host_mods, private_mods)
    if not required <= loaded or excluded & loaded:
        raise ValueError(f"guest {'personal' if personal else 'host'} runtime mod load mismatch: "
                         f"missing {sorted(required - loaded)}, unexpected {sorted(excluded & loaded)}")
    if personal and ("Initialization of VCMI (together):" not in content
                     or "Rejoining selected LAN host after mod preset relaunch" in content
                     or re.search(r"Player [^\r\n]+? will be lead by human\b", content)):
        raise ValueError("wait for a fresh personal-preset client initialization")



def verify_guest_map_resume(content: str, guest_color: str, host_color: str):
    """Require a hidden-map animation completion followed by live remote play and a new local turn."""
    initialized = f"Player {guest_color} will be lead by human"
    if initialized not in content:
        raise ValueError("guest: missing gameplay initialization for map-resume check")
    remote_active = guest_waiting = completed = moved = awaiting_acceptance = False
    for raw in content[content.index(initialized):].splitlines():
        line = raw.rstrip()
        if line.endswith(f"Server gives turn to {host_color}"):
            remote_active = True
        elif line.endswith(f"Server ends turn of {host_color}"):
            remote_active = False
        elif line.endswith(f"Server ends turn of {guest_color}"):
            guest_waiting = True
            completed = moved = awaiting_acceptance = False
        elif line.endswith("Completing adventure map animation before hiding the map"):
            if guest_waiting and remote_active:
                completed = True
                moved = False
        elif line.endswith(f"Hero movement applied for player {host_color}"):
            if guest_waiting and remote_active and completed:
                moved = True
        elif line.endswith(f"Human turn received for player {guest_color}"):
            awaiting_acceptance = guest_waiting and moved
            guest_waiting = completed = moved = False
        elif line.endswith(f"Human turn accepted for player {guest_color}") and awaiting_acceptance:
            return
    raise ValueError("guest: missing map-resume sequence (waiting, animation completion, subsequent host movement, next accepted turn)")


def capture_android_direct_control(phase: str, workspace: Path, expected_file: Path,
                                   host_serial: str, guest_serial: str, *, require_second_turn=False,
                                   require_map_resume=False) -> dict:
    """Compare ordinary LAN play with the same active mods and no sync or relaunch."""
    if require_map_resume and phase != "first-turn":
        raise ValueError("map-resume requirement must be selected at first-turn")
    if require_second_turn and phase != "first-turn":
        raise ValueError("second-turn requirement must be selected at first-turn")
    if phase not in ("baseline", "first-turn", "first-result"):
        raise ValueError("direct control requires baseline, first-turn or first-result")
    if not host_serial or not guest_serial or host_serial == guest_serial:
        raise ValueError("select two different ADB device serials")
    expected = json.loads(expected_file.read_text(encoding="utf-8"))
    digest = expected.get("apk_sha256")
    if (expected.get("root") != "lan-ci-extra" or expected.get("native_publication")
            or not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest)):
        raise ValueError("use a complete prepared Android acceptance APK kit")
    workspace = workspace.expanduser().resolve()
    workspace.mkdir(parents=True, exist_ok=True)
    target = workspace / phase
    if target.exists():
        raise ValueError("direct control checkpoint already exists")
    identity = {"direct_control": True, "apk_sha256": digest,
                "host_serial": host_serial, "guest_serial": guest_serial}
    baseline = workspace / "baseline"
    previous = None
    if phase != "baseline":
        previous = json.loads((baseline / "evidence.json").read_text(encoding="utf-8"))
        if any(previous.get(key) != value for key, value in identity.items()):
            raise ValueError("direct control baseline belongs to different devices or APK")
        if phase == "first-result" and not (workspace / "first-turn/evidence.json").is_file():
            raise ValueError("capture the live direct-control turn before the result")

    # Preserve failed captures separately; a stalled turn must never create a PASS checkpoint.
    stage = Path(tempfile.mkdtemp(prefix=phase + "-pending-", dir=workspace))
    pids = {}
    colors = {}
    cached_archives = {}
    try:
        for role, serial in (("host", host_serial), ("guest", guest_serial)):
            if android_adb(serial, "get-state").strip() != "device" or android_installed_apk_digest(serial) != digest:
                raise ValueError(f"{role}: installed APK does not match the acceptance kit")
            def game_pid():
                pid = android_adb(serial, "shell", "pidof", "is.xyz.vcmi.lanacceptance").strip()
                if not re.fullmatch(r"[1-9][0-9]*", pid):
                    raise ValueError(f"{role}: expected one running acceptance game")
                return int(pid)
            pids[role] = game_pid()
            for remote, local in (("config/modSettings.json", role + "-settings.json"),
                                  ("cache/VCMI_Client_log.txt", role + ".log")):
                android_adb(serial, "pull", ANDROID_ACCEPTANCE_DATA + "/" + remote, str(stage / local))
            cache = ANDROID_ACCEPTANCE_DATA + "/lan-mod-archives"
            cached_archives[role] = android_adb(serial, "shell",
                           f"if [ -d '{cache}' ]; then find '{cache}' -type f -name '*.zip' -print; fi").strip()
            if game_pid() != pids[role]:
                raise ValueError(f"{role}: game process changed during capture")

        # Collect both clients before checking gameplay so a stalled host does not hide the guest log.
        for role in ("host", "guest"):
            settings = json.loads((stage / (role + "-settings.json")).read_text(encoding="utf-8"))
            active = settings["presets"][settings["activePreset"]]
            if (settings.get("lanSession") is not None
                    or not {"vcmi", "lan-ci-fixture", "lan-ci-extra"} <= set(active["mods"])
                    or "lan-guest-private" in active["mods"]
                    or active.get("settings", {}).get("lan-ci-extra", {}).get("units") is not True):
                raise ValueError(f"{role}: direct control requires matching active host mods, without a LAN preset")
            if cached_archives[role]:
                raise ValueError(f"{role}: direct control must not have cached ZIPs")
            log = stage / (role + ".log")
            content = log.read_text(encoding="utf-8", errors="replace")
            verify_guest_runtime_mod_loads(log, personal=False, content=content)
            if ("LAN archive payload:" in content
                    or "Rejoining selected LAN host after mod preset relaunch" in content):
                raise ValueError(f"{role}: unexpected archive transfer or controlled relaunch")
            if phase == "baseline":
                if ("Initialization of VCMI (together):" not in content
                        or "will be lead by human" in content or "Scenario result screen opened:" in content):
                    raise ValueError(f"{role}: start with a fresh initialized client before joining")
            else:
                if pids[role] != previous["game_pids"][role]:
                    raise ValueError(f"{role}: client relaunched during the direct control")
                if settings != json.loads((baseline / (role + "-settings.json")).read_text(encoding="utf-8")):
                    raise ValueError(f"{role}: original preset changed during direct control")
                if not content.startswith((baseline / (role + ".log")).read_text(encoding="utf-8", errors="replace")):
                    raise ValueError(f"{role}: game log was reset after baseline")
                humans = re.findall(r"Player ([^\r\n]+?) will be lead by human\b", content)
                if len(humans) != 1:
                    raise ValueError(f"{role}: expected one human player interface")
                colors[role] = humans[0]
                start = content.index(f"Player {humans[0]} will be lead by human")
                received = content.find(f"Human turn received for player {humans[0]}", start)
                accepted = content.find(f"Human turn accepted for player {humans[0]}", received) if received >= 0 else -1
                if accepted < 0:
                    state = "not received" if received < 0 else "received but not accepted"
                    raise ValueError(f"{role}: first gameplay turn not accepted ({state})")
                if require_second_turn:
                    second_received = content.find(f"Human turn received for player {humans[0]}", accepted)
                    second_accepted = content.find(f"Human turn accepted for player {humans[0]}",
                                                   second_received) if second_received >= 0 else -1
                    if second_accepted < 0:
                        state = "not received" if second_received < 0 else "received but not accepted"
                        raise ValueError(f"{role}: second gameplay turn not accepted ({state})")
                if role == "guest" and "LAN mod preview ready for direct join" not in content[:start]:
                    raise ValueError("guest did not use the direct LAN preview")
                if phase == "first-turn" and "Scenario result screen opened:" in content:
                    raise ValueError("capture both live turns before a result screen")
                if phase == "first-result" and not content.startswith(
                        (workspace / "first-turn" / (role + ".log")).read_text(encoding="utf-8", errors="replace")):
                    raise ValueError(f"{role}: result is not from the recorded live turn")
        evidence = {**identity, "phase": phase, "game_pids": pids,
                    "archive_payload_bytes": 0, "temporary_preset": False}
        if phase != "baseline":
            if colors["host"] == colors["guest"]:
                raise ValueError("direct control requires distinct human players")
            for role, remote in (("host", "guest"), ("guest", "host")):
                content = (stage / (role + ".log")).read_text(encoding="utf-8", errors="replace")
                marker = f"Hero movement applied for player {colors[remote]}"
                start = content.index(f"Player {colors[role]} will be lead by human")
                lines = content[start:].splitlines()
                if require_second_turn:
                    turn_marker = f"Server gives turn to {colors[remote]}"
                    remote_turns = [index for index, line in enumerate(lines) if line.endswith(turn_marker)]
                    if len(remote_turns) < 2:
                        raise ValueError(f"{role}: has not received the other player's second turn")
                    lines = lines[remote_turns[1] + 1:]
                if not any(line.endswith(marker) for line in lines):
                    raise ValueError(f"{role}: has not applied the other player's hero movement")
            if require_map_resume:
                verify_guest_map_resume((stage / "guest.log").read_text(encoding="utf-8", errors="replace"),
                                        colors["guest"], colors["host"])
                evidence["guest_map_animation_completed_and_turn_resumed"] = True
            evidence["both_turns_and_remote_moves_verified"] = True
            evidence["original_presets_unchanged"] = True
            if require_second_turn:
                evidence["both_clients_accepted_second_turn_and_applied_remote_movement"] = True
            if phase == "first-result":
                turn_evidence = json.loads((workspace / "first-turn/evidence.json").read_text(encoding="utf-8"))
                if turn_evidence.get("both_clients_accepted_second_turn_and_applied_remote_movement") is True:
                    evidence["both_clients_accepted_second_turn_and_applied_remote_movement"] = True
                if turn_evidence.get("guest_map_animation_completed_and_turn_resumed") is True:
                    evidence["guest_map_animation_completed_and_turn_resumed"] = True
                evidence["client_match_results"] = verify_client_match_pair(stage / "host.log", stage / "guest.log")
        (stage / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
        stage.rename(target)
        return evidence
    except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
        diagnostics = {}
        for role, serial in (("host", host_serial), ("guest", guest_serial)):
            detail = {}
            diagnostics[role] = detail
            try:
                pid = str(pids[role]) if role in pids else android_adb(
                    serial, "shell", "pidof", "is.xyz.vcmi.lanacceptance").strip()
                if not re.fullmatch(r"[1-9][0-9]*", pid):
                    raise ValueError("expected one running Android game process")
                detail["pid"] = int(pid)
                native_log = android_adb(serial, "logcat", "-d", "--pid=" + pid,
                                         "-v", "threadtime", "-s",
                                         "VCMILanActivity:I", "VCMI-network:W")
                filename = role + "-native.log"
                (stage / filename).write_text(native_log, encoding="utf-8")
                detail["log"] = filename
            except (OSError, ValueError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as diagnostic_error:
                detail["error"] = str(diagnostic_error)
        (stage / "failure.json").write_text(json.dumps({
            "phase": phase, "status": "NOT_PASS", "reason": str(error),
            "native_diagnostics": diagnostics,
        }, indent=2) + "\n", encoding="utf-8")
        raise ValueError(f"{error}; direct-control diagnostics retained at {stage}") from error


def android_native_archive_identity(archive: Path, expected_files: dict) -> tuple[str, int]:
    size = archive.stat().st_size
    if not 65536 < size <= 1024 * 1024:
        raise ValueError("unexpected native Android fixture archive size")
    try:
        with zipfile.ZipFile(archive) as package:
            entries = package.infolist()
            if len(entries) != len(expected_files) or {e.filename for e in entries} != set(expected_files):
                raise ValueError("native Android archive does not contain exactly the generated fixture files")
            for entry in entries:
                expected = expected_files[entry.filename]
                if (entry.file_size != expected["bytes"]
                        or hashlib.sha256(package.read(entry)).hexdigest() != expected["sha256"]):
                    raise ValueError("native Android archive content differs from the generated fixture")
    except zipfile.BadZipFile as error:
        raise ValueError("invalid native Android fixture ZIP") from error
    return hashlib.sha256(archive.read_bytes()).hexdigest(), size


def capture_android_evidence(phase: str, workspace: Path, expected_file: Path,
                             host_serial: str, guest_serial: str,
                             require_receive_timeout: bool = False, *, installed_only=False,
                             require_direct_turn=False, require_remote_movement=False,
                             require_second_turn=False, require_timed_turn=False,
                             require_waiting_guest_movement=False, require_map_resume=False) -> dict:
    """Collect only generated fixture evidence from two real ADB devices."""
    if require_direct_turn and phase not in ("first-turn", "repeat-turn"):
        raise ValueError("direct-turn requirement must be selected at first-turn or repeat-turn")
    if require_remote_movement and phase not in ("first-turn", "repeat-turn"):
        raise ValueError("remote-movement requirement must be selected at first-turn or repeat-turn")
    if require_second_turn and phase not in ("first-turn", "repeat-turn"):
        raise ValueError("second-turn requirement must be selected at first-turn or repeat-turn")
    if require_timed_turn and phase not in ("first-turn", "repeat-turn"):
        raise ValueError("timed-turn requirement must be selected at first-turn or repeat-turn")
    if require_waiting_guest_movement and phase not in ("first-turn", "repeat-turn"):
        raise ValueError("waiting-guest movement requirement must be selected at first-turn or repeat-turn")
    if require_map_resume and phase not in ("first-turn", "repeat-turn"):
        raise ValueError("map-resume requirement must be selected at first-turn or repeat-turn")
    require_remote_movement = require_remote_movement or require_second_turn or require_map_resume
    if require_receive_timeout and phase not in ("loss-active", "first-loss-active"):
        raise ValueError("receive-timeout requirement must be selected at loss-active or first-loss-active")
    if phase not in ("baseline", "prepared-only", "first-turn", "first-result", "first", "repeat-turn", "repeat-result", "repeat",
                     "loss-active", "loss-restored", "loss-rejoin-result", "loss-rejoin", "crash-active", "crash-restored",
                     "first-loss-active", "first-loss-restored",
                     "first-loss-rejoin-result", "first-loss-rejoin"):
        raise ValueError("invalid Android capture phase")
    prepared_only = phase == "prepared-only"
    recovery_rejoin = phase in ("loss-rejoin-result", "loss-rejoin")
    initial_path = phase.startswith("first-loss-")
    initial_loss = phase in ("first-loss-active", "first-loss-restored")
    first_turn = phase == "first-turn"
    repeat_turn = phase == "repeat-turn"
    turn_phase = first_turn or repeat_turn
    active_phase = turn_phase or phase in ("loss-active", "crash-active", "first-loss-active")
    restored_phase = phase in ("loss-restored", "crash-restored", "first-loss-restored")
    result_phase = phase.endswith("-result")
    round_name = phase.removesuffix("-result").removesuffix("-turn")
    if not host_serial or not guest_serial or host_serial == guest_serial:
        raise ValueError("select two different ADB device serials")
    expected = json.loads(expected_file.read_text(encoding="utf-8"))
    root = expected["root"]
    native = expected.get("native_publication") is True
    if root != "lan-ci-extra":
        raise ValueError("capture requires the generated Android LAN fixture")
    if installed_only and prepared_only:
        raise ValueError("prepare-only archive capture requires a missing host mod")
    if installed_only and (native or initial_path):
        raise ValueError("installed-only acceptance requires a prepared kit and no first-download phases")
    workspace = workspace.expanduser().resolve()
    target = workspace / phase
    if target.exists():
        raise ValueError(f"capture already exists: {target}")
    baseline = workspace / "baseline"
    first = workspace / "first"
    baseline_identity = None
    if phase != "baseline":
        baseline_identity = json.loads((baseline / "devices.json").read_text(encoding="utf-8"))
        if bool(baseline_identity.get("native_publication")) != native:
            raise ValueError("use the same publication mode for every capture")
        if bool(baseline_identity.get("installed_only")) != installed_only:
            raise ValueError("use the same installed-only mode for every capture")
        if installed_only and phase in ("first", "repeat") and not (workspace / (phase + "-result")).is_dir():
            raise ValueError("capture the installed-only match result before restoration")
    archive_identity = baseline_identity if native and baseline_identity is not None else expected
    digest, size = archive_identity.get("sha256"), archive_identity.get("bytes")
    if not native or phase != "baseline":
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise ValueError("capture requires the generated Android LAN fixture")
        if not isinstance(size, int) or size <= 0:
            raise ValueError("invalid fixture archive size")
    identity = {"host": host_serial, "guest": guest_serial, "root": root,
                "sha256": digest, "bytes": size}
    if native:
        identity["native_publication"] = True
    if installed_only:
        identity["installed_only"] = True
    if phase != "baseline":
        if any(baseline_identity.get(key) != value for key, value in identity.items()):
            raise ValueError("use the same devices and fixture for every capture")
        if initial_path:
            if any((workspace / name).exists() for name in ("first-result", "first", "repeat-result", "repeat")):
                raise ValueError("first-download loss requires a separate baseline before any completed match")
            if not initial_loss and not (workspace / "first-loss-restored").is_dir():
                raise ValueError("record the first-download loss restoration before rejoining")
            if phase == "first-loss-rejoin" and not (workspace / "first-loss-rejoin-result").is_dir():
                raise ValueError("capture the recovered guest's match result before restoration")
        elif (workspace / "first-loss-active").exists():
            raise ValueError("continue the first-download loss scenario or start a new baseline")
        if prepared_only and any((workspace / name).exists() for name in ("first-turn", "first-result", "first", "repeat-turn", "repeat-result", "repeat")):
            raise ValueError("capture prepared-only before joining the first match")
        if first_turn and any((workspace / name).exists() for name in ("first-result", "first", "repeat-result", "repeat")):
            raise ValueError("capture the first turn before completing the first match")
        if repeat_turn:
            if not (workspace / "first-result").is_dir() or not first.is_dir():
                raise ValueError("complete the first match and restore the guest before capturing the repeat turn")
            if any((workspace / name).exists() for name in ("repeat-result", "repeat")):
                raise ValueError("capture the repeat turn before completing the repeat match")
        if (active_phase or restored_phase) and not (initial_loss or turn_phase) and not (workspace / "repeat").is_dir():
            raise ValueError("complete both normal rounds before the interruption scenario")
        if restored_phase and not (workspace / phase.replace("-restored", "-active")).is_dir():
            raise ValueError("capture the active LAN match before interrupting a peer")
        if phase.startswith("crash-"):
            if not json.loads((workspace / "repeat/evidence.json").read_text(
                    encoding="utf-8")).get("both_rounds_result_screens_verified"):
                raise ValueError("guest crash requires both completed match result captures")
        if recovery_rejoin:
            if not (workspace / "loss-restored/evidence.json").is_file():
                raise ValueError("record the host loss restoration before the replacement match")
            previous_loss = json.loads((workspace / "loss-restored/evidence.json").read_text(encoding="utf-8"))
            interrupted = json.loads((workspace / "loss-active/evidence.json").read_text(encoding="utf-8"))
            if (previous_loss.get("preset_restored") is not True
                    or previous_loss.get("personal_client_initialized") is not True
                    or interrupted.get("host_payload_bytes") != 0):
                raise ValueError("replacement match requires verified zero-payload host loss recovery")
            if phase == "loss-rejoin" and not (workspace / "loss-rejoin-result/evidence.json").is_file():
                raise ValueError("capture the replacement match result before restoration")
        if round_name == "repeat" and not first.is_dir():
            raise ValueError("capture the first match before the repeat match")
        if result_phase and (workspace / round_name).exists():
            raise ValueError("capture the result screens before capturing restored settings")
    elif workspace.exists() and any(workspace.iterdir()):
        raise ValueError("baseline requires a new or empty evidence directory")

    def adb(serial, *args):
        return subprocess.run(["adb", "-s", serial, *args], check=True,
                              capture_output=True, text=True, timeout=30).stdout

    def pull(serial, relative, destination):
        destination.parent.mkdir(parents=True, exist_ok=True)
        adb(serial, "pull", ANDROID_ACCEPTANCE_DATA + "/" + relative, str(destination))
        if not destination.is_file():
            raise ValueError(f"ADB did not collect {relative}")

    for serial in (host_serial, guest_serial):
        if adb(serial, "get-state").strip() != "device":
            raise ValueError(f"ADB device not ready: {serial}")

    host_apk = android_installed_apk_digest(host_serial)
    guest_apk = android_installed_apk_digest(guest_serial)
    if host_apk != guest_apk:
        raise ValueError("host and guest must use the same acceptance APK")
    expected_apk = expected.get("apk_sha256")
    if expected_apk is not None and host_apk != expected_apk:
        raise ValueError("installed APK does not match the acceptance kit SHA-256")
    identity["apk_sha256"] = host_apk
    if baseline_identity is not None and baseline_identity.get("apk_sha256") != host_apk:
        raise ValueError("installed APK changed since baseline; start a new acceptance run")

    if native:
        with tempfile.TemporaryDirectory(prefix="lan-android-native-") as temp:
            folder = Path(temp)
            archive = folder / (root + ".zip")
            pull(host_serial, "lan-mod-shares/" + root + ".zip", archive)
            if phase == "baseline":
                digest, size = android_native_archive_identity(archive, expected["native_files"])
                log = folder / "host.log"
                pull(host_serial, "cache/VCMI_Client_log.txt", log)
                marker = f"LAN mod '{root}': published approved installed root"
                native_host_log = log.read_text(encoding="utf-8", errors="replace")
                if marker not in native_host_log:
                    raise ValueError("missing native host publication log; approve the fixture in the host lobby")
                identity.update(sha256=digest, bytes=size)
            elif (archive.stat().st_size != size
                  or hashlib.sha256(archive.read_bytes()).hexdigest() != digest):
                raise ValueError("native host archive changed since baseline")

    def guest_process():
        pid = adb(guest_serial, "shell", "pidof", "is.xyz.vcmi.lanacceptance").strip()
        if not re.fullmatch(r"[1-9][0-9]*", pid):
            raise ValueError("expected one running Android guest game process")
        return int(pid)

    def relaunch_log():
        return adb(guest_serial, "logcat", "-d", "-s", "VCMILanRelaunch:I")

    def relaunch_events(log, pid):
        marker = f"Personal preset relaunch started for game PID {pid}"
        return sum(line.rstrip().endswith(marker) for line in log.splitlines())

    def network_log(pid):
        return adb(guest_serial, "logcat", "-d", "--pid=" + str(pid),
                   "-v", "threadtime", "-s", "VCMI-network:W")

    def receive_timeout_events(log):
        marker = "TCP receive inactivity timeout; closing connection"
        return {line.rstrip() for line in log.splitlines() if line.rstrip().endswith(marker)}

    if installed_only:
        cache_dir = ANDROID_ACCEPTANCE_DATA + "/lan-mod-archives"
        cached_files = adb(guest_serial, "shell",
                           f"if [ -d '{cache_dir}' ]; then find '{cache_dir}' -type f -name '*.zip' -print; fi")
        if cached_files.strip():
            raise ValueError("installed-only guest unexpectedly has cached archives")

    def verify_active_preset(settings):
        session = settings.get("lanSession")
        original = json.loads((baseline / "guest/config/modSettings.json").read_text(encoding="utf-8"))
        active = settings["presets"][settings["activePreset"]]
        if (not isinstance(session, dict) or session.get("relaunchToken") is not None
                or session.get("originalPresetName") != original["activePreset"]
                or settings["activePreset"] == original["activePreset"]
                or not {"lan-ci-fixture", root} <= set(active["mods"])
                or "lan-guest-private" in active["mods"]
                or active.get("settings", {}).get(root, {}).get("units") is not True):
            raise ValueError("guest must be in the active host LAN preset before interruption or result capture")

    # The guest can relaunch when returning to its personal mods, replacing its
    # gameplay log. Capture both clients while the result screens are still open,
    # before checking restoration in the separate first/repeat checkpoints.
    if result_phase:
        with tempfile.TemporaryDirectory(prefix=".capture-result-", dir=workspace) as temp:
            stage = Path(temp) / phase
            pull(host_serial, "cache/VCMI_Client_log.txt", stage / "host.log")
            pull(guest_serial, "cache/VCMI_Client_log.txt", stage / "guest.log")
            match = verify_client_match_pair(stage / "host.log", stage / "guest.log")
            if recovery_rejoin:
                replacement_pid = guest_process()
                if replacement_pid == previous_loss["guest_game_pid"]:
                    raise ValueError("replacement guest did not relaunch from its restored personal preset")
                pull(guest_serial, "config/modSettings.json", stage / "guest-settings.json")
                verify_active_preset(json.loads((stage / "guest-settings.json").read_text(encoding="utf-8")))
                if guest_process() != replacement_pid:
                    raise ValueError("replacement guest process changed during result capture")
            transferred = read_host_payload_bytes(stage / "host.log", digest, root)
            required_bytes = size if round_name == "first" and not installed_only else 0
            if transferred != required_bytes:
                raise ValueError(f"{phase} requires {required_bytes} host payload bytes; log shows {transferred}")
            verify_guest_runtime_mod_loads(stage / "guest.log", personal=False)
            evidence = {"phase": phase, "client_match_results": match,
                        "host_payload_bytes": transferred, "guest_host_mods_loaded": True}
            live_capture = workspace / (round_name + "-turn")
            if live_capture.is_dir():
                live = json.loads((live_capture / "evidence.json").read_text(encoding="utf-8"))
                if live.get("guest_map_animation_completed_and_turn_resumed") is True:
                    if guest_process() != live["guest_game_pid"]:
                        raise ValueError("map-resume result must use the same guest game process")
                    for role in ("host", "guest"):
                        if not (stage / (role + ".log")).read_bytes().startswith(
                                (live_capture / (role + ".log")).read_bytes()):
                            raise ValueError(f"{role}: map-resume result is not from the recorded live match")
                    verify_guest_map_resume(
                        (stage / "guest.log").read_text(encoding="utf-8", errors="replace"),
                        match["guest"]["color"], match["host"]["color"])
                    evidence["guest_map_animation_completed_and_turn_resumed"] = True
            prepared_capture = workspace / "prepared-only"
            if phase == "first-result" and prepared_capture.is_dir():
                prepared = json.loads((prepared_capture / "evidence.json").read_text(encoding="utf-8"))
                before = (prepared_capture / "host.log").read_bytes()
                if (not prepared.get("prepared_without_join") or transferred != prepared.get("host_payload_bytes")
                        or not (stage / "host.log").read_bytes().startswith(before)):
                    raise ValueError("first match must reuse the prepared archive on the same host without extra payload")
                evidence["payload_bytes_after_preparation"] = 0
            if recovery_rejoin:
                evidence["replacement_guest_game_pid"] = replacement_pid
            (stage / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n",
                                                 encoding="utf-8")
            stage.rename(target)
        return evidence

    cache_relative = "lan-mod-archives/" + hashlib.sha256(root.encode()).hexdigest() + "/" + digest + ".zip"
    remote_cache = ANDROID_ACCEPTANCE_DATA + "/" + cache_relative
    if phase == "baseline" and not installed_only:
        cache_state = adb(guest_serial, "shell",
                          f"if [ -e '{remote_cache}' ]; then echo present; else echo absent; fi").strip()
        if cache_state != "absent":
            raise ValueError("baseline must start without the expected cached archive")

    workspace.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".capture-", dir=workspace) as temp:
        stage = Path(temp) / phase
        guest = stage / "guest"
        settings_path = guest / "config/modSettings.json"
        pull(guest_serial, "config/modSettings.json", settings_path)
        settings = json.loads(settings_path.read_text(encoding="utf-8"))
        if active_phase:
            verify_active_preset(settings)
        elif settings.get("lanSession") is not None:
            raise ValueError("guest still has a temporary LAN session; wait for restoration")
        inventory = adb(guest_serial, "shell", "ls", "-1a", ANDROID_ACCEPTANCE_DATA + "/Mods")
        installed = {name.lower() for name in inventory.splitlines()}
        if (root in installed) != installed_only or not {"lan-ci-fixture", "lan-guest-private"} <= installed:
            raise ValueError("unexpected private Mods inventory on the guest")
        (stage / "mods-inventory.txt").write_text(inventory, encoding="utf-8")

        fixture_files = ("Mods/lan-ci-fixture/mod.json", "Mods/lan-ci-fixture/assets/payload.bin",
                         "Mods/lan-guest-private/mod.json",
                         "Mods/lan-guest-private/Mods/units/mod.json")
        if installed_only:
            fixture_files += ("Mods/lan-ci-extra/mod.json", "Mods/lan-ci-extra/assets/payload.bin",
                              "Mods/lan-ci-extra/Mods/units/mod.json")
        for relative in fixture_files:
            pull(guest_serial, relative, guest / relative)
            if installed_only and phase == "baseline" and relative.startswith("Mods/lan-ci-extra/"):
                host_file = stage / "host" / relative
                pull(host_serial, relative, host_file)
                if host_file.read_bytes() != (guest / relative).read_bytes():
                    raise ValueError(f"installed-only guest mod differs from host: {relative}")
            if phase != "baseline" and (guest / relative).read_bytes() != (baseline / "guest" / relative).read_bytes():
                raise ValueError(f"original guest fixture changed: {relative}")

        baseline_settings = baseline / "guest/config/modSettings.json"
        if phase == "baseline":
            active = settings["presets"][settings["activePreset"]]["mods"]
            presets = settings["presets"]
            if ("lan-ci-fixture" in active or root in active or "lan-guest-private" not in active
                    or presets[settings["activePreset"]].get("settings", {}).get(
                        "lan-guest-private", {}).get("units") is not True
                    or presets.get("alternate", {}).get("settings", {}).get(
                        "lan-guest-private", {}).get("units") is not False):
                raise ValueError("baseline must activate the personal mod and submod, disable both host roots, "
                                 "and retain the alternate disabled submod setting")
            if installed_only and presets[settings["activePreset"]].get("settings", {}).get(root, {}).get("units") is not False:
                raise ValueError("installed-only baseline must disable the host submod")
            (stage / "devices.json").write_text(json.dumps(identity, indent=2), encoding="utf-8")
            evidence = {"phase": phase, "fresh_cache": True, "apk_sha256": host_apk,
                        "apk_matches_kit": expected_apk is not None}
            if installed_only:
                evidence["installed_only"] = True
            if native:
                (stage / "host-publication.log").write_text(native_host_log, encoding="utf-8")
                evidence.update(native_publication=True, sha256=digest, bytes=size)
        else:
            original = json.loads(baseline_settings.read_text(encoding="utf-8"))
            if not active_phase and any(settings[key] != original[key] for key in ("activePreset", "presets")):
                raise ValueError("guest personal preset was not fully restored")
            if phase == "loss-rejoin":
                replacement = json.loads((workspace / "loss-rejoin-result/evidence.json").read_text(encoding="utf-8"))
                if guest_process() == replacement["replacement_guest_game_pid"]:
                    raise ValueError("replacement guest has not relaunched to its personal preset")
            if installed_only and not active_phase and not restored_phase:
                result = workspace / (phase + "-result")
                match = verify_client_match_pair(result / "host.log", result / "guest.log")
                if read_host_payload_bytes(result / "host.log", digest, root) != 0:
                    raise ValueError("installed-only match transferred archive bytes")
                pull(guest_serial, "cache/VCMI_Client_log.txt", stage / "guest.log")
                verify_guest_runtime_mod_loads(stage / "guest.log", personal=True)
                evidence = {"phase": phase, "installed_only": True, "preset_restored": True,
                            "installed_mods_unchanged": True, "guest_personal_mods_loaded": True,
                            "host_payload_bytes": 0, "client_match_results": match}
                if phase == "loss-rejoin":
                    evidence["replacement_match_verified"] = True
                if phase == "repeat":
                    first_result = workspace / "first-result"
                    if read_host_payload_bytes(first_result / "host.log", digest, root) != 0:
                        raise ValueError("first installed-only match transferred archive bytes")
                    evidence.update(verify_manual_client_matches(
                        first_result / "host.log", first_result / "guest.log",
                        result / "host.log", result / "guest.log"))
                    evidence.update(both_rounds_result_screens_verified=True,
                                    first_host_payload_bytes=0, repeat_host_payload_bytes=0)
                (stage / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n",
                                                     encoding="utf-8")
                stage.rename(target)
                return evidence
            if installed_only:
                archive_evidence = {"installed_only": True, "installed_mods_unchanged": True}
            else:
                archive = guest / cache_relative
                pull(guest_serial, cache_relative, archive)
                with archive.open("rb") as source:
                    actual = hashlib.file_digest(source, "sha256").hexdigest()
                if actual != digest or archive.stat().st_size != size:
                    raise ValueError("guest cache does not match the fixture SHA-256 and size")
                archive_evidence = {"sha256": actual, "bytes": size}
            if prepared_only:
                pull(host_serial, "cache/VCMI_Client_log.txt", stage / "host.log")
                pull(guest_serial, "cache/VCMI_Client_log.txt", stage / "guest.log")
                content = (stage / "guest.log").read_text(encoding="utf-8", errors="replace")
                verify_guest_runtime_mod_loads(stage / "guest.log", personal=True, content=content)
                marker = "LAN archives prepared without join approval; waiting for manual join"
                if marker not in content:
                    raise ValueError("missing completed prepare-only preview marker")
                if read_host_payload_bytes(stage / "host.log", digest, root) != size:
                    raise ValueError("prepare-only capture requires exactly one complete archive payload")
                evidence = {"phase": phase, "prepared_without_join": True, "preset_unchanged": True,
                            "installed_mods_unchanged": True, "guest_personal_mods_loaded": True,
                            "host_payload_bytes": size, **archive_evidence,
                            "stop_before_prepare_observed": "LAN archive download stopped in preview; verified packages retained" in content[:content.rfind(marker)]}
                (stage / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
                stage.rename(target)
                return evidence
            if active_phase:
                colors = []
                if turn_phase:
                    guest_pid = guest_process()
                for serial, role in ((host_serial, "host"), (guest_serial, "guest")):
                    pull(serial, "cache/VCMI_Client_log.txt", stage / (role + ".log"))

                def fail_turn(reason):
                    # Preserve both sides of a stalled match without creating a PASS checkpoint.
                    failed = Path(tempfile.mkdtemp(prefix=phase + "-failed-", dir=workspace))
                    for role in ("host", "guest"):
                        shutil.copyfile(stage / (role + ".log"), failed / (role + ".log"))
                    # Keep process-scoped Android lifecycle/network evidence with
                    # the game logs. A paused SDL Activity and a live network
                    # timeout must be distinguishable when a remote turn stalls.
                    diagnostics = {}
                    for serial, role in ((host_serial, "host"), (guest_serial, "guest")):
                        detail = {}
                        diagnostics[role] = detail
                        try:
                            pid = (str(guest_pid) if role == "guest" else
                                   adb(serial, "shell", "pidof", "is.xyz.vcmi.lanacceptance").strip())
                            if not re.fullmatch(r"[1-9][0-9]*", pid):
                                raise ValueError("expected one running Android game process")
                            detail["pid"] = int(pid)
                            native_log = adb(serial, "logcat", "-d", "--pid=" + pid,
                                             "-v", "threadtime", "-s",
                                             "VCMILanActivity:I", "VCMI-network:W")
                            filename = role + "-native.log"
                            (failed / filename).write_text(native_log, encoding="utf-8")
                            detail["log"] = filename
                        except (OSError, ValueError, subprocess.CalledProcessError,
                                subprocess.TimeoutExpired) as error:
                            # Diagnostics are best effort; never mask the original
                            # match failure or discard the other device's logs.
                            detail["error"] = str(error)
                    (failed / "failure.json").write_text(json.dumps({
                        "phase": phase, "status": "NOT_PASS", "reason": reason,
                        "guest_game_pid_before_capture": guest_pid,
                        "native_diagnostics": diagnostics,
                    }, indent=2) + "\n", encoding="utf-8")
                    raise ValueError(f"{reason}; diagnostic logs retained at {failed}")

                for role in ("host", "guest"):
                    content = (stage / (role + ".log")).read_text(encoding="utf-8", errors="replace")
                    humans = re.findall(r"Player ([^\r\n]+?) will be lead by human\b", content)
                    if len(humans) != 1 or "Scenario result screen opened:" in content:
                        if turn_phase:
                            fail_turn(f"{role}: capture an unfinished {round_name} match after both players accept a turn")
                        if initial_loss:
                            raise ValueError("capture an unfinished first match before the interruption")
                        raise ValueError("capture an unfinished third match after restarting the host and guest")
                    if turn_phase:
                        initialized = content.index(f"Player {humans[0]} will be lead by human")
                        received = content.find(f"Human turn received for player {humans[0]}", initialized)
                        accepted = content.find(f"Human turn accepted for player {humans[0]}", received) if received >= 0 else -1
                        if accepted < 0:
                            state = "not received" if received < 0 else "received but not accepted"
                            fail_turn(f"{role} has not accepted its first gameplay turn ({state})")
                        if require_direct_turn:
                            modes = re.findall(r"Human turn confirmation mode for player "
                                               + re.escape(humans[0]) + r": ([^\r\n]+)",
                                               content[received:accepted])
                            if modes != ["direct"]:
                                fail_turn(f"{role}: expected direct network turn confirmation, got {modes}")
                        if require_second_turn:
                            second_received = content.find(f"Human turn received for player {humans[0]}", accepted)
                            second_accepted = content.find(f"Human turn accepted for player {humans[0]}",
                                                           second_received) if second_received >= 0 else -1
                            if second_accepted < 0:
                                fail_turn(f"{role} has not accepted its second gameplay turn")
                            if require_direct_turn:
                                modes = re.findall(r"Human turn confirmation mode for player "
                                                   + re.escape(humans[0]) + r": ([^\r\n]+)",
                                                   content[second_received:second_accepted])
                                if modes != ["direct"]:
                                    fail_turn(f"{role}: expected direct second turn confirmation, got {modes}")
                    colors.append(humans[0])
                if colors[0] == colors[1]:
                    raise ValueError("active match requires distinct human colors")
                if require_remote_movement:
                    for role, local_color, remote_color in (("host", colors[0], colors[1]),
                                                             ("guest", colors[1], colors[0])):
                        content = (stage / (role + ".log")).read_text(encoding="utf-8", errors="replace")
                        initialized = content.index(f"Player {local_color} will be lead by human")
                        marker = f"Hero movement applied for player {remote_color}"
                        lines = content[initialized:].splitlines()
                        if require_second_turn:
                            turn_marker = f"Server gives turn to {remote_color}"
                            remote_turns = [index for index, line in enumerate(lines) if line.endswith(turn_marker)]
                            if len(remote_turns) < 2:
                                fail_turn(f"{role} has not received the second turn of {remote_color}")
                            lines = lines[remote_turns[1] + 1:]
                            if not any(line.endswith(marker) for line in lines):
                                fail_turn(f"{role} has not applied a remote hero movement in the second turn of {remote_color}")
                        elif not any(line.endswith(marker) for line in lines):
                            fail_turn(f"{role} has not applied a remote hero movement for player {remote_color}")
                if require_map_resume:
                    try:
                        verify_guest_map_resume((stage / "guest.log").read_text(encoding="utf-8", errors="replace"),
                                                colors[1], colors[0])
                    except ValueError as error:
                        fail_turn(str(error))
                if require_waiting_guest_movement:
                    host_color, guest_color = colors
                    for role, local_color in zip(("host", "guest"), colors):
                        content = (stage / (role + ".log")).read_text(encoding="utf-8", errors="replace")
                        initialized = content.index(f"Player {local_color} will be lead by human")
                        lines = content[initialized:].splitlines()
                        guest_ends = [i for i, line in enumerate(lines)
                                      if line.endswith(f"Server ends turn of {guest_color}")]
                        if not guest_ends:
                            fail_turn(f"{role}: no server-confirmed guest end turn")
                        end = guest_ends[-1]
                        host_starts = [i for i, line in enumerate(lines[:end])
                                       if line.endswith(f"Server gives turn to {host_color}")]
                        if not host_starts or any(
                                line.endswith(f"Server ends turn of {host_color}")
                                for line in lines[host_starts[-1] + 1:]):
                            fail_turn(f"{role}: host must still be in the same active turn")
                        waiting = lines[end + 1:]
                        if any(line.endswith(f"Server gives turn to {guest_color}") for line in waiting):
                            fail_turn(f"{role}: guest has already started another turn")
                        moves = sum(line.endswith(f"Hero movement applied for player {host_color}")
                                    for line in waiting)
                        if moves < 2:
                            fail_turn(f"{role}: expected two host movements after guest ended its turn")
                if require_timed_turn:
                    for role, local_color in zip(("host", "guest"), colors):
                        content = (stage / (role + ".log")).read_text(encoding="utf-8", errors="replace")
                        accepted_marker = f"Human turn accepted for player {local_color}"
                        current_turn = content.rsplit(accepted_marker, 1)[1]
                        for color in colors:
                            values = [int(value) for value in re.findall(
                                r"Server sets turn timer \{turn: (-?\d+), base: -?\d+, battle: -?\d+, creature: -?\d+\} for "
                                + re.escape(color) + r"\s*$", current_turn, re.MULTILINE)]
                            if not any(previous > current > 0 for previous, current in zip(values, values[1:])):
                                fail_turn(f"{role} has not received a running turn clock for {color} after local acceptance")
                verify_guest_runtime_mod_loads(stage / "guest.log", personal=False)
                transferred = read_host_payload_bytes(stage / "host.log", digest, root)
                if turn_phase:
                    required_bytes = size if first_turn and not installed_only else 0
                    if transferred != required_bytes:
                        fail_turn(f"{round_name} turn requires {required_bytes} host payload bytes; log shows {transferred}")
                elif initial_loss:
                    if transferred != size:
                        raise ValueError("first-download loss requires the full initial archive payload")
                elif transferred != 0:
                    raise ValueError("connection-loss match must transfer zero archive bytes")
                if not turn_phase:
                    guest_pid = guest_process()
                before = relaunch_log()
                (stage / "guest-relaunch.log").write_text(before, encoding="utf-8")
                evidence = {"phase": phase, "temporary_preset_active": True,
                            "host_color": colors[0], "guest_color": colors[1],
                            "host_payload_bytes": transferred, "guest_game_pid": guest_pid,
                            **archive_evidence}
                if turn_phase:
                    if guest_process() != guest_pid:
                        fail_turn("guest game process changed during turn capture")
                    evidence["both_clients_accepted_gameplay_turn"] = True
                    if require_direct_turn:
                        evidence["both_clients_direct_turn_confirmation"] = True
                    if require_remote_movement:
                        evidence["both_clients_applied_remote_hero_movement"] = True
                    if require_second_turn:
                        evidence["both_clients_accepted_second_turn_and_applied_remote_movement"] = True
                    if require_timed_turn:
                        evidence["both_clients_received_both_running_turn_clocks"] = True
                    if require_waiting_guest_movement:
                        evidence["both_clients_applied_two_host_moves_after_guest_end_turn"] = True
                    if require_map_resume:
                        evidence["guest_map_animation_completed_and_turn_resumed"] = True
                if require_receive_timeout:
                    before_network = network_log(guest_pid)
                    (stage / "guest-network.log").write_text(before_network, encoding="utf-8")
                    if guest_process() != guest_pid:
                        raise ValueError("guest game process changed during active-match capture")
                    evidence["require_receive_timeout"] = True
            elif restored_phase:
                active = workspace / phase.replace("-restored", "-active")
                previous = json.loads((active / "evidence.json").read_text(encoding="utf-8"))
                old_pid = previous["guest_game_pid"]
                new_pid = guest_process()
                if new_pid == old_pid:
                    raise ValueError("guest game process has not restarted")
                before = (active / "guest-relaunch.log").read_text(encoding="utf-8")
                after = relaunch_log()
                if phase == "crash-restored":
                    receipt = json.loads((workspace / "controlled-guest-crash.json").read_text(encoding="utf-8"))
                    if (receipt.get("guest_game_pid_before_force_stop") != old_pid
                            or receipt.get("isolated_guest_force_stopped") is not True):
                        raise ValueError("missing controlled guest force-stop evidence")
                    if relaunch_events(after, old_pid) > relaunch_events(before, old_pid):
                        raise ValueError("guest performed a graceful relaunch instead of crash recovery")
                elif relaunch_events(after, old_pid) <= relaunch_events(before, old_pid):
                    raise ValueError("missing fresh Android personal-preset relaunch event for the old game PID")
                (stage / "guest-relaunch.log").write_text(after, encoding="utf-8")
                pull(guest_serial, "cache/VCMI_Client_log.txt", stage / "guest.log")
                verify_guest_runtime_mod_loads(stage / "guest.log", personal=True)
                if guest_process() != new_pid:
                    raise ValueError("guest game process changed during evidence capture")
                evidence = {"phase": phase, "preset_restored": True,
                            **archive_evidence, "prior_active_match_captured": True,
                            "old_guest_game_pid": old_pid, "guest_game_pid": new_pid,
                            "personal_relaunch_helper_observed": phase != "crash-restored",
                            "personal_client_initialized": True}
                if phase == "crash-restored":
                    evidence["controlled_guest_crash_recovered"] = True
                if previous.get("require_receive_timeout"):
                    before_network = (active / "guest-network.log").read_text(encoding="utf-8")
                    after_network = network_log(old_pid)
                    new_timeouts = receive_timeout_events(after_network) - receive_timeout_events(before_network)
                    if not new_timeouts:
                        raise ValueError("missing fresh TCP receive inactivity timeout from the old guest PID")
                    (stage / "guest-network.log").write_text(after_network, encoding="utf-8")
                    evidence["receive_timeout_observed"] = True
            else:
                evidence = None
            if evidence is not None:
                (stage / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n",
                                                     encoding="utf-8")
                stage.rename(target)
                return evidence
            # Prefer the host log captured at the result screen; it contains the
            # in-process server telemetry and survives a subsequent client restart.
            result = workspace / (phase + "-result")
            if result.is_dir():
                match = verify_client_match_pair(result / "host.log", result / "guest.log")
                shutil.copyfile(result / "host.log", stage / "host.log")
            else:
                match = None
                pull(host_serial, "cache/VCMI_Client_log.txt", stage / "host.log")
            pull(guest_serial, "cache/VCMI_Client_log.txt", stage / "guest.log")
            verify_guest_runtime_mod_loads(stage / "guest.log", personal=True)
            evidence = {"phase": phase, "preset_restored": True, "sha256": actual, "bytes": size,
                        "result_screens_captured": match is not None, "guest_personal_mods_loaded": True}
            if phase == "loss-rejoin":
                if match is None or read_host_payload_bytes(stage / "host.log", digest, root) != 0:
                    raise ValueError("replacement match must finish without transferring archives")
                evidence.update(replacement_match_verified=True, host_payload_bytes=0,
                                client_match_results=match, installed_mods_unchanged=True)
            if phase == "first-loss-rejoin":
                initial = json.loads((workspace / "first-loss-active/evidence.json").read_text(encoding="utf-8"))
                repeat_bytes = read_host_payload_bytes(stage / "host.log", digest, root)
                if initial.get("host_payload_bytes") != size or repeat_bytes != 0:
                    raise ValueError("recovery rejoin requires one full download followed by zero payload")
                evidence.update({"first_download_loss_rejoin_verified": True,
                                 "first_host_payload_bytes": size,
                                 "repeat_host_payload_bytes": repeat_bytes,
                                 "client_match_results": match})
            if phase == "repeat":
                evidence.update(verify_android_evidence(
                    guest, baseline_settings, first / "guest/config/modSettings.json",
                    first / "host.log", stage / "host.log", root, digest))
                first_result = workspace / "first-result"
                evidence["both_rounds_result_screens_verified"] = (
                    match is not None and first_result.is_dir())
                if evidence["both_rounds_result_screens_verified"]:
                    evidence.update(verify_manual_client_matches(
                        first_result / "host.log", first_result / "guest.log",
                        result / "host.log", result / "guest.log"))
        (stage / "evidence.json").write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
        stage.rename(target)
    return evidence


def interrupt_android_host(workspace: Path, expected_file: Path,
                           host_serial: str, guest_serial: str, timeout: int = 120, *, installed_only=False) -> dict:
    """Force-stop the isolated host during a verified live match; never restart the guest."""
    if timeout <= 0:
        raise ValueError("Android recovery timeout must be positive")
    package = "is.xyz.vcmi.lanacceptance"

    def adb(serial, *args):
        return subprocess.run(["adb", "-s", serial, *args], check=True,
                              capture_output=True, text=True, timeout=30).stdout.strip()

    active = capture_android_evidence("loss-active", workspace, expected_file,
                                      host_serial, guest_serial, installed_only=installed_only)
    host_pid = adb(host_serial, "shell", "pidof", package)
    guest_pid = adb(guest_serial, "shell", "pidof", package)
    if not re.fullmatch(r"[1-9][0-9]*", host_pid) or guest_pid != str(active["guest_game_pid"]):
        raise ValueError("host or guest process changed before the interruption")

    adb(host_serial, "shell", "am", "force-stop", package)
    if adb(host_serial, "shell", f"if pidof {package} >/dev/null; then echo running; else echo stopped; fi") != "stopped":
        raise ValueError("isolated Android host did not stop")

    deadline = time.monotonic() + timeout
    last_error = "guest recovery was not captured"
    while time.monotonic() < deadline:
        try:
            restored = capture_android_evidence("loss-restored", workspace, expected_file,
                                                host_serial, guest_serial, installed_only=installed_only)
        except (ValueError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as error:
            last_error = str(error)
            time.sleep(min(2, max(0, deadline - time.monotonic())))
            continue
        evidence = {"host_game_pid_before_force_stop": int(host_pid),
                    "isolated_host_force_stopped": True,
                    "guest_recovery": restored}
        (workspace.expanduser().resolve() / "controlled-host-loss.json").write_text(
            json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
        return evidence
    raise ValueError(f"guest did not demonstrate automatic recovery within {timeout}s: {last_error}; "
                     "preserve logs and use loss-restored to capture a late recovery")


def interrupt_android_guest(workspace: Path, expected_file: Path,
                            host_serial: str, guest_serial: str, *, installed_only=False) -> dict:
    """Force-stop only the isolated guest during a live match; restart it manually."""
    package = "is.xyz.vcmi.lanacceptance"

    def adb(serial, *args):
        return subprocess.run(["adb", "-s", serial, *args], check=True,
                              capture_output=True, text=True, timeout=30).stdout.strip()

    active = capture_android_evidence("crash-active", workspace, expected_file,
                                      host_serial, guest_serial, installed_only=installed_only)
    guest_pid = adb(guest_serial, "shell", "pidof", package)
    if guest_pid != str(active["guest_game_pid"]):
        raise ValueError("guest process changed before the force-stop")
    adb(guest_serial, "shell", "am", "force-stop", package)
    if adb(guest_serial, "shell", f"if pidof {package} >/dev/null; then echo running; else echo stopped; fi") != "stopped":
        raise ValueError("isolated Android guest did not stop")
    evidence = {"guest_game_pid_before_force_stop": int(guest_pid),
                "isolated_guest_force_stopped": True}
    (workspace.expanduser().resolve() / "controlled-guest-crash.json").write_text(
        json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    return evidence


def stage_manual_windows_runtime(binaries: Path, data: Path, config: Path, workspace: Path) -> Path:
    """Keep the per-executable Windows dirs.json separate from the shared build."""
    runtime = workspace / "windows-bin"
    paths = {
        "userDataPath": str(data),
        "userConfigPath": str(config / "vcmi"),
        "userCachePath": str(workspace / "cache"),
        "userLogsPath": str(workspace / "logs"),
        "userSavePath": str(data / "Saves"),
    }
    dirs = runtime / "config" / "dirs.json"
    if runtime.exists():
        if not dirs.is_file() or json.loads(dirs.read_text(encoding="utf-8")) != paths:
            raise ValueError("Windows runtime is not a matching isolated LAN profile")
        if not all((runtime / name).is_file() for name in ("VCMI_client.exe", "VCMI_server.exe")):
            raise ValueError("Windows LAN runtime is incomplete")
        return runtime
    if runtime.is_relative_to(binaries):
        raise ValueError("Windows workspace must be outside the build bin directory")
    for name in ("VCMI_client.exe", "VCMI_server.exe"):
        if not (binaries / name).is_file():
            raise ValueError(f"missing built executable: {binaries / name}")
    # Copy only engine binaries and repository runtime assets. The owner's
    # game resources are in the separate local data directory, never in the kit.
    runtime.mkdir()
    for entry in binaries.iterdir():
        if entry.is_file() and entry.suffix.lower() == ".dll":
            shutil.copy2(entry, runtime / entry.name)
    for name in ("VCMI_client.exe", "VCMI_server.exe"):
        shutil.copy2(binaries / name, runtime / name)
    for name in ("config", "Mods", "scripts"):
        shutil.copytree(binaries / name, runtime / name,
                        ignore=shutil.ignore_patterns("dirs.json"))
    dirs.write_text(json.dumps(paths), encoding="utf-8")
    return runtime


def run_manual(args: argparse.Namespace) -> int:
    capture_round = getattr(args, "capture_desktop_result", None)
    capture_loss = getattr(args, "capture_desktop_loss", None)
    repeat_host = getattr(args, "repeat_join_host", None)
    installed_only = getattr(args, "installed_only", False)
    native = getattr(args, "native_host_publication", False)
    round_name = getattr(args, "manual_round", None)
    later_round = round_name in ("repeat", "loss", "recovery")
    guest_later_round = args.manual_role == "guest" and later_round
    data, config, baseline = manual_session(
        args.assets_dir, args.workspace, args.manual_role,
        existing_only=args.verify_only or bool(capture_round) or bool(capture_loss) or bool(repeat_host)
        or later_round,
        fresh_only=bool(args.first_join_host), installed_only=installed_only,
        native_host_publication=native)
    installed_record = baseline.parent / "first-installed-only-evidence.json"
    if installed_only and (repeat_host or guest_later_round):
        if not installed_record.is_file():
            raise ValueError("record the first installed-only guest restoration before repeat join")
        verify_installed_only_state(data, config, baseline)
        verify_guest_runtime_mod_loads(baseline.parent / "desktop-evidence" / "first" / "restored.log",
                                       personal=True)
    elif repeat_host or guest_later_round:
        record = baseline.parent / "first-round-evidence.json"
        if not record.is_file():
            raise ValueError("record the first guest restoration before a repeat join")
        first = json.loads(record.read_text(encoding="utf-8"))
        if verify_manual_guest(data, config, baseline, first["sha256"]) != first:
            raise ValueError("first-round guest cache evidence differs before repeat join")
        if guest_later_round:
            verify_guest_runtime_mod_loads(
                baseline.parent / "desktop-evidence" / "first" / "restored.log", personal=True)
    if capture_loss:
        print(json.dumps(capture_desktop_loss(
            data, config, baseline, args.manual_role, capture_loss,
            expected_digest=args.expected_sha256, host_evidence=args.desktop_host_evidence,
            installed_only=installed_only), indent=2))
        if capture_loss == "active":
            print("Active match captured. Capture the other device before interrupting the host.")
        else:
            print("Personal runtime and installed mods verified without a download. "
                  "Independently confirm the host was lost during play." if installed_only else
                  "Personal runtime and cache recovered. Independently confirm the host was lost during play.")
        return 0
    if capture_round:
        print(json.dumps(capture_desktop_result(baseline.parent, args.manual_role, capture_round), indent=2))
        return 0
    if getattr(args, "verify_recovery", False):
        evidence = verify_desktop_recovery(data, config, baseline, args.desktop_host_evidence,
                                           args.expected_sha256, installed_only=installed_only)
        print(json.dumps(evidence, indent=2))
        print("Replacement match results, zero transfer and personal restoration verified. "
              "Independently confirm the new host process and separate LAN devices.")
        return 0
    if args.verify_only and installed_only:
        evidence = verify_installed_only_guest(
            data, config, baseline, args.desktop_host_evidence, args.expected_sha256)
        if args.record_first or not installed_record.is_file():
            capture_desktop_guest_restoration(baseline.parent, "first")
            evidence["guest_host_and_personal_mods_loaded"] = True
            if args.record_first:
                with installed_record.open("x", encoding="utf-8") as output:
                    json.dump({"sha256": args.expected_sha256.lower(), "first": evidence}, output, indent=2)
                evidence["first_round_recorded"] = True
        else:
            evidence["guest_host_and_personal_mods_loaded"] = True
            first = json.loads(installed_record.read_text(encoding="utf-8"))
            if first != {"sha256": args.expected_sha256.lower(), "first": evidence}:
                raise ValueError("first installed-only match evidence differs from the recorded round")
            first_dir = baseline.parent / "desktop-evidence" / "first"
            verify_guest_runtime_mod_loads(first_dir / "result" / "client.log", personal=False)
            verify_guest_runtime_mod_loads(first_dir / "restored.log", personal=True)
            repeat = verify_installed_only_guest(
                data, config, baseline, args.desktop_host_evidence, args.expected_sha256, round_name="repeat")
            capture_desktop_guest_restoration(baseline.parent, "repeat")
            evidence = {
                "preset_restored_after_both_rounds": True,
                "installed_mods_unchanged": True,
                "guest_host_and_personal_mods_loaded_after_both_rounds": True,
                "first_host_payload_bytes": first["first"]["host_payload_bytes"],
                "repeat_host_payload_bytes": repeat["host_payload_bytes"],
                "client_match_results": {"first": first["first"]["client_match_results"],
                                         "repeat": repeat["client_match_results"]}
            }
        print(json.dumps(evidence, indent=2))
        return 0
    if args.verify_only:
        round_name = "first" if args.record_first else "repeat"
        round_dir = baseline.parent / "desktop-evidence" / round_name
        host_evidence = getattr(args, "desktop_host_evidence", None)
        first_match = None
        if round_dir.exists() or host_evidence:
            restored = verify_manual_guest(data, config, baseline, args.expected_sha256)
            capture_desktop_guest_restoration(baseline.parent, round_name)
            if args.record_first and host_evidence:
                host_result = host_evidence / "first" / "result"
                guest_result = round_dir / "result"
                payload = read_host_payload_bytes(host_result / "server.log", restored["sha256"],
                                                  "lan-ci-extra")
                if payload != restored["bytes"]:
                    raise ValueError(f"first match transferred {payload} archive bytes; "
                                     f"expected {restored['bytes']}")
                first_match = {"first_host_payload_bytes": payload,
                               "client_match_results": {"first": verify_client_match_pair(
                                   host_result / "client.log", guest_result / "client.log")},
                               "guest_host_and_personal_mods_loaded": True}
        evidence = capture_manual_guest_round(data, config, baseline, args.expected_sha256,
                                              record_first=args.record_first)
        if first_match is not None:
            evidence.update(first_match)
        if args.first_host_log:
            evidence.update(verify_manual_host_transfers(args.first_host_log, args.repeat_host_log,
                                                        evidence["sha256"], evidence["bytes"]))
        if args.first_host_client_log:
            if not evidence["preset_restored_after_both_rounds"]:
                raise ValueError("record the first guest restoration before verifying both matches")
            evidence.update(verify_manual_client_matches(
                args.first_host_client_log, args.first_guest_client_log,
                args.repeat_host_client_log, args.repeat_guest_client_log))
        if host_evidence and not args.record_first:
            if not evidence["preset_restored_after_both_rounds"]:
                raise ValueError("record the first guest restoration before verifying both matches")
            evidence.update(verify_captured_desktop_rounds(
                args.desktop_host_evidence, baseline.parent / "desktop-evidence",
                evidence["sha256"], evidence["bytes"]))
        print(json.dumps(evidence, indent=2))
        if args.record_first:
            print("First-round restoration and cache recorded. Reuse this workspace for the repeat match.")
        elif not evidence["preset_restored_after_both_rounds"]:
            print("No first-round guest record; only current restoration was verified.")
        if first_match is not None:
            print("First round has client gameplay/result, guest restoration and host payload evidence. "
                  "Keep the original logs and independently confirm they belong to the same LAN match.")
        elif args.first_host_client_log or host_evidence:
            print("Both rounds have client gameplay/result, guest restoration and host payload evidence. "
                  "Keep the original logs and independently confirm they belong to the same LAN matches.")
        else:
            print("Host payload totals, if supplied, cover the archived logs only; "
                  "actual gameplay must be witnessed separately.")
        return 0
    if args.manual_map:
        map_path = stage_manual_acceptance_map(data, args.manual_map)
        print(f"Two-player acceptance map staged: {map_path}", flush=True)
    binaries = args.bin_dir.expanduser().resolve(strict=True)
    workspace = baseline.parent
    env = os.environ.copy()
    if os.name == "nt":
        binaries = stage_manual_windows_runtime(binaries, data, config, workspace)
        client = binaries / "VCMI_client.exe"
        server_log = workspace / "logs" / "VCMI_Server_log.txt"
        env["PATH"] = str(binaries) + os.pathsep + env.get("PATH", "")
    else:
        client = binaries / "vcmiclient"
        server_log = workspace / "cache" / "vcmi" / "VCMI_Server_log.txt"
        env.update({"XDG_DATA_HOME": str(data.parent), "XDG_CONFIG_HOME": str(config),
                    "XDG_CACHE_HOME": str(workspace / "cache")})
    if not client.is_file() or not os.access(client, os.X_OK):
        raise ValueError(f"missing built executable: {client}")
    if args.manual_role == "host":
        if native:
            if args.manual_round == "first":
                shares = data / "lan-mod-shares"
                for root in ("lan-ci-fixture", "lan-ci-extra"):
                    archive = shares / (root + ".zip")
                    if archive.exists() or archive.is_symlink():
                        raise ValueError("native first round requires an unpublished host profile")
                print("Create a LAN game and approve both generated fixture mod roots in the VCMI dialog. "
                      "Do not run the Python publisher. Wait until the guest sees the archive offer.", flush=True)
            else:
                print("Reuse the host workspace without replacing any published ZIP. "
                      "Capture the repeat match to check that both archive digests stayed identical.", flush=True)
            print("Capture the host result with --native-host-publication before dismissing the result screen. "
                  "Use the captured lan-ci-extra SHA-256 for guest verification.", flush=True)
        else:
            subprocess.run([
                sys.executable, str(Path(__file__).with_name("lan_mod_share.py")),
                "--active-from-settings", str(config / "vcmi" / "modSettings.json"),
                "--user-data", str(data), "--confirm-redistributable", "--replace-share"
            ], cwd=binaries, env=env, check=True)
            print("Keep the printed lan-ci-extra SHA-256 for the guest verification.")
        print("Create a LAN game in VCMI and choose LanTwoHumanAcceptanceMap if staged, "
              "or another map with at least two human slots. "
              f"After each match and before restarting the host, copy "
              f"{server_log} to a distinct file.")
    else:
        print("Join the host using the normal LAN menu. On first join inspect and approve "
              "the fixture transfer; on repeat join use the same workspace and host offer.")
    # Controlled LAN relaunch uses the profile's default log directory. Use it
    # from the first process too, so the advertised path is valid after rejoin.
    client_log = server_log.with_name("VCMI_Client_log.txt")
    print(f"Client log: {client_log}", flush=True)
    print("For full-match evidence, copy this file while the result screen is open, "
          "before dismissing it or restarting the client. Save each round separately.", flush=True)
    if round_name:
        begin_desktop_round(workspace, args.manual_role, round_name)
        if round_name == "loss":
            print("During the unfinished match, capture --capture-desktop-loss active on both devices "
                  "(guest also supplies --expected-sha256). Then interrupt the isolated host and "
                  "capture --capture-desktop-loss restored on the guest with the copied host evidence.", flush=True)
        else:
            print(f"While the result screen is open, run the same tool in a second terminal "
                  f"with --manual-role {args.manual_role} --workspace and --assets-dir as before, "
                  f"and --capture-desktop-result {round_name} (omit --manual-round).", flush=True)
    # Use the normal desktop UI and its production restart path, not staged tokens.
    command = [str(client), "--nointro"]
    if args.first_join_host:
        command.extend(["--lan-preview-host", args.first_join_host,
                        "--lan-preview-port", str(args.first_join_port)])
        if installed_only:
            print("Installed-only guest: use Join to activate the two installed, disabled roots. "
                  "No cache or relaunch token was pre-populated.", flush=True)
        else:
            print("Fresh guest: inspect the real host preview and explicitly approve its mod packages. "
                  "No cache, preset or relaunch token was pre-populated.", flush=True)
    if repeat_host:
        command.extend(["--lan-preview-host", repeat_host,
                        "--lan-preview-port", str(args.repeat_join_port)])
        if installed_only:
            print("Repeat installed-only guest: Join must activate the same disabled installed mods. "
                  "Host logs must confirm zero archive bytes again.", flush=True)
        else:
            print("Repeat guest: opening the live host preview with the recorded personal profile and cache. "
                  "Use Join on the unchanged offer; host logs must confirm zero archive bytes.", flush=True)
    if os.name == "nt":
        print("Wait for the relaunched client to exit before verifying the restored preset.", flush=True)
        return subprocess.run(command, cwd=binaries, env=env).returncode
    os.chdir(binaries)
    os.execve(str(client), command, env)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", type=Path,
                        help="full VCMI build bin/ with vcmitest, vcmiserver and vcmiclient")
    parser.add_argument("--assets-dir", type=Path,
                        help="your legally installed VCMI data directory containing Data/")
    gui_mode = parser.add_mutually_exclusive_group()
    gui_mode.add_argument("--start-map",
                          help="override the automatically generated three-human map with an owned "
                               "Maps/*.h3m or *.vmap (>=3 human slots)")
    gui_mode.add_argument("--lobby-only", action="store_true",
                          help="run the real SDL guest lobby-loss and rollback scenario without starting a map")
    gui_mode.add_argument("--fresh-match", action="store_true",
                          help="play the generated match with direct installed-only and first-download joins, "
                               "without injected offer changes or a guest crash")
    parser.add_argument("--drop-host", action="store_true",
                        help="terminate only the disposable host after day one and require both "
                             "real SDL clients to restore their original presets and complete a "
                             "replacement match without archive payload; combine with --fresh-match "
                             "to interrupt the first downloaded match")
    parser.add_argument("--silent-host", action="store_true",
                        help="pause the isolated Linux host after day one, or in the registered lobby "
                             "with --lobby-only, and require TCP timeout recovery")
    parser.add_argument("--timeout", type=int, default=900,
                        help="maximum seconds for the vcmitest run (default: 900)")
    parser.add_argument("--match-evidence", type=Path,
                        help="write a new asset-free JSON proof after a generated-map GUI match or host-loss scenario")
    parser.add_argument("--keep", action="store_true",
                        help="keep isolated test files and logs even on success")
    parser.add_argument("--manual-role", choices=("host", "guest"),
                        help="launch the normal GUI on a real LAN device with an isolated persistent profile")
    parser.add_argument("--native-host-publication", action="store_true",
                        help="manual host: approve publication in the GUI, capture native ZIPs and verify digest reuse")
    parser.add_argument("--installed-only", action="store_true",
                        help="manual guest with both required roots installed but disabled; verify zero-transfer matches")
    parser.add_argument("--workspace", type=Path,
                        help="persistent profile path for manual LAN testing; reuse for the second match")
    parser.add_argument("--first-join-host",
                        help="open a real host preview with a new, empty-cache desktop guest profile")
    parser.add_argument("--first-join-port", type=int,
                        help="TCP port for --first-join-host")
    parser.add_argument("--repeat-join-host",
                        help="open a live host preview using a recorded, restored desktop guest profile")
    parser.add_argument("--repeat-join-port", type=int,
                        help="TCP port for --repeat-join-host")
    parser.add_argument("--manual-map", type=Path,
                        help="stage the generated LanTwoHumanAcceptanceMap.h3m in the isolated desktop profile")
    parser.add_argument("--manual-round", choices=("first", "repeat", "loss", "recovery"),
                        help="mark a fresh desktop launch for result and transfer-log capture")
    parser.add_argument("--capture-desktop-result", choices=("first", "repeat", "recovery"),
                        help="capture live result logs from a marked desktop round before dismissing the screen")
    parser.add_argument("--capture-desktop-loss", choices=("active", "restored"),
                        help="capture an unfinished third match or the guest after witnessed host loss")
    parser.add_argument("--desktop-host-evidence", type=Path,
                        help="copied host desktop-evidence directory for final guest verification")
    parser.add_argument("--verify-only", action="store_true",
                        help="after leaving a manual guest session, check preset and cached ZIP")
    parser.add_argument("--verify-recovery", action="store_true",
                        help="with guest --verify-only, verify the finished replacement match after captured host loss")
    parser.add_argument("--record-first", action="store_true",
                        help="with --verify-only, record the guest restoration and installed-only or cache evidence after the first match")
    parser.add_argument("--expected-sha256",
                        help="host's printed lan-ci-extra digest for --verify-only")
    parser.add_argument("--first-host-log", type=Path,
                        help="complete VCMI_Server_log.txt copied after the first single-guest match")
    parser.add_argument("--repeat-host-log", type=Path,
                        help="complete VCMI_Server_log.txt copied after the repeat match")
    for round_name in ("first", "repeat"):
        for role in ("host", "guest"):
            parser.add_argument(f"--{round_name}-{role}-client-log", type=Path,
                                help="VCMI_Client_log.txt copied while the scenario result screen is open")
    parser.add_argument("--android-data", type=Path,
                        help="read-only Android acceptance app data root after the repeat match")
    parser.add_argument("--baseline", type=Path, help="guest modSettings.json before the first match")
    parser.add_argument("--first-restored", type=Path,
                        help="guest modSettings.json after the first match and restoration")
    parser.add_argument("--root-mod-id", help="one initially missing host root mod ID")
    parser.add_argument("--prepare-android-fixture", type=Path,
                        help="generate new host/guest test overlays without original game assets")
    parser.add_argument("--android-native-publication", action="store_true",
                        help="generate Android overlays without ZIPs; bind the host-generated archive at baseline")
    parser.add_argument("--android-installed-only", action="store_true",
                        help="deploy/capture Android matches and recovery with both host roots installed but disabled on the guest")
    parser.add_argument("--android-direct-control", action="store_true",
                        help="deploy/capture a control match with matching active mods, no sync or relaunch")
    parser.add_argument("--deploy-android-fixture", type=Path,
                        help="stage the APK-bound fixture on two fresh, stopped acceptance apps")
    parser.add_argument("--capture-android",
                        choices=("baseline", "prepared-only", "first-turn", "first-result", "first", "repeat-turn", "repeat-result", "repeat",
                                 "loss-active", "loss-restored", "loss-rejoin-result", "loss-rejoin", "crash-active", "crash-restored",
                                 "first-loss-active", "first-loss-restored",
                                 "first-loss-rejoin-result", "first-loss-rejoin"),
                        help="collect fixture evidence and optional live result screens from two ADB devices")
    parser.add_argument("--interrupt-android-host", action="store_true",
                        help="with loss-active, explicitly force-stop the isolated host and verify automatic guest recovery")
    parser.add_argument("--interrupt-android-guest", action="store_true",
                        help="with crash-active, explicitly force-stop only the isolated guest during gameplay")
    parser.add_argument("--require-android-receive-timeout", action="store_true",
                        help="with loss-active or first-loss-active, require a fresh native receive timeout at restoration")
    parser.add_argument("--require-android-direct-turn", action="store_true",
                        help="with first-turn or repeat-turn, require direct turn confirmation on both clients")
    parser.add_argument("--require-android-remote-movement", action="store_true",
                        help="with first-turn or repeat-turn, require both clients to apply a remote hero move")
    parser.add_argument("--require-android-second-turn", action="store_true",
                        help="with first-turn or repeat-turn, require both second turns and fresh remote moves")
    parser.add_argument("--require-android-timed-turn", action="store_true",
                        help="with first-turn or repeat-turn, require both clients to receive both running turn clocks")
    parser.add_argument("--require-android-waiting-guest-movement", action="store_true",
                        help="with first-turn or repeat-turn, require two fresh host moves on both clients after guest ends its turn")
    parser.add_argument("--require-android-map-resume", action="store_true",
                        help="with first-turn or repeat-turn, require guest hidden-map animation completion "
                             "while waiting, subsequent host movement, and next accepted guest turn")
    parser.add_argument("--host-serial", help="ADB serial of the acceptance host")
    parser.add_argument("--guest-serial", help="ADB serial of the acceptance guest")
    parser.add_argument("--fixture-expected", type=Path, help="generated fixture/expected.json")
    args = parser.parse_args()
    if args.match_evidence and (args.lobby_only or args.start_map or args.manual_role
                                or args.verify_only or args.capture_android or args.android_data
                                or args.prepare_android_fixture):
        parser.error("--match-evidence requires an automated generated-map GUI match")
    if args.native_host_publication and (args.manual_role != "host"
            or not (args.manual_round or args.capture_desktop_result or args.capture_desktop_loss) or args.verify_only
            or args.capture_android or args.android_data or args.prepare_android_fixture):
        parser.error("--native-host-publication requires a marked manual host round or result capture")
    if args.capture_desktop_loss or args.manual_round == "loss":
        if (not args.manual_role or not args.workspace
                or args.capture_android or args.android_data or args.prepare_android_fixture):
            parser.error("desktop loss requires an existing desktop profile")
        if args.capture_desktop_loss:
            if (args.manual_round or args.capture_desktop_result or args.verify_only
                    or args.first_join_host or args.repeat_join_host or args.manual_map or args.record_first):
                parser.error("desktop loss capture is separate from launch or match-result capture")
            if args.manual_role == "guest" and not args.expected_sha256:
                parser.error("desktop guest loss capture requires --expected-sha256")
            if args.capture_desktop_loss == "restored" and (args.manual_role != "guest" or not args.desktop_host_evidence):
                parser.error("restored loss capture requires guest and copied --desktop-host-evidence")
            if args.capture_desktop_loss == "active" and args.desktop_host_evidence:
                parser.error("active loss capture uses only the local device")
        elif args.first_join_host or args.repeat_join_host:
            parser.error("launch the loss round and join using the normal LAN menu")
    if args.verify_recovery and (args.manual_role != "guest" or not args.verify_only
            or not args.desktop_host_evidence or args.record_first or args.first_host_log or args.repeat_host_log
            or args.capture_desktop_loss or args.capture_desktop_result or args.manual_round):
        parser.error("--verify-recovery requires guest --verify-only and copied host evidence")
    if args.installed_only:
        if (args.manual_role != "guest" or args.first_host_log or args.repeat_host_log
                or args.capture_android or args.android_data or args.prepare_android_fixture):
            parser.error("--installed-only requires a manual desktop guest match")
        if args.repeat_join_host and args.manual_round not in ("repeat", "recovery"):
            parser.error("installed-only repeat join requires --manual-round repeat or recovery")
        if args.verify_only and not args.desktop_host_evidence:
            parser.error("installed-only verification requires --desktop-host-evidence")
    if args.manual_round or args.capture_desktop_result or args.desktop_host_evidence:
        if (not args.manual_role or not args.workspace or args.capture_android
                or args.android_data or args.prepare_android_fixture):
            parser.error("desktop round evidence requires a manual desktop profile")
        if args.manual_round and (args.verify_only or args.capture_desktop_result):
            parser.error("--manual-round requires a desktop launch")
        if args.capture_desktop_result and (args.verify_only or args.first_join_host
                                            or args.repeat_join_host or args.manual_map or args.expected_sha256):
            parser.error("--capture-desktop-result is a separate live result capture")
        if args.desktop_host_evidence and args.capture_desktop_loss != "restored" and (args.manual_role != "guest" or not args.verify_only
                                           or args.first_host_log or args.repeat_host_log):
            parser.error("--desktop-host-evidence requires guest --verify-only without explicit host logs")
    if args.first_join_host is not None or args.first_join_port is not None:
        if (not args.first_join_host or any(c.isspace() for c in args.first_join_host)
                or args.first_join_port is None or not 1 <= args.first_join_port <= 65535
                or args.manual_role != "guest" or args.verify_only or args.capture_android
                or args.android_data or args.prepare_android_fixture or args.manual_round in ("repeat", "recovery")):
            parser.error("--first-join-host and --first-join-port require a fresh desktop guest launch")
    if args.repeat_join_host is not None or args.repeat_join_port is not None:
        if (not args.repeat_join_host or any(c.isspace() for c in args.repeat_join_host)
                or args.repeat_join_port is None or not 1 <= args.repeat_join_port <= 65535
                or args.manual_role != "guest" or args.verify_only or args.capture_android
                or args.android_data or args.prepare_android_fixture or args.capture_desktop_result
                or args.first_join_host is not None or args.first_join_port is not None
                or args.manual_round == "first"):
            parser.error("--repeat-join-host and --repeat-join-port require a restored desktop guest launch")
    if args.android_installed_only and (args.capture_android or "").startswith("first-loss-"):
        parser.error("installed-only Android acceptance does not download archives")
    if args.interrupt_android_guest and args.capture_android != "crash-active":
        parser.error("--interrupt-android-guest requires --capture-android crash-active")
    if args.capture_android == "crash-active" and not args.interrupt_android_guest:
        parser.error("crash-active requires explicit --interrupt-android-guest")
    if args.interrupt_android_host and args.capture_android != "loss-active":
        parser.error("--interrupt-android-host requires --capture-android loss-active")
    if args.require_android_direct_turn and args.capture_android not in ("first-turn", "repeat-turn"):
        parser.error("--require-android-direct-turn requires first-turn or repeat-turn")
    if args.require_android_remote_movement and args.capture_android not in ("first-turn", "repeat-turn"):
        parser.error("--require-android-remote-movement requires first-turn or repeat-turn")
    if args.require_android_second_turn and args.capture_android not in ("first-turn", "repeat-turn"):
        parser.error("--require-android-second-turn requires first-turn or repeat-turn")
    if args.require_android_timed_turn and args.capture_android not in ("first-turn", "repeat-turn"):
        parser.error("--require-android-timed-turn requires first-turn or repeat-turn")
    if args.require_android_waiting_guest_movement and args.capture_android not in ("first-turn", "repeat-turn"):
        parser.error("--require-android-waiting-guest-movement requires first-turn or repeat-turn")
    if args.require_android_map_resume and args.capture_android not in ("first-turn", "repeat-turn"):
        parser.error("--require-android-map-resume requires first-turn or repeat-turn")
    if args.require_android_receive_timeout and (args.capture_android not in ("loss-active", "first-loss-active")
                                                 or args.interrupt_android_host):
        parser.error("--require-android-receive-timeout requires loss-active or first-loss-active without force-stop")
    if (args.fresh_match or args.drop_host) and args.silent_host:
        parser.error("--fresh-match and --drop-host cannot be combined with --silent-host")
    if args.drop_host and (args.lobby_only or args.start_map):
        parser.error("--drop-host requires the generated map")
    if args.silent_host and args.start_map:
        parser.error("--silent-host requires the generated map or --lobby-only")
    if (args.lobby_only or args.silent_host or args.fresh_match or args.drop_host) and (args.manual_role or args.verify_only or args.capture_android
                            or args.android_data or args.prepare_android_fixture):
        parser.error("GUI fault-injection and match modes require automated desktop GUI acceptance")
    if args.manual_map and (not args.manual_role or args.verify_only or args.capture_android
                            or args.android_data or args.prepare_android_fixture):
        parser.error("--manual-map requires a desktop manual launch")
    client_logs = (args.first_host_client_log, args.first_guest_client_log,
                   args.repeat_host_client_log, args.repeat_guest_client_log)
    if any(client_logs) and (args.desktop_host_evidence or not all(client_logs) or args.manual_role != "guest"
                             or not args.verify_only or args.record_first
                             or not args.first_host_log or not args.repeat_host_log
                             or args.capture_android or args.android_data
                             or args.prepare_android_fixture):
        parser.error("four client logs require repeat desktop guest --verify-only and both server logs")
    if args.record_first and (not args.verify_only or args.manual_role != "guest"
                              or args.first_host_log or args.repeat_host_log
                              or args.capture_android or args.android_data
                              or args.prepare_android_fixture):
        parser.error("--record-first requires desktop --manual-role guest --verify-only without host logs")
    if args.android_native_publication and not args.prepare_android_fixture:
        parser.error("--android-native-publication requires --prepare-android-fixture")
    if args.android_direct_control and (args.android_installed_only
            or not (args.deploy_android_fixture or args.capture_android in ("baseline", "first-turn", "first-result"))
            or args.require_android_direct_turn or args.require_android_remote_movement
            or (args.require_android_second_turn and args.capture_android != "first-turn")
            or args.require_android_timed_turn
            or args.require_android_waiting_guest_movement or args.require_android_receive_timeout):
        parser.error("--android-direct-control is a separate baseline/first-turn/first-result scenario")
    if args.android_installed_only and not (args.deploy_android_fixture or args.capture_android):
        parser.error("--android-installed-only requires Android deployment or capture")
    if args.deploy_android_fixture:
        if not args.host_serial or not args.guest_serial:
            parser.error("--deploy-android-fixture requires both ADB serials")
        if any((args.capture_android, args.fixture_expected, args.prepare_android_fixture,
                args.android_data, args.bin_dir, args.assets_dir, args.manual_role,
                args.verify_only, args.workspace, args.match_evidence)):
            parser.error("--deploy-android-fixture is a separate device setup mode")
        try:
            print(json.dumps(deploy_android_fixture(args.deploy_android_fixture,
                                                   args.host_serial, args.guest_serial,
                                                   installed_only=args.android_installed_only,
                                                   direct_control=args.android_direct_control), indent=2))
            print("Fixture staged. Start the isolated apps and follow the baseline capture instructions.")
            return 0
        except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError,
                subprocess.TimeoutExpired) as error:
            print(f"Android LAN fixture deployment failed: {error}", file=sys.stderr)
            return 1
    if args.capture_android:
        if not all((args.workspace, args.fixture_expected, args.host_serial, args.guest_serial)):
            parser.error("--capture-android requires --workspace, --fixture-expected and both ADB serials")
        if any((args.android_data, args.bin_dir, args.assets_dir, args.manual_role, args.verify_only,
                args.baseline, args.first_restored, args.root_mod_id, args.expected_sha256,
                args.first_host_log, args.repeat_host_log, args.prepare_android_fixture)):
            parser.error("--capture-android is a separate read-only device mode")
        try:
            if args.android_direct_control:
                evidence = capture_android_direct_control(args.capture_android, args.workspace,
                                                          args.fixture_expected, args.host_serial, args.guest_serial,
                                                          require_second_turn=args.require_android_second_turn,
                                                          require_map_resume=args.require_android_map_resume)
            elif args.interrupt_android_guest:
                evidence = interrupt_android_guest(args.workspace, args.fixture_expected,
                                                   args.host_serial, args.guest_serial,
                                                   installed_only=args.android_installed_only)
            elif args.interrupt_android_host:
                evidence = interrupt_android_host(args.workspace, args.fixture_expected,
                                                  args.host_serial, args.guest_serial, args.timeout,
                                                  installed_only=args.android_installed_only)
            else:
                evidence = capture_android_evidence(args.capture_android, args.workspace,
                                                    args.fixture_expected, args.host_serial,
                                                    args.guest_serial,
                                                    require_receive_timeout=args.require_android_receive_timeout,
                                                    installed_only=args.android_installed_only,
                                                    require_direct_turn=args.require_android_direct_turn,
                                                    require_remote_movement=args.require_android_remote_movement,
                                                    require_second_turn=args.require_android_second_turn,
                                                    require_timed_turn=args.require_android_timed_turn,
                                                    require_waiting_guest_movement=args.require_android_waiting_guest_movement,
                                                    require_map_resume=args.require_android_map_resume)
            print(json.dumps(evidence, indent=2))
            if args.android_direct_control:
                print("Direct-control checkpoint verified; this does not establish LAN mod-sync acceptance.")
            elif args.interrupt_android_guest:
                print("Isolated guest stopped. Open the game normally, then capture crash-restored.")
            elif args.capture_android == "prepared-only":
                print("Verified archive prepared with the personal preset still active. Join the same host without restarting it, then capture first-result.")
            elif args.capture_android == "crash-restored":
                print("Guest crash recovery and personal runtime mods verified." if args.android_installed_only
                      else "Guest crash recovery, personal runtime mods and persistent cache verified.")
            elif args.interrupt_android_host:
                print("Controlled host interruption and automatic guest recovery verified.")
            elif args.capture_android == "loss-active":
                print("Active LAN preset and unfinished third match recorded. Interrupt the host now.")
            elif args.capture_android == "first-loss-active":
                print("First-download match and full host payload recorded. Interrupt the host now.")
            elif args.capture_android in ("loss-restored", "first-loss-restored"):
                print("Original guest preset and installed files verified after the active-match capture."
                      if args.android_installed_only else
                      "Original guest preset and cached archive verified after the active-match capture.")
            elif args.capture_android == "loss-rejoin" and evidence.get("replacement_match_verified"):
                print("Replacement match after host loss, zero archive bytes and personal preset restoration verified.")
            elif args.capture_android == "first-loss-rejoin" and evidence.get("first_download_loss_rejoin_verified"):
                print("First-download loss recovery, completed rejoin match, zero repeat payload and restored guest verified.")
            elif evidence.get("installed_only") and evidence.get("preset_restored"):
                print("Both installed-only matches, zero archive bytes and exact restoration verified."
                      if evidence.get("both_rounds_result_screens_verified") else
                      "Installed-only match, zero archive bytes and personal preset restoration verified.")
            elif evidence.get("both_rounds_result_screens_verified"):
                print("Both rounds' client result screens, restoration and archive byte totals verified.")
            else:
                print("Device evidence collected; complete gameplay evidence requires both result captures.")
            return 0
        except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError,
                subprocess.TimeoutExpired) as error:
            print(f"Android LAN device capture failed: {error}", file=sys.stderr)
            return 1
    if args.fixture_expected or args.host_serial or args.guest_serial:
        parser.error("ADB options require --capture-android or --deploy-android-fixture")
    if args.prepare_android_fixture:
        if any((args.android_data, args.bin_dir, args.assets_dir, args.manual_role,
                args.workspace, args.verify_only, args.baseline, args.first_restored,
                args.root_mod_id, args.expected_sha256, args.first_host_log, args.repeat_host_log)):
            parser.error("--prepare-android-fixture is a separate generation mode")
        try:
            print(json.dumps(prepare_android_fixture(args.prepare_android_fixture,
                                                     native_publication=args.android_native_publication), indent=2))
            return 0
        except (OSError, ValueError, subprocess.CalledProcessError) as error:
            print(f"Android LAN fixture setup failed: {error}", file=sys.stderr)
            return 1
    if args.android_data:
        if not all((args.baseline, args.first_restored, args.root_mod_id, args.expected_sha256,
                    args.first_host_log, args.repeat_host_log)):
            parser.error("--android-data requires --baseline, --first-restored, --root-mod-id, "
                         "--expected-sha256 and both host logs")
        if args.manual_role or args.verify_only or args.workspace:
            parser.error("--android-data is a separate read-only verification mode")
        try:
            evidence = verify_android_evidence(args.android_data, args.baseline, args.first_restored,
                                               args.first_host_log, args.repeat_host_log,
                                               args.root_mod_id, args.expected_sha256)
            print(json.dumps(evidence, indent=2))
            print("Preset, cache and recorded transfer evidence verified; gameplay must be witnessed separately.")
            return 0
        except (OSError, ValueError, TypeError) as error:
            print(f"Android LAN evidence failed: {error}", file=sys.stderr)
            return 1
    if args.baseline or args.first_restored or args.root_mod_id:
        parser.error("Android evidence options require --android-data")
    if not args.bin_dir or not args.assets_dir:
        parser.error("--bin-dir and --assets-dir are required for desktop acceptance")
    if bool(args.first_host_log) != bool(args.repeat_host_log) or (args.first_host_log and not args.verify_only):
        parser.error("both host logs require --verify-only")
    if args.manual_role and not args.workspace:
        parser.error("--manual-role requires --workspace")
    if args.verify_only and (args.manual_role != "guest" or not args.expected_sha256):
        parser.error("--verify-only requires --manual-role guest and --expected-sha256")
    if not args.manual_role and (args.workspace or args.expected_sha256):
        parser.error("manual profile options require --manual-role")
    try:
        return run_manual(args) if args.manual_role else run(args)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError,
            subprocess.TimeoutExpired) as error:
        print(f"LAN GUI acceptance setup failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
