#!/usr/bin/env python3
"""Exercise the existing LAN integration suite on Windows with isolated host and guest data."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import time
import xml.etree.ElementTree as ET

from lan_gui_acceptance import write_fixture_mods
from lan_mod_share import active_mod_roots, publish


def configure_paths(binaries: Path, data: Path):
    # Windows resolves dirs.json relative to each executable, not XDG variables.
    config = data / "config"
    config.mkdir(parents=True, exist_ok=True)
    (binaries / "config" / "dirs.json").write_text(json.dumps({
        "userDataPath": str(data),
        "userConfigPath": str(config),
        "userCachePath": str(data / "cache"),
        "userLogsPath": str(data / "logs"),
        "userSavePath": str(data / "Saves"),
    }), encoding="utf-8")
    return config


def run_test(binaries: Path, reports: Path, name: str, pattern: str, env: dict):
    report = reports / (name + ".xml")
    with (reports / (name + ".log")).open("w", encoding="utf-8") as output:
        subprocess.run([
            str(binaries / "vcmitest.exe"), "--gtest_filter=" + pattern,
            "--gtest_color=no", "--gtest_output=xml:" + str(report),
        ], cwd=binaries, env=env, stdout=output, stderr=subprocess.STDOUT,
           timeout=600, check=True)
    return ET.parse(report).getroot()


def stage_test_binaries(source: Path, kit_archive: Path, workspace: Path) -> Path:
    # Validate the frozen distributable, not a second copy of the build output.
    extracted = workspace / "relocated-kit"
    shutil.unpack_archive(str(kit_archive), str(extracted), "zip")
    binaries = extracted / "lan-windows-gui-kit" / "bin"
    for name in ("VCMI_client.exe", "VCMI_server.exe", "VCMI_lib.dll"):
        if not (binaries / name).is_file():
            raise RuntimeError(f"Missing packaged executable or library: {name}")
    for name in ("config", "Mods", "scripts"):
        if not (binaries / name).is_dir():
            raise RuntimeError(f"Missing packaged runtime directory: {name}")
    # The test runner and its public test entities are intentionally not shipped
    # in the GUI kit. Add only these to the extracted test copy.
    shutil.copy2(source / "vcmitest.exe", binaries / "vcmitest.exe")
    shutil.copytree(source / "test" / "testdata", binaries / "test" / "testdata")
    return binaries


def run(args):
    source = args.binaries.resolve(strict=True)
    archive = args.archive.resolve(strict=True)
    workspace = args.workspace.resolve()
    workspace.mkdir(parents=True)
    binaries = source
    if args.kit_archive is not None:
        binaries = stage_test_binaries(source, args.kit_archive.resolve(strict=True), workspace)
    reports = workspace / "reports"
    reports.mkdir()
    guest_data = workspace / "guest"
    guest_data.mkdir()

    # Use only the same public fixture as the Linux validation. Never publish
    # or upload this game's resource files as LAN packages or CI artifacts.
    subprocess.run(["7z", "x", "-y", str(archive), "-o" + str(guest_data)],
                   check=True, timeout=300)
    write_fixture_mods(guest_data)
    if args.kit_archive is None:
        for name in ("config", "Mods", "scripts"):
            if not (binaries / name).exists():
                shutil.copytree(Path(name).resolve(strict=True), binaries / name)

    host_data = workspace / "host"
    shutil.copytree(guest_data, host_data)
    host_bin = workspace / "host-bin"
    # Separate executable directories are necessary for independent dirs.json.
    shutil.copytree(binaries, host_bin, ignore=shutil.ignore_patterns(
        "*.pdb", "*.lib", "*.exp", "*.ilk", "vcmitest.exe", "test"))
    # The real crash/recovery client owns its config, data, cache and logs.
    # It must not change the preset of vcmitest or the independent host.
    recovery_data = workspace / "recovery"
    shutil.copytree(guest_data, recovery_data)
    recovery_bin = workspace / "recovery-bin"
    shutil.copytree(host_bin, recovery_bin)
    recovery_config = configure_paths(recovery_bin, recovery_data)
    # The first TCP downloader owns this real client profile, initially missing the host root.
    staged_data = workspace / "staged-guest"
    shutil.copytree(guest_data, staged_data)
    shutil.rmtree(staged_data / "Mods" / "lan-ci-fixture")
    staged_bin = workspace / "staged-bin"
    shutil.copytree(host_bin, staged_bin)
    staged_config = configure_paths(staged_bin, staged_data)
    guest_config = configure_paths(binaries, guest_data)
    host_config = configure_paths(host_bin, host_data)
    settings_path = host_config / "modSettings.json"
    settings = {
        "activePreset": "default",
        "presets": {"default": {
            "mods": ["vcmi", "lan-ci-fixture", "lan-ci-extra"],
            "settings": {"lan-ci-extra": {"units": True}},
        }},
    }
    settings_path.write_text(json.dumps(settings), encoding="utf-8")
    roots = active_mod_roots(settings_path)
    if "lan-ci-fixture" not in roots:
        raise RuntimeError("The host did not select the staged guest's required mod")
    for root in roots:
        zip_path, _, _ = publish(root, host_data / "Mods", host_data)
        if zip_path.stat().st_size <= 65536:
            raise RuntimeError(f"Expected a multi-chunk fixture: {zip_path}")

    # The independent server must load the same test entities as vcmitest.
    shutil.copytree(binaries / "test" / "testdata" / "vcmi-test",
                    host_data / "Mods" / "vcmi-test")
    settings["presets"]["default"]["mods"].append("vcmi-test")
    settings_path.write_text(json.dumps(settings), encoding="utf-8")

    env = {key: value for key, value in os.environ.items()
           if not key.startswith("VCMI_LAN_TEST_")}
    env["SDL_AUDIODRIVER"] = "dummy"
    if args.kit_archive is not None:
        # Windows loads adjacent DLLs from each executable's directory.
        # Exclude Conan and the original build directory from runtime PATH.
        system = Path(os.environ["SystemRoot"])
        env["PATH"] = os.pathsep.join(map(str, (system / "System32", system)))
        print("Running the LAN suite against the extracted Windows GUI kit.", flush=True)
    with (reports / "client-help.log").open("w", encoding="utf-8") as output:
        subprocess.run([str(binaries / "VCMI_client.exe"), "--help"],
                       cwd=binaries, env=env, stdout=output,
                       stderr=subprocess.STDOUT, timeout=60, check=True)

    map_result = run_test(binaries, reports, "generated-map",
                          "TinyH3MBuilderTest.ThreeHumanLanStartMap:"
                          "TinyH3MBuilderTest.TwoHumanLanAcceptanceMap", env)
    for name in ("ThreeHumanLanStartMap", "TwoHumanLanAcceptanceMap"):
        case = next((item for item in map_result.iter("testcase")
                     if item.get("name") == name), None)
        if (case is None or case.get("status") != "run"
                or any(case.find(tag) is not None for tag in ("skipped", "failure", "error"))):
            raise RuntimeError(f"Required generated-map test did not pass: {name}")
    manual_maps = list((guest_data / "cache").rglob("LanTwoHumanAcceptanceMap.h3m"))
    if len(manual_maps) != 1 or manual_maps[0].stat().st_size == 0:
        raise RuntimeError("The real Windows vcmitest did not generate the two-player map")
    manual_output = workspace / "lan-two-player-map"
    manual_output.mkdir()
    manual_map = manual_output / manual_maps[0].name
    shutil.copyfile(manual_maps[0], manual_map)
    digest = hashlib.sha256(manual_map.read_bytes()).hexdigest()
    (manual_output / "SHA256SUMS").write_text(
        f"{digest}  {manual_map.name}\n", encoding="ascii")
    print(f"Generated two-player acceptance map SHA-256: {digest}", flush=True)
    maps = list((guest_data / "cache").rglob("LanThreeHumanStartMap.h3m"))
    if len(maps) != 1 or maps[0].stat().st_size == 0:
        raise RuntimeError("The real vcmitest did not generate the LAN map")
    for data in (guest_data, host_data):
        (data / "Maps").mkdir(exist_ok=True)
        shutil.copyfile(maps[0], data / "Maps" / maps[0].name)

    port = "3031" if args.active_loss else "3030"
    env.update({
        "VCMI_LAN_TEST_SERVER_HOST": "127.0.0.1",
        "VCMI_LAN_TEST_SERVER_PORT": port,
        "VCMI_LAN_TEST_REQUIRED_MOD": "lan-ci-fixture",
        "VCMI_LAN_TEST_SECOND_MOD": "lan-ci-extra",
        "VCMI_LAN_TEST_SECOND_SUBMOD": "lan-ci-extra.units",
        "VCMI_LAN_TEST_START_MAP": "MAPS/LANTHREEHUMANSTARTMAP.H3M",
        "VCMI_LAN_TEST_HOST_LOG": str(host_data / "logs" / "VCMI_Server_log.txt"),
        "VCMI_LAN_TEST_HOST_SHARE_DIR": str(host_data / "lan-mod-shares"),
        "VCMI_LAN_TEST_INSTALLED_ONLY_SHARE_REFRESH": "1",
        "VCMI_LAN_TEST_WINDOWS_RECOVERY_BIN": str(recovery_bin),
        "VCMI_LAN_TEST_WINDOWS_RECOVERY_CONFIG": str(recovery_config),
        "VCMI_LAN_TEST_WINDOWS_STAGED_BIN": str(staged_bin),
        "VCMI_LAN_TEST_WINDOWS_STAGED_CONFIG": str(staged_config),
    })
    with (reports / "host.log").open("w", encoding="utf-8") as output:
        host = subprocess.Popen([str(host_bin / "VCMI_server.exe"), "--port", port],
                                cwd=host_bin, env=env, stdout=output,
                                stderr=subprocess.STDOUT)
        try:
            # Do not probe by TCP: a connection without players can stop the host.
            time.sleep(10)
            if host.poll() is not None:
                raise RuntimeError(f"Real Windows server exited: {host.returncode}")
            env["VCMI_LAN_TEST_WINDOWS_MATCH_HOST_PID"] = str(host.pid)
            if args.active_loss:
                env["VCMI_LAN_TEST_INTERRUPT_ACTIVE_MATCH"] = "1"
            pattern = ("LanModSyncTest.RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview"
                       if args.active_loss else "LanModSyncTest.*")
            result = run_test(binaries, reports, "lan-tests", pattern, env)
            if host.wait(timeout=30) != 1:
                raise RuntimeError("Independent Windows host did not exit via the match-loss fixture")
            required_tests = ["RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview"]
            if not args.active_loss:
                required_tests += ["RealDesktopClientProcessesResumeInstalledModThenRecoverAfterCrash",
                                   "SilentTcpHostTriggersOptInGuestDisconnectButHeartbeatKeepsGuestConnected"]
            for required in required_tests:
                test = next((case for case in result.iter("testcase")
                             if case.get("name") == required), None)
                if (test is None or test.find("skipped") is not None
                        or test.find("failure") is not None or test.find("error") is not None
                        or test.get("status") != "run"):
                    raise RuntimeError(f"Required Windows integration test did not pass: {required}")
            live_host_test = next(case for case in result.iter("testcase")
                                  if case.get("name") == "RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview")
            required_properties = ["changedGameplayChecksumRegistrationRejected",
                                   "liveResolverRulesChecksumRegistrationRejected",
                                   "windowsTcpMountRecovery", "windowsRepeatCacheMountRecovery",
                                   "windowsRepeatCacheMountZeroPayload", "windowsRepeatCacheRegisteredZeroPayload",
                                   "windowsMixedInstalledCachedRecoveryZeroPayload",
                                   "installedOnlyMatchZeroPayload",
                                   "installedOnlyLiveOfferChangedDuringRelaunch"]
            if args.active_loss:
                required_properties += ["windowsMatchHostLossDuringTurn",
                                        "windowsTimedHostLossDuringPendingTurn",
                                        "windowsTimedHostMovesAfterGuestTurns",
                                        "windowsSimultaneousTurns"]
                if live_host_test.find("./properties/property[@name='negotiatedAndLegacyCompleteMatch']") is not None:
                    raise RuntimeError("Interrupted match unexpectedly reported a completed game")
            else:
                required_properties += ["negotiatedAndLegacyCompleteMatch", "windowsMatchHostLossAfterResult",
                                        "windowsTimedTurnConfirmations", "windowsTimedHostMovesAfterGuestTurns",
                                        "windowsSimultaneousTurns"]
            for property_name in required_properties:
                evidence = live_host_test.find(f"./properties/property[@name='{property_name}']")
                if evidence is None or evidence.get("value") != "passed":
                    raise RuntimeError(f"Required Windows live-host evidence missing: {property_name}")
                print(f"Windows live-host evidence: {property_name} passed", flush=True)
            if not args.active_loss:
                # The packaged client includes the recent cross-platform connection fixes.
                # Do not publish a green checkpoint if their real TCP test was skipped.
                tcp = next((case for case in result.iter("testcase")
                            if case.get("classname") == "LanModSyncTest"
                            and case.get("name") == "RealTcpLobbyPreviewTransportsLegacyAndOptInPacketsOnLoopback"), None)
                if (tcp is None or tcp.get("status") != "run"
                        or any(tcp.find(tag) is not None for tag in ("skipped", "failure", "error"))):
                    raise RuntimeError("Required Windows TCP cancellation/retry test did not pass")
                for name in ("boundedConnectImmediateRetry", "cancelledConnectImmediateRetry"):
                    proof = tcp.find(f"./properties/property[@name='{name}']")
                    if proof is None or proof.get("value") != "passed":
                        raise RuntimeError(f"Required Windows TCP evidence missing: {name}")
                    print(f"Windows TCP evidence: {name} passed", flush=True)
            cases = list(result.iter("testcase"))
            failures = sum(case.find("failure") is not None or case.find("error") is not None for case in cases)
            skipped = sum(case.find("skipped") is not None for case in cases)
            print(f"LanModSyncTest: {len(cases) - failures - skipped} passed, "
                  f"{failures} failed, {skipped} skipped ({len(cases)} total).", flush=True)
        finally:
            if host.poll() is None:
                host.terminate()
                host.wait(timeout=30)
            # Preserve the engine's rejection reason even when vcmitest fails.
            for role, data in (("host", host_data), ("guest", guest_data),
                               ("recovery", recovery_data), ("staged", staged_data)):
                for log in (data / "logs").iterdir() if (data / "logs").is_dir() else ():
                    if log.is_file() and log.suffix.lower() in (".txt", ".log"):
                        shutil.copyfile(log, reports / (role + "-" + log.stem + ".log"))
    print("Windows headless LAN integration completed; GUI/device LAN acceptance remains open.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binaries", type=Path, required=True)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--kit-archive", type=Path,
                        help="Run against an extracted copy of the frozen Windows GUI kit")
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--active-loss", action="store_true",
                        help="Require a second-day host failure before the victory objective")
    run(parser.parse_args())
