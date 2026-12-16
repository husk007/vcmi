"""Checks that the opt-in two-GUI acceptance setup never changes personal game data."""
import argparse
import hashlib
import json
import os
from pathlib import Path
from unittest.mock import patch
import subprocess
import shutil
import sys
import tempfile
import unittest
import zipfile

from utils.lan_gui_acceptance import (acceptance_environment, generate_synthetic_start_map,
                                      select_gui_start_map,
                                      owned_map_resource, required_gui_tests_passed, stage_fixture,
                                      missing_gui_match_evidence, REQUIRED_GUI_MATCH_PROPERTIES,
                                      FRESH_GUI_MATCH_PROPERTIES, REQUIRED_GUI_TESTS, write_gui_match_evidence,
                                      stage_host_runtime, prepare_native_host_share, native_host_archive_digest,
                                      verify_native_host_payload, manual_session, verify_manual_guest,
                                      stage_manual_windows_runtime, stage_manual_acceptance_map,
                                      capture_manual_guest_round, begin_desktop_round,
                                      capture_desktop_result, desktop_round_logs, capture_desktop_loss,
                                      capture_desktop_guest_restoration,
                                      verify_captured_desktop_rounds,
                                      verify_manual_host_transfers, verify_manual_client_matches,
                                      verify_android_evidence,
                                      prepare_android_fixture, capture_android_evidence, deploy_android_fixture,
                                      capture_android_direct_control,
                                      interrupt_android_host, interrupt_android_guest, ANDROID_ACCEPTANCE_DATA,
                                      run_manual, verify_installed_only_guest)

PUBLISHER = Path(__file__).with_name("lan_mod_share.py")


class LanGuiAcceptanceSetupTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.owned = self.base / "owned-game"
        (self.owned / "Data").mkdir(parents=True)
        (self.owned / "Data" / "H3sprite.lod").write_bytes(b"original game placeholder")
        (self.owned / "Mods" / "private").mkdir(parents=True)
        (self.owned / "Mods" / "private" / "mod.json").write_text("private", encoding="utf-8")

    def test_isolates_fixture_and_publishes_only_generated_mods(self):
        original = (self.owned / "Mods" / "private" / "mod.json").read_bytes()
        workspace = self.base / "session"
        data, config = stage_fixture(self.owned, workspace)
        self.assertTrue((data / "Data").is_symlink())
        self.assertFalse((data / "Mods" / "private").exists())
        self.assertEqual((self.owned / "Mods" / "private" / "mod.json").read_bytes(), original)
        settings = json.loads((config / "vcmi" / "modSettings.json").read_text())
        self.assertEqual(settings["presets"]["default"]["settings"]["lan-ci-extra"]["units"], True)
        published = subprocess.run([
            sys.executable, str(PUBLISHER), "--active-from-settings",
            str(config / "vcmi" / "modSettings.json"), "--user-data", str(data),
            "--confirm-redistributable"
        ], capture_output=True, text=True)
        self.assertEqual(published.returncode, 0, published.stderr)
        for name in ("lan-ci-fixture", "lan-ci-extra"):
            package = data / "lan-mod-shares" / (name + ".zip")
            self.assertGreater(package.stat().st_size, 65536)
            with zipfile.ZipFile(package) as archive:
                self.assertNotIn("H3sprite.lod", " ".join(archive.namelist()))
                self.assertTrue(all(entry.startswith(name + "/") for entry in archive.namelist()))
        self.assertEqual((self.owned / "Mods" / "private" / "mod.json").read_bytes(), original)

    def test_host_runtime_matches_test_library_without_sharing_guest_packages(self):
        workspace = self.base / "session"
        data, config = stage_fixture(self.owned, workspace)
        fixture = self.base / "bin" / "test" / "testdata" / "vcmi-test"
        fixture.mkdir(parents=True)
        (fixture / "mod.json").write_text('{"name": "VCMI test fixtures"}', encoding="utf-8")
        shares = data / "lan-mod-shares"
        shares.mkdir()
        (shares / "lan-ci-fixture.zip").write_bytes(b"fixture archive")
        host = stage_host_runtime(self.base / "bin", data, config, workspace)
        self.assertTrue((host / "Data").is_symlink())
        self.assertEqual((host / "Data").resolve(), (self.owned / "Data").resolve())
        self.assertTrue((host / "Mods" / "vcmi-test" / "mod.json").is_file())
        self.assertFalse((data / "Mods" / "vcmi-test").exists())
        self.assertFalse((host / "Mods" / "private").exists())
        self.assertFalse((host / "lan-mod-shares").is_symlink())
        self.assertFalse((host / "lan-mod-shares" / "vcmi-test.zip").exists())
        (host / "lan-mod-shares" / "lan-ci-fixture.zip").write_bytes(b"new host version")
        self.assertEqual((shares / "lan-ci-fixture.zip").read_bytes(), b"fixture archive")
        settings = json.loads((config / "vcmi" / "modSettings.json").read_text())
        self.assertIn("vcmi-test", settings["presets"]["default"]["mods"])

    def test_native_gui_host_publishes_only_the_second_fixture_and_requires_payload(self):
        workspace = self.base / "session"
        data, config = stage_fixture(self.owned, workspace)
        fixture = self.base / "bin" / "test" / "testdata" / "vcmi-test"
        fixture.mkdir(parents=True)
        (fixture / "mod.json").write_text('{"name": "VCMI test fixtures"}', encoding="utf-8")
        shares = data / "lan-mod-shares"
        shares.mkdir()
        (shares / "lan-ci-fixture.zip").write_bytes(b"first fixture")
        (shares / "lan-ci-extra.zip").write_bytes(b"second fixture")
        host = stage_host_runtime(self.base / "bin", data, config, workspace)
        prepare_native_host_share(host, config)
        native = host / "lan-mod-shares" / "lan-ci-extra.zip"
        self.assertFalse(native.exists())
        self.assertEqual((host / "lan-mod-shares" / "lan-ci-fixture.zip").read_bytes(), b"first fixture")
        self.assertEqual((shares / "lan-ci-extra.zip").read_bytes(), b"second fixture")
        self.assertEqual(json.loads((config / "vcmi" / "settings.json").read_text()),
                         {"server": {"lanShareApprovedRoots": ["lan-ci-extra"]}})
        self.assertFalse((self.owned / "settings.json").exists())
        with self.assertRaises(ValueError):
            native_host_archive_digest(host)
        # Simulate the real server's publication and telemetry only for tool testing.
        native.write_bytes(b"x" * 70000)
        digest = native_host_archive_digest(host)
        self.assertEqual(digest, hashlib.sha256(native.read_bytes()).hexdigest())
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}"
        payload = f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes=65536"
        verify_native_host_payload(host, offer + "\n" + payload, digest)
        for log in (offer, payload, offer + "\n" + payload.replace(digest, "0" * 64),
                    offer + "\n" + payload.replace("65536", "0")):
            with self.assertRaisesRegex(ValueError, "no verified payload"):
                verify_native_host_payload(host, log, digest)
        native.write_bytes(b"y" * 70000)
        with self.assertRaisesRegex(ValueError, "ZIP changed"):
            verify_native_host_payload(host, offer + "\n" + payload, digest)

    def test_licensed_acceptance_checks_real_mod_loading_in_isolated_paths(self):
        workspace = self.base / "session"
        config = workspace / "config"
        with patch.dict("os.environ", {"VCMI_LAN_TEST_SERVER_HOST": "192.0.2.2",
                                       "VCMI_LAN_TEST_SILENT_HOST_PID": "123",
                                       "VCMI_LAN_TEST_GUI_HOST_PID": "456",
                                       "VCMI_LAN_TEST_DROP_HOST_PID": "789",
                                       "VCMI_LAN_TEST_GUI_FRESH_MATCH": "1"}):
            env = acceptance_environment(workspace, config)
        self.assertNotIn("VCMI_LAN_TEST_SILENT_HOST_PID", env)
        self.assertNotIn("VCMI_LAN_TEST_GUI_HOST_PID", env)
        self.assertNotIn("VCMI_LAN_TEST_DROP_HOST_PID", env)
        self.assertNotIn("VCMI_LAN_TEST_GUI_FRESH_MATCH", env)
        self.assertEqual(env["VCMI_LAN_TEST_SERVER_HOST"], "127.0.0.1")
        self.assertEqual(env["VCMI_LAN_TEST_GUI_CLIENT"], "1")
        self.assertEqual(env["VCMI_LAN_TEST_HOST_LOG"],
                         str(workspace / "host-cache" / "vcmi" / "VCMI_Server_log.txt"))
        self.assertEqual(env["VCMI_LAN_TEST_COMPLETE_H3_DATA"], "1")
        self.assertEqual(env["XDG_CONFIG_HOME"], str(config))
        self.assertEqual(env["XDG_DATA_HOME"], str(workspace / "share"))
        self.assertEqual(env["XDG_CACHE_HOME"], str(workspace / "cache"))

    def test_optional_game_start_only_uses_owned_maps(self):
        maps = self.owned / "Maps"
        maps.mkdir()
        (maps / "Three Players.h3m").write_bytes(b"owned map placeholder")
        self.assertEqual(owned_map_resource(self.owned, "Maps/Three Players.h3m"),
                         "Maps/Three Players.h3m")
        self.assertEqual(owned_map_resource(self.owned, "Three Players.h3m"),
                         "Maps/Three Players.h3m")
        with self.assertRaises(ValueError):
            owned_map_resource(self.owned, "../outside.h3m")
        with self.assertRaises((ValueError, OSError)):
            owned_map_resource(self.owned, "missing.h3m")
        with patch.dict("os.environ", {"VCMI_LAN_TEST_START_MAP": "Maps/stale.h3m"}):
            env = acceptance_environment(self.base / "sandbox", self.base / "config")
        self.assertNotIn("VCMI_LAN_TEST_START_MAP", env)

    def test_lobby_only_mode_does_not_generate_or_select_a_map(self):
        workspace = self.base / "session"
        user_data, config = stage_fixture(self.owned, workspace)
        with patch.dict("os.environ", {"VCMI_LAN_TEST_START_MAP": "Maps/stale.h3m"}):
            env = acceptance_environment(workspace, config)
        with patch("utils.lan_gui_acceptance.generate_synthetic_start_map") as generate:
            self.assertIsNone(select_gui_start_map(self.base / "bin", user_data, workspace,
                                                   env, self.owned, lobby_only=True))
            generate.assert_not_called()
        self.assertNotIn("VCMI_LAN_TEST_START_MAP", env)
        with self.assertRaisesRegex(ValueError, "lobby-only"):
            select_gui_start_map(self.base / "bin", user_data, workspace, env,
                                 self.owned, lobby_only=True, start_map="Maps/any.h3m")

    def test_generated_gui_map_stays_off_the_owners_maps_directory(self):
        owned_maps = self.owned / "Maps"
        owned_maps.mkdir()
        personal_map = owned_maps / "personal.h3m"
        personal_map.write_bytes(b"owned original map")
        workspace = self.base / "session"
        user_data, config = stage_fixture(self.owned, workspace)
        self.assertTrue((user_data / "Maps").is_symlink())

        generated = workspace / "generated-map-cache" / "vcmi" / "Maps" / "LanThreeHumanStartMap.h3m"

        def fake_map_test(command, **options):
            self.assertIn("--gtest_filter=TinyH3MBuilderTest.ThreeHumanLanStartMap", command)
            self.assertEqual(options["env"]["XDG_CACHE_HOME"],
                             str(workspace / "generated-map-cache"))
            self.assertEqual(options["env"]["XDG_CONFIG_HOME"],
                             str(workspace / "generated-map-config"))
            map_config = Path(options["env"]["XDG_CONFIG_HOME"]) / "vcmi"
            map_config.mkdir(parents=True)
            (map_config / "settings.json").write_text("{}", encoding="utf-8")
            generated.parent.mkdir(parents=True, exist_ok=True)
            generated.write_bytes(b"synthetic three-human map")
            return subprocess.CompletedProcess(command, 0)

        with patch("utils.lan_gui_acceptance.subprocess.run", side_effect=fake_map_test) as run_test:
            resource = generate_synthetic_start_map(
                self.base / "bin", user_data, workspace, acceptance_environment(workspace, config))
        self.assertEqual(run_test.call_count, 1)
        self.assertEqual(resource, "Maps/LanThreeHumanStartMap.h3m")
        self.assertFalse((config / "vcmi" / "settings.json").exists())
        self.assertFalse((user_data / "Maps").is_symlink())
        self.assertEqual((user_data / resource).read_bytes(), b"synthetic three-human map")
        self.assertEqual(personal_map.read_bytes(), b"owned original map")
        self.assertFalse((owned_maps / "LanThreeHumanStartMap.h3m").exists())

    def test_generator_missing_map_rejects_gui_game_start(self):
        workspace = self.base / "session"
        user_data, config = stage_fixture(self.owned, workspace)
        with patch("utils.lan_gui_acceptance.subprocess.run",
                   return_value=subprocess.CompletedProcess([], 0)):
            with self.assertRaisesRegex(ValueError, "did not generate"):
                generate_synthetic_start_map(
                    self.base / "bin", user_data, workspace, acceptance_environment(workspace, config))

    def test_gui_acceptance_rejects_skips_even_on_green_gtest_exit(self):
        lobby = "LanModSyncTest.RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview"
        parsed_mod = "LanModSyncTest.RealDesktopClientMountsCachedHostZipThenRecoversPersonalPreset"
        installed = "LanModSyncTest.RealDesktopClientProcessesResumeInstalledModThenRecoverAfterCrash"
        both_passed = f"[       OK ] {lobby} (250 ms)\n[       OK ] {parsed_mod} (300 ms)"
        self.assertFalse(required_gui_tests_passed(both_passed))
        self.assertTrue(required_gui_tests_passed(both_passed + f"\n[       OK ] {installed} (100 ms)"))
        self.assertFalse(required_gui_tests_passed(both_passed + f"\n[  SKIPPED ] {installed} (0 ms)"))
        self.assertFalse(required_gui_tests_passed(f"[       OK ] {lobby} (250 ms)\n"
                                               f"[  SKIPPED ] {parsed_mod} (0 ms)\n"
                                               f"[       OK ] {installed} (100 ms)"))
        self.assertFalse(required_gui_tests_passed("[==========] 0 tests ran. (0 ms total)"))

    def test_generated_match_requires_all_properties_on_the_actual_host_test(self):
        report = self.base / "vcmitest.xml"
        required = REQUIRED_GUI_MATCH_PROPERTIES
        self.assertEqual(missing_gui_match_evidence(report), required)

        def write_report(properties, extra="", name="RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview"):
            entries = "".join(f'<property name="{key}" value="passed"/>' for key in properties)
            report.write_text(
                '<testsuites><testsuite name="LanModSyncTest">'
                f'<testcase classname="LanModSyncTest" name="{name}">'
                f'<properties>{entries}</properties>{extra}</testcase>'
                '</testsuite></testsuites>', encoding="utf-8")

        for marker in ("guiBothGuestsRecoveredRejectedStart", "guiBothGuestsFinishedLoadingBeforeGameplay",
                       "guiBothGuestsAppliedHostMovement", "guiBothGuestsAppliedSecondDayMovement"):
            write_report(required - {marker})
            self.assertEqual(missing_gui_match_evidence(report), {marker})
            write_report(FRESH_GUI_MATCH_PROPERTIES - {marker})
            self.assertEqual(missing_gui_match_evidence(report, fresh_match=True), {marker})
        write_report(required - {"guiRepeatSimultaneousTurns"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiRepeatSimultaneousTurns"})
        self.assertNotIn("guiRepeatSimultaneousTurns", FRESH_GUI_MATCH_PROPERTIES)
        write_report(required - {"guiRepeatTimedWaitingGuests"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiRepeatTimedWaitingGuests"})
        self.assertNotIn("guiRepeatTimedWaitingGuests", FRESH_GUI_MATCH_PROPERTIES)
        write_report(required - {"guiBothGuestsReloadedPersonalResourcesAfterMatch"})
        self.assertEqual(missing_gui_match_evidence(report),
                         {"guiBothGuestsReloadedPersonalResourcesAfterMatch"})
        write_report(required - {"guiArchiveTrustDeclineThenRetry"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiArchiveTrustDeclineThenRetry"})
        write_report(required - {"guiStoppedArchivePreviewRetry"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiStoppedArchivePreviewRetry"})
        self.assertNotIn("guiStoppedArchivePreviewRetry", FRESH_GUI_MATCH_PROPERTIES)
        write_report(required - {"guiCancelledPreviewPersonalReload"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiCancelledPreviewPersonalReload"})
        write_report(required - {"guiChangedGameplayContentPersonalReload"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiChangedGameplayContentPersonalReload"})
        write_report(required - {"guiInactiveContentMismatchBeforeRelaunch"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiInactiveContentMismatchBeforeRelaunch"})
        write_report(required - {"guiStaleArchiveConsentRefresh"})
        self.assertEqual(missing_gui_match_evidence(report), {"guiStaleArchiveConsentRefresh"})
        for marker in ("guiFullRoomRejoinPersonalReload", "guiFullRoomInstalledOnlyPlanRefresh",
                       "guiInstalledOnlyCapacityRaceExplicitJoin", "guiDirectCapacityRaceExplicitJoin",
                       "guiFullRoomRecoveredProfileExplicitJoin",
                       "guiRefusedPreviewPersonalReload", "guiRefusedProfileExplicitJoin"):
            write_report(required - {marker})
            self.assertEqual(missing_gui_match_evidence(report), {marker})
            self.assertNotIn(marker, FRESH_GUI_MATCH_PROPERTIES)
        write_report(required)
        self.assertFalse(missing_gui_match_evidence(report))
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True),
                         {"guiFreshArchivePayload", "guiFreshDownloadCompletedMatch",
                          "guiFreshInstalledOnlyDirectJoin", "guiFreshArchiveCapacityPauseManualJoin",
                          "guiFreshArchiveCapacityChangedBeforeConsent", "guiFullRoomPrepareOnlyRefresh",
                          "guiFullRoomStoppedPrepareOnlyRetry"})
        write_report(FRESH_GUI_MATCH_PROPERTIES)
        self.assertFalse(missing_gui_match_evidence(report, fresh_match=True))
        self.assertEqual(missing_gui_match_evidence(report),
                         {"guiFirstAndRepeatArchivePayload", "guiApprovedCachedFreshPreview",
                          "guiInstalledOnlyArchiveWithdrawalZeroPayload", "guiRejectedOfferThenExplicitJoin",
                          "guiArchiveTrustDeclineThenRetry", "guiStoppedArchivePreviewRetry",
                           "guiCancelledPreviewPersonalReload",
                          "guiChangedGameplayContentPersonalReload", "guiStaleArchiveConsentRefresh",
                          "guiInactiveContentMismatchBeforeRelaunch", "guiFullRoomRejoinPersonalReload",
                          "guiFullRoomInstalledOnlyPlanRefresh", "guiInstalledOnlyCapacityRaceExplicitJoin",
                          "guiDirectCapacityRaceExplicitJoin",
                          "guiFullRoomRecoveredProfileExplicitJoin",
                          "guiRefusedPreviewPersonalReload", "guiRefusedProfileExplicitJoin",
                          "guiRepeatSimultaneousTurns", "guiRepeatTimedWaitingGuests"})
        interruption_common = required - {"guiDownloadedGuestCompletedMatch",
                                          "guiBothGuestsReloadedPersonalResourcesAfterMatch",
                                          "guiNoArchivePayloadDuringMatch", "guiRepeatSimultaneousTurns",
                                          "guiRepeatTimedWaitingGuests"}
        for mode, marker in (("silent", "guiSilentHostLossPersonalReload"),
                             ("abrupt", "guiAbruptHostLossPersonalReload")):
            markers = {marker}
            if mode == "abrupt":
                markers |= {"guiRepeatHostLossRejoinedZeroPayload",
                            "guiRepeatHostLossReplacementMatchCompleted"}
            expected = interruption_common | markers
            write_report(expected - {"guiBothGuestsAppliedSecondDayMovement"})
            self.assertEqual(missing_gui_match_evidence(report, interruption=mode),
                             {"guiBothGuestsAppliedSecondDayMovement"})
            write_report(interruption_common)
            self.assertEqual(missing_gui_match_evidence(report, interruption=mode), markers)
            for missing_marker in markers | {"guiChangedGameplayContentPersonalReload"}:
                write_report(expected - {missing_marker})
                self.assertEqual(missing_gui_match_evidence(report, interruption=mode), {missing_marker})
            write_report(expected)
            self.assertFalse(missing_gui_match_evidence(report, interruption=mode))
            self.assertTrue(missing_gui_match_evidence(report))
            write_report(expected, "<skipped/>")
            self.assertEqual(missing_gui_match_evidence(report, interruption=mode), expected)
        fresh_loss = (FRESH_GUI_MATCH_PROPERTIES - {
            "guiFreshDownloadCompletedMatch", "guiDownloadedGuestCompletedMatch",
            "guiBothGuestsReloadedPersonalResourcesAfterMatch", "guiNoArchivePayloadDuringMatch",
        }) | {"guiAbruptHostLossPersonalReload", "guiFreshDownloadHostLossPersonalReload",
              "guiFreshDownloadHostLossRejoinedZeroPayload", "guiFreshDownloadHostLossReplacementMatchCompleted"}
        write_report(fresh_loss - {"guiFreshDownloadHostLossPersonalReload"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"),
                         {"guiFreshDownloadHostLossPersonalReload"})
        write_report(fresh_loss - {"guiFreshDownloadHostLossRejoinedZeroPayload"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"),
                         {"guiFreshDownloadHostLossRejoinedZeroPayload"})
        write_report(fresh_loss - {"guiFreshDownloadHostLossReplacementMatchCompleted"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"),
                         {"guiFreshDownloadHostLossReplacementMatchCompleted"})
        write_report(fresh_loss - {"guiFreshArchivePayload"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"),
                         {"guiFreshArchivePayload"})
        write_report(fresh_loss)
        self.assertFalse(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"))
        self.assertTrue(missing_gui_match_evidence(report, fresh_match=True))
        self.assertTrue(missing_gui_match_evidence(report, interruption="abrupt"))
        with self.assertRaisesRegex(ValueError, "requires abrupt host loss"):
            missing_gui_match_evidence(report, fresh_match=True, interruption="silent")
        write_report(FRESH_GUI_MATCH_PROPERTIES - {"guiFreshArchiveCapacityChangedBeforeConsent"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True),
                         {"guiFreshArchiveCapacityChangedBeforeConsent"})
        # Preparation in a full room is a separate first-download acceptance step.
        self.assertNotIn("guiFullRoomPrepareOnlyRefresh", required)
        write_report(FRESH_GUI_MATCH_PROPERTIES - {"guiFullRoomPrepareOnlyRefresh"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True),
                         {"guiFullRoomPrepareOnlyRefresh"})
        write_report(fresh_loss - {"guiFullRoomPrepareOnlyRefresh"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"),
                         {"guiFullRoomPrepareOnlyRefresh"})
        self.assertNotIn("guiFullRoomStoppedPrepareOnlyRetry", required)
        write_report(FRESH_GUI_MATCH_PROPERTIES - {"guiFullRoomStoppedPrepareOnlyRetry"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True),
                         {"guiFullRoomStoppedPrepareOnlyRetry"})
        write_report(fresh_loss - {"guiFullRoomStoppedPrepareOnlyRetry"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True, interruption="abrupt"),
                         {"guiFullRoomStoppedPrepareOnlyRetry"})
        write_report(FRESH_GUI_MATCH_PROPERTIES - {"guiNoArchivePayloadDuringMatch"})
        self.assertEqual(missing_gui_match_evidence(report, fresh_match=True),
                         {"guiNoArchivePayloadDuringMatch"})
        write_report(required)
        for tag in ("skipped", "failure", "error"):
            write_report(required, f"<{tag}/>")
            self.assertEqual(missing_gui_match_evidence(report), required)
        write_report(required, name="UnrelatedTest")
        self.assertEqual(missing_gui_match_evidence(report), required)
        report.write_text("<truncated", encoding="utf-8")
        self.assertEqual(missing_gui_match_evidence(report), required)

    def test_gui_match_exports_only_verified_asset_free_evidence(self):
        report = self.base / "vcmitest.xml"
        output = self.base / "evidence.json"
        log = "\n".join(f"[       OK ] {name} (1 ms)" for name in REQUIRED_GUI_TESTS)
        log += "\nprivate /home/owner/Heroes3/Data/H3sprite.lod"
        interruption_common = REQUIRED_GUI_MATCH_PROPERTIES - {
            "guiDownloadedGuestCompletedMatch", "guiBothGuestsReloadedPersonalResourcesAfterMatch",
            "guiNoArchivePayloadDuringMatch", "guiRepeatSimultaneousTurns",
            "guiRepeatTimedWaitingGuests"}
        fresh_loss = (FRESH_GUI_MATCH_PROPERTIES - {
            "guiFreshDownloadCompletedMatch", "guiDownloadedGuestCompletedMatch",
            "guiBothGuestsReloadedPersonalResourcesAfterMatch", "guiNoArchivePayloadDuringMatch",
        }) | {"guiAbruptHostLossPersonalReload", "guiFreshDownloadHostLossPersonalReload",
              "guiFreshDownloadHostLossRejoinedZeroPayload", "guiFreshDownloadHostLossReplacementMatchCompleted"}
        for fresh, interruption, mode, required in (
                (True, "abrupt", "first-download-host-loss", fresh_loss),
                (False, None, "repeat-cache", REQUIRED_GUI_MATCH_PROPERTIES),
                (True, None, "fresh-match", FRESH_GUI_MATCH_PROPERTIES),
                (False, "silent", "silent-host-loss",
                 interruption_common | {"guiSilentHostLossPersonalReload"}),
                (False, "abrupt", "abrupt-host-loss",
                 interruption_common | {"guiAbruptHostLossPersonalReload",
                                        "guiRepeatHostLossRejoinedZeroPayload",
                                        "guiRepeatHostLossReplacementMatchCompleted"})):
            properties = "".join(f'<property name="{name}" value="passed"/>' for name in required)
            report.write_text(
                '<testsuites><testsuite><testcase classname="LanModSyncTest" '
                'name="RealIndependentVCMIServerProvidesLegacyAndOptInLobbyPreview">'
                '<properties>' + properties +
                '<property name="privatePath" value="/home/owner/Heroes3/Data/H3sprite.lod"/>'
                '</properties></testcase></testsuite></testsuites>', encoding="utf-8")
            write_gui_match_evidence(report, log, output, fresh_match=fresh,
                                     interruption=interruption, native_host_digest="a" * 64)
            evidence = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(evidence["native_host_archive_sha256"], "a" * 64)
            self.assertEqual(evidence["mode"], mode)
            self.assertEqual(evidence["passed_properties"], sorted(required))
            self.assertEqual(evidence["passed_tests"], sorted(REQUIRED_GUI_TESTS))
            self.assertFalse(evidence["separate_device_lan_verified"])
            self.assertNotIn("owner", output.read_text(encoding="utf-8"))
            self.assertNotIn("privatePath", output.read_text(encoding="utf-8"))
            with self.assertRaises(FileExistsError):
                write_gui_match_evidence(report, log, output, fresh_match=fresh, interruption=interruption)
            output.unlink()
            if interruption is not None:
                # A genuine host-loss result cannot be relabelled as a completed match,
                # nor can the other interruption mode satisfy this proof.
                for wrong in (None, "abrupt" if interruption == "silent" else "silent"):
                    with self.assertRaisesRegex(ValueError, "incomplete GUI match evidence"):
                        write_gui_match_evidence(report, log, output, interruption=wrong)
                self.assertFalse(output.exists())
            with self.assertRaisesRegex(ValueError, "incomplete GUI match evidence"):
                write_gui_match_evidence(report, "", output, fresh_match=fresh, interruption=interruption)
            self.assertFalse(output.exists())
            report.write_text("<truncated", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "incomplete GUI match evidence"):
                write_gui_match_evidence(report, log, output, fresh_match=fresh, interruption=interruption)
            self.assertFalse(output.exists())

    def test_windows_manual_profiles_copy_owned_assets_and_isolate_executable_configuration(self):
        binaries = self.base / "build"
        binaries.mkdir()
        for name in ("VCMI_client.exe", "VCMI_server.exe", "vcmi.dll"):
            (binaries / name).write_bytes(b"engine binary placeholder")
        for name in ("config", "Mods", "scripts"):
            (binaries / name).mkdir()
        shared_dirs = binaries / "config" / "dirs.json"
        shared_dirs.write_text('{"personal": true}', encoding="utf-8")
        (binaries / "Data").mkdir()
        (binaries / "Data" / "unrelated.lod").write_bytes(b"not part of the engine")
        for role in ("host", "guest"):
            workspace = self.base / role
            data, config = stage_fixture(self.owned, workspace, copy_game_assets=True)
            self.assertFalse((data / "Data").is_symlink())
            self.assertEqual((data / "Data" / "H3sprite.lod").read_bytes(),
                             (self.owned / "Data" / "H3sprite.lod").read_bytes())
            self.assertFalse((data / "Mods" / "private").exists())
            runtime = stage_manual_windows_runtime(binaries, data, config, workspace)
            self.assertEqual(runtime, workspace / "windows-bin")
            self.assertEqual(stage_manual_windows_runtime(binaries, data, config, workspace), runtime)
            dirs = json.loads((runtime / "config" / "dirs.json").read_text(encoding="utf-8"))
            self.assertEqual(Path(dirs["userDataPath"]), data)
            self.assertEqual(Path(dirs["userConfigPath"]), config / "vcmi")
            self.assertEqual(Path(dirs["userCachePath"]), workspace / "cache")
            self.assertEqual(Path(dirs["userLogsPath"]), workspace / "logs")
            self.assertEqual(Path(dirs["userSavePath"]), data / "Saves")
            self.assertFalse((runtime / "Data").exists())
            self.assertTrue((runtime / "vcmi.dll").is_file())
            (data / "Data" / "H3sprite.lod").write_bytes(role.encode())
        self.assertEqual(shared_dirs.read_text(encoding="utf-8"), '{"personal": true}')
        self.assertEqual((self.owned / "Data" / "H3sprite.lod").read_bytes(), b"original game placeholder")
        self.assertNotEqual((self.base / "host/windows-bin/config/dirs.json").read_bytes(),
                            (self.base / "guest/windows-bin/config/dirs.json").read_bytes())

    @unittest.skipIf(sys.platform == "win32", "Linux execve and XDG profile test")
    def test_manual_guest_uses_same_profile_log_after_controlled_relaunch(self):
        binaries = self.base / "bin"
        binaries.mkdir()
        executable = binaries / "vcmiclient"
        executable.touch()
        executable.chmod(0o755)
        workspace = self.base / "guest"
        args = argparse.Namespace(assets_dir=self.owned, workspace=workspace,
                                  manual_role="guest", verify_only=False,
                                  first_join_host="192.0.2.2", first_join_port=3030,
                                  manual_map=None, bin_dir=binaries)
        with patch("utils.lan_gui_acceptance.os.chdir"), \
                patch("utils.lan_gui_acceptance.os.execve") as launch, \
                patch("builtins.print") as output:
            self.assertEqual(run_manual(args), 0)
        _, command, env = launch.call_args.args
        self.assertNotIn("--logLocation", command)
        self.assertEqual(command[-4:], ["--lan-preview-host", "192.0.2.2",
                                       "--lan-preview-port", "3030"])
        self.assertEqual(env["XDG_CACHE_HOME"], str(workspace / "cache"))
        expected = workspace / "cache" / "vcmi" / "VCMI_Client_log.txt"
        output.assert_any_call(f"Client log: {expected}", flush=True)
        self.assertFalse((workspace / "share" / "vcmi" / "lan-mod-archives").exists())
        # Repeat launch must retain the same isolated log destination.
        args.first_join_host = None
        with patch("utils.lan_gui_acceptance.os.chdir"), \
                patch("utils.lan_gui_acceptance.os.execve") as launch, \
                patch("builtins.print") as output:
            self.assertEqual(run_manual(args), 0)
        _, command, env = launch.call_args.args
        self.assertNotIn("--logLocation", command)
        self.assertEqual(env["XDG_CACHE_HOME"], str(workspace / "cache"))
        output.assert_any_call(f"Client log: {expected}", flush=True)

    def test_direct_repeat_preview_requires_recorded_restoration_and_unchanged_cache(self):
        binaries = self.base / "bin"
        binaries.mkdir()
        windows = sys.platform == "win32"
        if windows:
            for name in ("VCMI_client.exe", "VCMI_server.exe", "VCMI_lib.dll"):
                (binaries / name).write_bytes(b"engine binary placeholder")
            for name in ("config", "Mods", "scripts"):
                (binaries / name).mkdir()
        else:
            executable = binaries / "vcmiclient"
            executable.touch()
            executable.chmod(0o755)
        workspace = self.base / "guest"
        args = argparse.Namespace(assets_dir=self.owned, workspace=workspace,
                                  manual_role="guest", verify_only=False,
                                  first_join_host=None, first_join_port=None,
                                  repeat_join_host="192.0.2.2", repeat_join_port=3030,
                                  manual_map=None, bin_dir=binaries)
        with patch("utils.lan_gui_acceptance.os.chdir"), \
                patch("utils.lan_gui_acceptance.os.execve") as launch, \
                patch("utils.lan_gui_acceptance.subprocess.run",
                      return_value=subprocess.CompletedProcess([], 0)) as run:
            with self.assertRaisesRegex(ValueError, "profile does not exist"):
                run_manual(args)
            launch.assert_not_called()
            run.assert_not_called()
            data, config, baseline = manual_session(self.owned, workspace, "guest")
            with self.assertRaisesRegex(ValueError, "record the first guest restoration"):
                run_manual(args)
            launch.assert_not_called()
            run.assert_not_called()
            payload = b"host archive fixture"
            digest = hashlib.sha256(payload).hexdigest()
            cache = data / "lan-mod-archives" / hashlib.sha256(b"lan-ci-extra").hexdigest()
            cache.mkdir(parents=True)
            archive = cache / (digest + ".zip")
            archive.write_bytes(payload)
            first = capture_manual_guest_round(data, config, baseline, digest, record_first=True)
            self.assertEqual(run_manual(args), 0)
            if windows:
                launch.assert_not_called()
                run.assert_called_once()
                command = run.call_args.args[0]
                runtime = workspace.resolve() / "windows-bin"
                self.assertEqual(Path(command[0]), runtime / "VCMI_client.exe")
                self.assertEqual(run.call_args.kwargs["cwd"], runtime)
                self.assertEqual(Path(run.call_args.kwargs["env"]["PATH"].split(";")[0]), runtime)
                dirs = json.loads((runtime / "config" / "dirs.json").read_text(encoding="utf-8"))
                self.assertEqual(Path(dirs["userDataPath"]), data)
                self.assertEqual(Path(dirs["userConfigPath"]), config / "vcmi")
                self.assertEqual(Path(dirs["userLogsPath"]), workspace.resolve() / "logs")
                self.assertFalse((runtime / "Data").exists())
            else:
                run.assert_not_called()
                launch.assert_called_once()
                _, command, env = launch.call_args.args
                self.assertEqual(env["XDG_DATA_HOME"], str(data.parent))
                self.assertEqual(env["XDG_CONFIG_HOME"], str(config))
            self.assertEqual(command[-4:], ["--lan-preview-host", "192.0.2.2",
                                           "--lan-preview-port", "3030"])
            self.assertNotIn("--lan-relaunch-token", command)
            self.assertEqual(archive.stat().st_mtime_ns, first["cache_mtime_ns"])
            self.assertEqual((config / "vcmi" / "modSettings.json").read_bytes(), baseline.read_bytes())
            launch.reset_mock()
            run.reset_mock()
            archive.write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "SHA-256 does not match"):
                run_manual(args)
            launch.assert_not_called()
            run.assert_not_called()

    def test_marked_desktop_repeat_from_lan_menu_requires_restored_download_profile(self):
        binaries = self.base / "bin"
        binaries.mkdir()
        windows = sys.platform == "win32"
        if windows:
            for name in ("VCMI_client.exe", "VCMI_server.exe", "VCMI_lib.dll"):
                (binaries / name).write_bytes(b"engine binary placeholder")
            for name in ("config", "Mods", "scripts"):
                (binaries / name).mkdir()
        else:
            executable = binaries / "vcmiclient"
            executable.touch()
            executable.chmod(0o755)
        workspace = self.base / "menu-repeat"
        args = argparse.Namespace(assets_dir=self.owned, workspace=workspace,
                                  manual_role="guest", verify_only=False,
                                  first_join_host=None, first_join_port=None,
                                  repeat_join_host=None, repeat_join_port=None,
                                  manual_round="repeat", manual_map=None, bin_dir=binaries)
        with patch("utils.lan_gui_acceptance.os.chdir"), \
                patch("utils.lan_gui_acceptance.os.execve") as launch, \
                patch("utils.lan_gui_acceptance.subprocess.run",
                      return_value=subprocess.CompletedProcess([], 0)) as run:
            with self.assertRaisesRegex(ValueError, "profile does not exist"):
                run_manual(args)
            self.assertFalse(workspace.exists())
            data, config, baseline = manual_session(self.owned, workspace, "guest")
            first_dir = workspace / "desktop-evidence" / "first"
            (first_dir / "result").mkdir(parents=True)
            (first_dir / "result" / "client.log").write_text(
                "Player blue will be lead by human\nScenario result screen opened: defeat\n")
            with self.assertRaisesRegex(ValueError, "record the first guest restoration"):
                run_manual(args)
            payload = b"host archive fixture"
            digest = hashlib.sha256(payload).hexdigest()
            cache = data / "lan-mod-archives" / hashlib.sha256(b"lan-ci-extra").hexdigest()
            cache.mkdir(parents=True)
            archive = cache / (digest + ".zip")
            archive.write_bytes(payload)
            first = capture_manual_guest_round(data, config, baseline, digest, record_first=True)
            (first_dir / "restored.log").write_text(
                "Loading mod: OK (lan-guest-private)\n"
                "Loading mod: OK (lan-guest-private.units)\n"
                "Initialization of VCMI (together): 1\n")
            archive.write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "SHA-256 does not match"):
                run_manual(args)
            archive.write_bytes(payload)
            os.utime(archive, ns=(archive.stat().st_atime_ns, first["cache_mtime_ns"]))
            launch.assert_not_called()
            run.assert_not_called()
            self.assertFalse((workspace / "desktop-evidence" / "repeat").exists())
            self.assertEqual(run_manual(args), 0)
            if windows:
                launch.assert_not_called()
                run.assert_called_once()
                command = run.call_args.args[0]
            else:
                run.assert_not_called()
                launch.assert_called_once()
                command = launch.call_args.args[1]
            self.assertEqual(command[1:], ["--nointro"])
            self.assertTrue((workspace / "desktop-evidence" / "repeat" / "started.json").is_file())
            self.assertEqual(archive.stat().st_mtime_ns, first["cache_mtime_ns"])
            self.assertEqual((config / "vcmi" / "modSettings.json").read_bytes(), baseline.read_bytes())

    def test_first_download_desktop_record_requires_matching_host_payload_and_gameplay_when_supplied(self):
        workspace = self.base / "first-download"
        data, config, baseline = manual_session(self.owned, workspace, "guest")
        archive = b"host archive fixture"
        digest = hashlib.sha256(archive).hexdigest()
        cache = data / "lan-mod-archives" / hashlib.sha256(b"lan-ci-extra").hexdigest()
        cache.mkdir(parents=True)
        (cache / (digest + ".zip")).write_bytes(archive)
        host_evidence = self.base / "host-evidence"
        host_result = host_evidence / "first" / "result"
        guest_result = workspace / "desktop-evidence" / "first" / "result"
        host_result.mkdir(parents=True)
        guest_result.mkdir(parents=True)
        (host_result / "client.log").write_text(
            "Player red will be lead by human\nScenario result screen opened: victory\n")
        host_loads = "".join(f"Loading mod: OK ({mod})\n" for mod in
                             ("lan-ci-fixture", "lan-ci-extra", "lan-ci-extra.units"))
        (guest_result / "client.log").write_text(
            host_loads + "Player blue will be lead by human\nScenario result screen opened: defeat\n")
        live = desktop_round_logs(workspace, "guest")["client"]
        live.parent.mkdir(parents=True, exist_ok=True)
        live.write_text("Loading mod: OK (lan-guest-private)\n"
                        "Loading mod: OK (lan-guest-private.units)\n"
                        "Initialization of VCMI (together): 1\n")
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}\n"
        payload = f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes={len(archive)}\n"
        server = host_result / "server.log"
        record = workspace / "first-round-evidence.json"
        command = [sys.executable, str(PUBLISHER.with_name("lan_gui_acceptance.py")),
                   "--bin-dir", str(self.base), "--assets-dir", str(self.owned),
                   "--manual-role", "guest", "--workspace", str(workspace),
                   "--verify-only", "--record-first", "--expected-sha256", digest,
                   "--desktop-host-evidence", str(host_evidence)]
        server.write_text(offer)
        rejected = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(rejected.returncode, 1, rejected.stderr)
        self.assertIn("first match transferred 0 archive bytes", rejected.stderr)
        self.assertFalse(record.exists())
        server.write_text(offer + payload)
        (host_result / "client.log").write_text(
            "Player blue will be lead by human\nScenario result screen opened: victory\n")
        rejected = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(rejected.returncode, 1, rejected.stderr)
        self.assertIn("distinct human colors", rejected.stderr)
        self.assertFalse(record.exists())
        (host_result / "client.log").write_text(
            "Player red will be lead by human\nScenario result screen opened: victory\n")
        accepted = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(accepted.returncode, 0, accepted.stderr)
        evidence, _ = json.JSONDecoder().raw_decode(accepted.stdout)
        self.assertEqual(evidence["first_host_payload_bytes"], len(archive))
        self.assertTrue(evidence["guest_host_and_personal_mods_loaded"])
        self.assertEqual(evidence["client_match_results"]["first"]["guest"]["result"], "defeat")
        self.assertEqual(json.loads(record.read_text()), verify_manual_guest(data, config, baseline, digest))

    def test_installed_only_manual_match_checks_zero_transfer_and_full_restoration(self):
        workspace = self.base / "installed"
        data, config, baseline = manual_session(self.owned, workspace, "guest", installed_only=True)
        original = json.loads(baseline.read_text())
        for root in ("lan-ci-fixture", "lan-ci-extra"):
            self.assertTrue((data / "Mods" / root / "mod.json").is_file())
            self.assertNotIn(root, original["presets"]["personal"]["mods"])
        self.assertFalse(original["presets"]["personal"]["settings"]["lan-ci-extra"]["units"])
        self.assertFalse((data / "lan-mod-archives").exists())
        with self.assertRaisesRegex(ValueError, "matching manual LAN profile"):
            manual_session(self.owned, workspace, "guest")
        host_evidence = self.base / "host-evidence"
        host_result = host_evidence / "first" / "result"
        guest_result = workspace / "desktop-evidence" / "first" / "result"
        host_result.mkdir(parents=True)
        guest_result.mkdir(parents=True)
        (host_result / "client.log").write_text(
            "Player red will be lead by human\nScenario result screen opened: victory\n")
        (guest_result / "client.log").write_text(
            "Player blue will be lead by human\nScenario result screen opened: defeat\n")
        digest = "a" * 64
        server = host_result / "server.log"
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}\n"
        server.write_text(offer)
        evidence = verify_installed_only_guest(data, config, baseline, host_evidence, digest)
        self.assertEqual(evidence["host_payload_bytes"], 0)
        self.assertTrue(evidence["preset_restored"])
        self.assertTrue(evidence["installed_mods_unchanged"])
        server.write_text(offer + f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes=1\n")
        with self.assertRaisesRegex(ValueError, "transferred 1"):
            verify_installed_only_guest(data, config, baseline, host_evidence, digest)
        server.write_text(offer)
        settings = config / "vcmi" / "modSettings.json"
        current = json.loads(settings.read_text())
        current["presets"]["personal"]["settings"]["lan-ci-extra"]["units"] = True
        settings.write_text(json.dumps(current))
        with self.assertRaisesRegex(ValueError, "not fully restored"):
            verify_installed_only_guest(data, config, baseline, host_evidence, digest)
        settings.write_bytes(baseline.read_bytes())
        cache = data / "lan-mod-archives"
        cache.mkdir()
        (cache / "unexpected.zip").write_bytes(b"unexpected")
        with self.assertRaisesRegex(ValueError, "cached archives"):
            verify_installed_only_guest(data, config, baseline, host_evidence, digest)
        (cache / "unexpected.zip").unlink()
        (data / "Mods" / "lan-ci-extra" / "mod.json").write_text("changed")
        with self.assertRaisesRegex(ValueError, "original content"):
            verify_installed_only_guest(data, config, baseline, host_evidence, digest)

    def test_installed_only_desktop_repeat_requires_first_restoration_and_zero_payload_again(self):
        workspace = self.base / "installed-repeat"
        data, config, baseline = manual_session(self.owned, workspace, "guest", installed_only=True)
        host_evidence = self.base / "host-evidence"
        digest = "a" * 64
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}\n"
        host_loads = "".join(f"Loading mod: OK ({mod})\n" for mod in
                             ("lan-ci-fixture", "lan-ci-extra", "lan-ci-extra.units"))
        personal_loads = "".join(f"Loading mod: OK ({mod})\n" for mod in
                                 ("lan-guest-private", "lan-guest-private.units"))
        live_log = desktop_round_logs(workspace, "guest")["client"]
        live_log.parent.mkdir(parents=True, exist_ok=True)
        live_log.write_text(personal_loads + "Initialization of VCMI (together): 1\n")

        def stage_result(round_name):
            host_result = host_evidence / round_name / "result"
            guest_result = workspace / "desktop-evidence" / round_name / "result"
            host_result.mkdir(parents=True)
            guest_result.mkdir(parents=True)
            (host_result / "client.log").write_text(
                "Player red will be lead by human\nScenario result screen opened: victory\n")
            (guest_result / "client.log").write_text(
                host_loads + "Player blue will be lead by human\nScenario result screen opened: defeat\n")
            (host_result / "server.log").write_text(offer)
            return host_result / "server.log"

        args = argparse.Namespace(assets_dir=self.owned, workspace=workspace,
                                  manual_role="guest", installed_only=True, verify_only=True,
                                  first_join_host=None, repeat_join_host=None, record_first=True,
                                  desktop_host_evidence=host_evidence, expected_sha256=digest)
        repeat = argparse.Namespace(**vars(args))
        repeat.verify_only = False
        repeat.record_first = False
        repeat.repeat_join_host = "192.0.2.2"
        repeat.manual_round = "repeat"
        with self.assertRaisesRegex(ValueError, "record the first installed-only guest restoration"):
            run_manual(repeat)
        stage_result("first")
        with patch("builtins.print"):
            self.assertEqual(run_manual(args), 0)
        record = workspace / "first-installed-only-evidence.json"
        self.assertTrue(record.is_file())
        self.assertTrue((workspace / "desktop-evidence" / "first" / "restored.log").is_file())
        settings = config / "vcmi" / "modSettings.json"
        current = json.loads(settings.read_text())
        current["presets"]["personal"]["settings"]["lan-ci-extra"]["units"] = True
        settings.write_text(json.dumps(current))
        with self.assertRaisesRegex(ValueError, "not fully restored"):
            run_manual(repeat)
        settings.write_bytes(baseline.read_bytes())

        args.record_first = False
        with self.assertRaises(FileNotFoundError):
            run_manual(args)
        repeat_server = stage_result("repeat")
        repeat_server.write_text(offer + f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes=1\n")
        with self.assertRaisesRegex(ValueError, "transferred 1"):
            run_manual(args)
        repeat_server.write_text(offer)
        with patch("builtins.print") as result:
            self.assertEqual(run_manual(args), 0)
        evidence = json.loads(result.call_args.args[0])
        self.assertEqual(evidence["first_host_payload_bytes"], 0)
        self.assertEqual(evidence["repeat_host_payload_bytes"], 0)
        self.assertTrue(evidence["preset_restored_after_both_rounds"])
        self.assertTrue(evidence["guest_host_and_personal_mods_loaded_after_both_rounds"])
        self.assertEqual(set(evidence["client_match_results"]), {"first", "repeat"})
        self.assertTrue((workspace / "desktop-evidence" / "repeat" / "restored.log").is_file())
        self.assertFalse((data / "lan-mod-archives").exists())

    def test_manual_devices_use_separate_profiles_and_guest_starts_without_cache(self):
        host = self.base / "host"
        guest = self.base / "guest"
        host_data, host_config, _ = manual_session(self.owned, host, "host")
        guest_data, guest_config, baseline = manual_session(self.owned, guest, "guest")
        self.assertTrue((host_data / "Mods" / "lan-ci-extra" / "mod.json").is_file())
        self.assertTrue((guest_data / "Mods" / "lan-ci-fixture" / "mod.json").is_file())
        self.assertFalse((guest_data / "Mods" / "lan-ci-extra").exists())
        self.assertFalse((guest_data / "lan-mod-archives").exists())
        original = json.loads(baseline.read_text())
        self.assertNotIn("lan-ci-fixture", original["presets"]["personal"]["mods"])
        self.assertIn("lan-ci-fixture", original["presets"]["alternate"]["mods"])
        self.assertIn("lan-guest-private", original["presets"]["personal"]["mods"])
        self.assertTrue(original["presets"]["personal"]["settings"]["lan-guest-private"]["units"])
        self.assertFalse(original["presets"]["alternate"]["settings"]["lan-guest-private"]["units"])
        self.assertTrue((guest_data / "Mods/lan-guest-private/Mods/units/mod.json").is_file())
        self.assertNotIn("lanSession", original)
        self.assertNotEqual(host_config, guest_config)
        self.assertEqual(manual_session(self.owned, guest, "guest"),
                         (guest_data, guest_config, baseline))
        with self.assertRaisesRegex(ValueError, "matching manual LAN profile"):
            manual_session(self.owned, guest, "host")
        with self.assertRaisesRegex(ValueError, "outside the owned"):
            manual_session(self.owned, self.owned / "sandbox", "guest")
        with self.assertRaisesRegex(ValueError, "does not exist"):
            manual_session(self.owned, self.base / "missing", "guest", existing_only=True)
        self.assertFalse((self.owned / "sandbox").exists())

    def test_first_join_cannot_reuse_a_cached_or_prepared_profile(self):
        workspace = self.base / "fresh-guest"
        data, config, baseline = manual_session(self.owned, workspace, "guest", fresh_only=True)
        self.assertFalse((data / "lan-mod-archives").exists())
        self.assertFalse((data / "Mods" / "lan-ci-extra").exists())
        self.assertNotIn("lanSession", json.loads(baseline.read_text()))
        settings = config / "vcmi" / "modSettings.json"
        before = settings.read_bytes()
        cache = data / "lan-mod-archives"
        cache.mkdir()
        (cache / "sentinel").write_bytes(b"keep")
        with self.assertRaisesRegex(ValueError, "first join requires a new workspace"):
            manual_session(self.owned, workspace, "guest", fresh_only=True)
        self.assertEqual(settings.read_bytes(), before)
        self.assertEqual((cache / "sentinel").read_bytes(), b"keep")
        self.assertEqual(manual_session(self.owned, workspace, "guest"), (data, config, baseline))

    def test_manual_two_player_map_stays_in_both_isolated_profiles(self):
        maps = self.owned / "maps"
        maps.mkdir()
        owned = maps / "personal.h3m"
        owned.write_bytes(b"owned map")
        generated = self.base / "LanTwoHumanAcceptanceMap.h3m"
        generated.write_bytes(b"generated map")
        for role in ("host", "guest"):
            data, _config, _baseline = manual_session(self.owned, self.base / role, role)
            destination = stage_manual_acceptance_map(data, generated)
            self.assertEqual(destination.read_bytes(), b"generated map")
            self.assertFalse(destination.parent.is_symlink())
            self.assertTrue(destination.is_relative_to(data))
            self.assertEqual(stage_manual_acceptance_map(data, generated), destination)
            generated.write_bytes(b"different map")
            with self.assertRaisesRegex(ValueError, "differs"):
                stage_manual_acceptance_map(data, generated)
            self.assertEqual(destination.read_bytes(), b"generated map")
            generated.write_bytes(b"generated map")
        self.assertEqual(owned.read_bytes(), b"owned map")
        self.assertFalse((maps / generated.name).exists())

    def test_manual_guest_verification_checks_restoration_and_hash(self):
        data, config, baseline = manual_session(self.owned, self.base / "guest", "guest")
        payload = b"host archive fixture"
        digest = hashlib.sha256(payload).hexdigest()
        with self.assertRaisesRegex(ValueError, "not present"):
            verify_manual_guest(data, config, baseline, digest)
        cache = data / "lan-mod-archives" / hashlib.sha256(b"lan-ci-extra").hexdigest()
        cache.mkdir(parents=True)
        archive = cache / (digest + ".zip")
        archive.write_bytes(payload)
        first = verify_manual_guest(data, config, baseline, digest)
        self.assertTrue(first["preset_restored"])
        self.assertEqual(first["sha256"], digest)
        self.assertEqual(first["bytes"], len(payload))
        self.assertEqual(verify_manual_guest(data, config, baseline, digest), first)
        private = data / "Mods/lan-guest-private/Mods/units/mod.json"
        original_private = private.read_bytes()
        private.write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "original content"):
            verify_manual_guest(data, config, baseline, digest)
        private.write_bytes(original_private)
        archive.write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            verify_manual_guest(data, config, baseline, digest)
        archive.write_bytes(payload)
        settings = config / "vcmi" / "modSettings.json"
        current = json.loads(settings.read_text())
        current["activePreset"] = "alternate"
        settings.write_text(json.dumps(current))
        with self.assertRaisesRegex(ValueError, "not fully restored"):
            verify_manual_guest(data, config, baseline, digest)

    def test_manual_rounds_record_first_restoration_and_unchanged_cache(self):
        data, config, baseline = manual_session(self.owned, self.base / "guest", "guest")
        payload = b"host archive fixture"
        digest = hashlib.sha256(payload).hexdigest()
        cache = data / "lan-mod-archives" / hashlib.sha256(b"lan-ci-extra").hexdigest()
        cache.mkdir(parents=True)
        archive = cache / (digest + ".zip")
        archive.write_bytes(payload)
        settings = config / "vcmi" / "modSettings.json"
        record = baseline.parent / "first-round-evidence.json"
        self.assertFalse(capture_manual_guest_round(data, config, baseline, digest)
                         ["preset_restored_after_both_rounds"])
        unrestored = json.loads(baseline.read_text())
        unrestored["activePreset"] = "alternate"
        settings.write_text(json.dumps(unrestored))
        with self.assertRaisesRegex(ValueError, "not fully restored"):
            capture_manual_guest_round(data, config, baseline, digest, record_first=True)
        self.assertFalse(record.exists())
        settings.write_bytes(baseline.read_bytes())
        first = capture_manual_guest_round(data, config, baseline, digest, record_first=True)
        self.assertTrue(first["first_round_recorded"])
        with self.assertRaises(FileExistsError):
            capture_manual_guest_round(data, config, baseline, digest, record_first=True)
        repeat = capture_manual_guest_round(data, config, baseline, digest)
        self.assertTrue(repeat["preset_restored_after_both_rounds"])
        self.assertTrue(repeat["cache_unchanged_after_repeat"])
        original = json.loads(record.read_text())
        original["cache_mtime_ns"] -= 1
        record.write_text(json.dumps(original))
        with self.assertRaisesRegex(ValueError, "cache evidence differs"):
            capture_manual_guest_round(data, config, baseline, digest)

    def test_manual_host_logs_measure_first_and_repeat_payloads(self):
        digest = hashlib.sha256(b"fixture").hexdigest()
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}\n"
        chunk = f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes="
        first = self.base / "first-host.log"
        repeat = self.base / "repeat-host.log"
        first.write_text(offer + chunk + "65536\n" + chunk + "123\n")
        repeat.write_text(offer)
        self.assertEqual(verify_manual_host_transfers(first, repeat, digest, 65659),
                         {"first_host_payload_bytes": 65659, "repeat_host_payload_bytes": 0})
        repeat.write_text(offer + chunk + "1\n")
        with self.assertRaisesRegex(ValueError, "0 repeat payload"):
            verify_manual_host_transfers(first, repeat, digest, 65659)
        repeat.write_text("unrelated log")
        with self.assertRaisesRegex(ValueError, "expected archive offer"):
            verify_manual_host_transfers(first, repeat, digest, 65659)
        repeat.write_text(offer + "LAN archive payload: truncated")
        with self.assertRaisesRegex(ValueError, "incomplete archive payload"):
            verify_manual_host_transfers(first, repeat, digest, 65659)
        with self.assertRaisesRegex(ValueError, "separate files"):
            verify_manual_host_transfers(first, first, digest, 65659)

    def test_manual_client_matches_require_gameplay_and_complementary_results(self):
        logs = [self.base / name for name in
                ("first-host.log", "first-guest.log", "repeat-host.log", "repeat-guest.log")]

        def write(log, color, result):
            log.write_text(f"Player {color} will be lead by human\n"
                           f"Scenario result screen opened: {result}\n", encoding="utf-8")

        write(logs[0], "red", "victory")
        write(logs[1], "blue", "defeat")
        write(logs[2], "red", "defeat")
        write(logs[3], "blue", "victory")
        evidence = verify_manual_client_matches(*logs)["client_match_results"]
        self.assertEqual(evidence["first"]["guest"], {"color": "blue", "result": "defeat"})
        self.assertEqual(evidence["repeat"]["host"]["result"], "defeat")
        with self.assertRaisesRegex(ValueError, "four separate"):
            verify_manual_client_matches(logs[0], logs[1], logs[2], logs[0])
        write(logs[3], "red", "victory")
        with self.assertRaisesRegex(ValueError, "distinct human colors"):
            verify_manual_client_matches(*logs)
        write(logs[3], "blue", "defeat")
        with self.assertRaisesRegex(ValueError, "complementary results"):
            verify_manual_client_matches(*logs)
        logs[3].write_text("Player blue will be lead by human\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "followed by one result screen"):
            verify_manual_client_matches(*logs)
        write(logs[3], "blue", "victory")
        with logs[3].open("a", encoding="utf-8") as output:
            output.write("Scenario result screen opened: defeat\n")
        with self.assertRaisesRegex(ValueError, "followed by one result screen"):
            verify_manual_client_matches(*logs)

    def test_desktop_round_capture_preserves_live_results_across_log_replacement(self):
        host = self.base / "host"
        guest = self.base / "guest"
        digest = hashlib.sha256(b"fixture").hexdigest()
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}\n"
        payload = f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes=7\n"
        for workspace, role in ((host, "host"), (guest, "guest")):
            logs = desktop_round_logs(workspace, role)
            for path in logs.values():
                path.parent.mkdir(parents=True, exist_ok=True)
            logs["client"].write_text("Player red will be lead by human\n"
                                      "Scenario result screen opened: victory\n")
            if role == "host":
                logs["server"].write_text(offer)
            with self.assertRaisesRegex(ValueError, "capture the first"):
                begin_desktop_round(workspace, role, "repeat")
            begin_desktop_round(workspace, role, "first")
            with self.assertRaisesRegex(ValueError, "unchanged since round launch"):
                capture_desktop_result(workspace, role, "first")
            self.assertFalse((workspace / "desktop-evidence" / "first" / "result").exists())
            color = "red" if role == "host" else "blue"
            result = "victory" if role == "host" else "defeat"
            game_loads = ("Loading mod: OK (lan-ci-fixture)\n"
                          "Loading mod: OK (lan-ci-extra)\n"
                          "Loading mod: OK (lan-ci-extra.units)\n")
            personal_loads = ("Loading mod: OK (lan-guest-private)\n"
                              "Loading mod: OK (lan-guest-private.units)\n"
                              "Initialization of VCMI (together):\n")
            first_match = (f"First launch\nPlayer {color} will be lead by human\n"
                           f"Scenario result screen opened: {result}\n")
            logs["client"].write_text(first_match)
            if role == "guest":
                with self.assertRaisesRegex(ValueError, "runtime mod load mismatch"):
                    capture_desktop_result(workspace, role, "first")
                logs["client"].write_text(game_loads + first_match)
            if role == "host":
                logs["server"].write_text(offer + payload)
            capture = capture_desktop_result(workspace, role, "first")
            self.assertEqual(capture["result"], result)
            with self.assertRaisesRegex(ValueError, "already captured"):
                capture_desktop_result(workspace, role, "first")
            # A normal restore relaunch can overwrite the original client log.
            logs["client"].write_text("Personal resources reloaded\n")
            if role == "guest":
                with self.assertRaisesRegex(ValueError, "runtime mod load mismatch"):
                    capture_desktop_guest_restoration(workspace, "first")
                self.assertFalse((workspace / "desktop-evidence/first/restored.log").exists())
                logs["client"].write_text(personal_loads)
                capture_desktop_guest_restoration(workspace, "first")
            begin_desktop_round(workspace, role, "repeat")
            with self.assertRaises(ValueError):
                capture_desktop_result(workspace, role, "repeat")
            logs["client"].write_text((game_loads if role == "guest" else "") +
                                      f"Repeat launch\nPlayer {color} will be lead by human\n"
                                      f"Scenario result screen opened: {result}\n")
            if role == "host":
                logs["server"].write_text(offer)
            capture_desktop_result(workspace, role, "repeat")
            logs["client"].write_text("Personal resources reloaded again\n")
            if role == "guest":
                logs["client"].write_text(personal_loads)
                capture_desktop_guest_restoration(workspace, "repeat")
        evidence = verify_captured_desktop_rounds(host / "desktop-evidence",
                                                 guest / "desktop-evidence", digest, 7)
        self.assertEqual(evidence["first_host_payload_bytes"], 7)
        self.assertEqual(evidence["repeat_host_payload_bytes"], 0)
        self.assertEqual(evidence["client_match_results"]["repeat"]["guest"]["result"], "defeat")
        self.assertTrue(evidence["guest_host_and_personal_mods_loaded_after_both_rounds"])
        (guest / "desktop-evidence/repeat/restored.log").write_text("Initialization of VCMI (together):")
        with self.assertRaisesRegex(ValueError, "runtime mod load mismatch"):
            verify_captured_desktop_rounds(host / "desktop-evidence",
                                           guest / "desktop-evidence", digest, 7)

    def test_desktop_loss_round_requires_active_guest_and_restores_original_cache(self):
        self.check_desktop_loss_round(installed_only=False)

    def test_desktop_installed_only_loss_restores_preset_without_cache(self):
        self.check_desktop_loss_round(installed_only=True)

    def check_desktop_loss_round(self, *, installed_only):
        host = self.base / "loss-host"
        guest = self.base / "loss-guest"
        host_data, host_config, host_baseline = manual_session(self.owned, host, "host")
        data, config, baseline = manual_session(self.owned, guest, "guest", installed_only=installed_only)
        digest = hashlib.sha256(b"fixture").hexdigest()
        if installed_only:
            (guest / "first-installed-only-evidence.json").write_text(json.dumps({
                "sha256": digest, "first": {"host_payload_bytes": 0, "preset_restored": True}}))
        else:
            archive = data / "lan-mod-archives" / hashlib.sha256(b"lan-ci-extra").hexdigest() / (digest + ".zip")
            archive.parent.mkdir(parents=True)
            archive.write_bytes(b"fixture")
            capture_manual_guest_round(data, config, baseline, digest, record_first=True)
        for workspace, role in ((host, "host"), (guest, "guest")):
            with self.assertRaisesRegex(ValueError, "complete the repeat"):
                begin_desktop_round(workspace, role, "loss")
            result = workspace / "desktop-evidence" / "repeat" / "result"
            result.mkdir(parents=True)
            (result / "client.log").write_text("completed repeat")
            if role == "guest":
                (result.parent / "restored.log").write_text("personal")
            begin_desktop_round(workspace, role, "loss")
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digest}\n"
        host_logs = desktop_round_logs(host, "host")
        guest_log = desktop_round_logs(guest, "guest")["client"]
        host_logs["client"].parent.mkdir(parents=True)
        guest_log.parent.mkdir(parents=True)
        host_logs["client"].write_text("Player red will be lead by human\n")
        host_logs["server"].write_text(offer)
        guest_log.write_text("Loading mod: OK (lan-ci-fixture)\n"
                             "Loading mod: OK (lan-ci-extra)\n"
                             "Loading mod: OK (lan-ci-extra.units)\n"
                             "Player blue will be lead by human\n")
        capture_desktop_loss(host_data, host_config, host_baseline, "host", "active")
        with self.assertRaisesRegex(ValueError, "temporary host preset"):
            capture_desktop_loss(data, config, baseline, "guest", "active", expected_digest=digest,
                                 installed_only=installed_only)
        settings = config / "vcmi" / "modSettings.json"
        current = json.loads(baseline.read_text())
        current["lanSession"] = {"originalPresetName": "personal"}
        current["activePreset"] = "__vcmi_lan_session"
        current["presets"]["__vcmi_lan_session"] = {
            "mods": ["vcmi", "lan-ci-fixture", "lan-ci-extra"],
            "settings": {"lan-ci-extra": {"units": True}}}
        settings.write_text(json.dumps(current))
        capture_desktop_loss(data, config, baseline, "guest", "active", expected_digest=digest,
                                 installed_only=installed_only)
        with self.assertRaisesRegex(ValueError, "not fully restored"):
            capture_desktop_loss(data, config, baseline, "guest", "restored",
                                 expected_digest=digest, host_evidence=host / "desktop-evidence",
                                 installed_only=installed_only)
        settings.write_bytes(baseline.read_bytes())
        guest_log.write_text("Loading mod: OK (lan-guest-private)\n"
                             "Loading mod: OK (lan-guest-private.units)\n"
                             "Initialization of VCMI (together):\n")
        captured_server = host / "desktop-evidence/loss/active/server.log"
        captured_server.write_text(offer + f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes=7\n")
        with self.assertRaisesRegex(ValueError, "transferred archives"):
            capture_desktop_loss(data, config, baseline, "guest", "restored",
                                 expected_digest=digest, host_evidence=host / "desktop-evidence",
                                 installed_only=installed_only)
        captured_server.write_text(offer)
        if installed_only:
            private = data / "Mods" / "lan-ci-extra" / "mod.json"
            original = private.read_bytes()
            private.write_bytes(original + b"changed")
            with self.assertRaisesRegex(ValueError, "original content"):
                capture_desktop_loss(data, config, baseline, "guest", "restored",
                                     expected_digest=digest, host_evidence=host / "desktop-evidence",
                                     installed_only=True)
            private.write_bytes(original)
            cache = data / "lan-mod-archives"
            cache.mkdir()
            (cache / "unexpected.zip").write_bytes(b"unexpected")
            with self.assertRaisesRegex(ValueError, "cached archives"):
                capture_desktop_loss(data, config, baseline, "guest", "restored",
                                     expected_digest=digest, host_evidence=host / "desktop-evidence",
                                     installed_only=True)
            shutil.rmtree(cache)
            result = subprocess.run([
                sys.executable, str(PUBLISHER.with_name("lan_gui_acceptance.py")),
                "--bin-dir", str(self.base), "--assets-dir", str(self.owned),
                "--workspace", str(guest), "--manual-role", "guest", "--installed-only",
                "--capture-desktop-loss", "restored", "--expected-sha256", digest,
                "--desktop-host-evidence", str(host / "desktop-evidence")
            ], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            evidence, _ = json.JSONDecoder().raw_decode(result.stdout)
            self.assertTrue(evidence["installed_only"])
            self.assertTrue(evidence["cache_empty"])
            self.assertFalse((data / "lan-mod-archives").exists())
            self.assertNotIn("cache_unchanged", evidence)
        else:
            evidence = capture_desktop_loss(data, config, baseline, "guest", "restored",
                                            expected_digest=digest, host_evidence=host / "desktop-evidence")
            self.assertTrue(evidence["cache_unchanged"])
        self.assertTrue(evidence["preset_restored"])
        self.assertTrue(evidence["host_loss_requires_operator_confirmation"])
        self.assertEqual(evidence["host_payload_bytes_before_interruption"], 0)

        # A new match on a replacement host must complete on both devices, not merely join.
        for workspace, role in ((host, "host"), (guest, "guest")):
            begin_desktop_round(workspace, role, "recovery")
            with self.assertRaisesRegex(ValueError, "unchanged since round launch"):
                capture_desktop_result(workspace, role, "recovery")
        host_logs["client"].write_text("Replacement host\nPlayer red will be lead by human\n"
                                       "Scenario result screen opened: victory\n")
        host_logs["server"].write_text(offer + "Replacement host started\n")
        guest_log.write_text("Loading mod: OK (lan-ci-fixture)\n"
                             "Loading mod: OK (lan-ci-extra)\n"
                             "Loading mod: OK (lan-ci-extra.units)\n"
                             "Player blue will be lead by human\n"
                             "Scenario result screen opened: defeat\n")
        capture_desktop_result(host, "host", "recovery")
        capture_desktop_result(guest, "guest", "recovery")
        guest_log.write_text("Loading mod: OK (lan-guest-private)\n"
                             "Loading mod: OK (lan-guest-private.units)\n"
                             "Initialization of VCMI (together):\n")
        command = [
            sys.executable, str(PUBLISHER.with_name("lan_gui_acceptance.py")),
            "--bin-dir", str(self.base), "--assets-dir", str(self.owned),
            "--workspace", str(guest), "--manual-role", "guest",
            "--verify-only", "--verify-recovery", "--expected-sha256", digest,
            "--desktop-host-evidence", str(host / "desktop-evidence")
        ]
        if installed_only:
            command.append("--installed-only")
        replacement_server = host / "desktop-evidence/recovery/result/server.log"
        replacement_server.write_text(offer + f"LAN archive payload: root=lan-ci-extra sha256={digest} bytes=7\n")
        failure = subprocess.run(command, capture_output=True, text=True)
        self.assertNotEqual(failure.returncode, 0)
        self.assertIn("replacement match transferred 7 archive bytes", failure.stderr)
        self.assertFalse((guest / "desktop-evidence/recovery/restored.log").exists())
        replacement_server.write_text(offer + "Replacement host started\n")
        result = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        recovery, _ = json.JSONDecoder().raw_decode(result.stdout)
        self.assertEqual(recovery["replacement_host_payload_bytes"], 0)
        self.assertEqual(recovery["client_match_results"]["guest"]["result"], "defeat")
        self.assertTrue(recovery["preset_restored"])
        self.assertTrue(recovery["cache_empty" if installed_only else "cache_unchanged"])
        self.assertTrue((guest / "desktop-evidence/recovery/restored.log").is_file())

    def test_native_host_gui_rounds_require_publication_and_reuse_original_digests(self):
        workspace = self.base / "native-host"
        binaries = self.base / "bin"
        binaries.mkdir()
        windows = sys.platform == "win32"
        if windows:
            for name in ("VCMI_client.exe", "VCMI_server.exe", "VCMI_lib.dll"):
                (binaries / name).write_bytes(b"engine binary placeholder")
            for name in ("config", "Mods", "scripts"):
                (binaries / name).mkdir()
        else:
            executable = binaries / "vcmiclient"
            executable.touch()
            executable.chmod(0o755)
        args = argparse.Namespace(assets_dir=self.owned, workspace=workspace,
                                  manual_role="host", manual_round="first",
                                  native_host_publication=True, verify_only=False,
                                  first_join_host=None, manual_map=None, bin_dir=binaries)

        def launch_native_round():
            with patch("utils.lan_gui_acceptance.os.chdir"), \
                    patch("utils.lan_gui_acceptance.os.execve") as launch, \
                    patch("utils.lan_gui_acceptance.subprocess.run",
                          return_value=subprocess.CompletedProcess([], 0)) as run:
                self.assertEqual(run_manual(args), 0)
                if windows:
                    launch.assert_not_called()
                    run.assert_called_once()
                    runtime = workspace.resolve() / "windows-bin"
                    self.assertEqual(run.call_args.args[0],
                                     [str(runtime / "VCMI_client.exe"), "--nointro"])
                    self.assertEqual(run.call_args.kwargs["cwd"], runtime)
                    dirs = json.loads((runtime / "config" / "dirs.json").read_text(encoding="utf-8"))
                    self.assertEqual(Path(dirs["userDataPath"]), workspace.resolve() / "share" / "vcmi")
                    self.assertEqual(Path(dirs["userLogsPath"]), workspace.resolve() / "logs")
                    self.assertFalse((runtime / "Data").exists())
                else:
                    launch.assert_called_once()
                    run.assert_not_called()
                    self.assertEqual(launch.call_args.args[1], [str(executable.resolve()), "--nointro"])

        launch_native_round()
        data = workspace / "share" / "vcmi"
        shares = data / "lan-mod-shares"
        self.assertFalse(shares.exists())
        self.assertFalse((workspace / "config" / "vcmi" / "settings.json").exists())
        with self.assertRaisesRegex(ValueError, "matching manual LAN profile"):
            manual_session(self.owned, workspace, "host")
        shares.mkdir()
        digests = {}
        for root in ("lan-ci-fixture", "lan-ci-extra"):
            archive = shares / (root + ".zip")
            with zipfile.ZipFile(archive, "w") as package:
                package.write(data / "Mods" / root / "assets" / "payload.bin",
                              root + "/assets/payload.bin")
            digests[root] = hashlib.sha256(archive.read_bytes()).hexdigest()
        logs = desktop_round_logs(workspace, "host")
        for path in logs.values():
            path.parent.mkdir(parents=True, exist_ok=True)
        logs["client"].write_text("Player red will be lead by human\n"
                                  "Scenario result screen opened: victory\n")
        offer = f"LAN archive offer: root=lan-ci-extra sha256={digests['lan-ci-extra']}\n"
        logs["server"].write_text(offer)
        with self.assertRaisesRegex(ValueError, "missing native publication log"):
            capture_desktop_result(workspace, "host", "first")
        self.assertFalse((workspace / "desktop-evidence/first/result").exists())
        logs["server"].write_text(offer + "".join(
            f"LAN mod '{root}': published approved installed root\n" for root in digests))
        first = capture_desktop_result(workspace, "host", "first")
        self.assertEqual(first["native_publication"]["lan-ci-extra"]["sha256"], digests["lan-ci-extra"])
        args.manual_round = "repeat"
        launch_native_round()
        logs["client"].write_text("Repeat launch\nPlayer red will be lead by human\n"
                                  "Scenario result screen opened: victory\n")
        logs["server"].write_text("Repeat launch\n" + offer)
        archive = shares / "lan-ci-fixture.zip"
        original = archive.read_bytes()
        archive.write_bytes(original + b"changed")
        with self.assertRaisesRegex(ValueError, "differ from first round"):
            capture_desktop_result(workspace, "host", "repeat")
        archive.write_bytes(original)
        repeat = capture_desktop_result(workspace, "host", "repeat")
        self.assertEqual(repeat["native_publication"], first["native_publication"])


    def test_android_fixture_publishes_only_missing_root_and_isolates_profiles(self):
        workspace = self.base / "android-fixture"
        evidence = prepare_android_fixture(workspace)
        host = workspace / "host"
        guest = workspace / "guest"
        root = evidence["root"]
        archive = host / "lan-mod-shares" / (root + ".zip")
        self.assertEqual(root, "lan-ci-extra")
        self.assertGreater(evidence["bytes"], 65536)
        self.assertEqual(evidence["bytes"], archive.stat().st_size)
        self.assertEqual(evidence["sha256"], hashlib.sha256(archive.read_bytes()).hexdigest())
        self.assertEqual(json.loads((workspace / "expected.json").read_text()), evidence)
        self.assertEqual(list((host / "lan-mod-shares").iterdir()), [archive])
        with zipfile.ZipFile(archive) as package:
            self.assertIsNone(package.testzip())
            self.assertIn(root + "/Mods/units/mod.json", package.namelist())
            self.assertTrue(all(name.startswith(root + "/") for name in package.namelist()))
        installed = Path("Mods/lan-ci-fixture/assets/payload.bin")
        self.assertEqual((host / installed).read_bytes(), (guest / installed).read_bytes())
        self.assertFalse((guest / "Mods" / root).exists())
        self.assertFalse((guest / "lan-mod-shares").exists())
        self.assertFalse((guest / "lan-mod-archives").exists())
        self.assertFalse((guest / "lan-mod-staged").exists())
        host_settings = json.loads((host / "config/modSettings.json").read_text())
        guest_settings = json.loads((guest / "config/modSettings.json").read_text())
        self.assertIn(root, host_settings["presets"]["default"]["mods"])
        self.assertNotIn("lan-ci-fixture", guest_settings["presets"]["personal"]["mods"])
        self.assertIn("lan-ci-fixture", guest_settings["presets"]["alternate"]["mods"])
        self.assertTrue((guest / "Mods/lan-guest-private/mod.json").is_file())
        self.assertTrue((guest / "Mods/lan-guest-private/Mods/units/mod.json").is_file())
        self.assertTrue(guest_settings["presets"]["personal"]["settings"]["lan-guest-private"]["units"])
        self.assertFalse(guest_settings["presets"]["alternate"]["settings"]["lan-guest-private"]["units"])
        self.assertFalse(any(p.suffix.lower() in {".lod", ".snd", ".vid", ".h3c"}
                             or p.is_symlink() for p in workspace.rglob("*")))
        with self.assertRaises(FileExistsError):
            prepare_android_fixture(workspace)
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(), evidence["sha256"])

    def test_android_deploy_preflights_both_profiles_before_writing_and_verifies_files(self):
        self.exercise_android_deployment(native=True)

    def test_android_deploy_installed_only_preserves_disabled_guest_preset(self):
        self.exercise_android_deployment(native=False, installed_only=True)

    def test_android_deploy_direct_control_activates_the_same_host_mods(self):
        self.exercise_android_deployment(native=False, direct_control=True)

    def exercise_android_deployment(self, *, native, installed_only=False, direct_control=False):
        fixture = self.base / "native-deployment"
        expected = prepare_android_fixture(fixture, native_publication=native)
        expected["apk_sha256"] = "a" * 64
        (fixture / "expected.json").write_text(json.dumps(expected), encoding="utf-8")
        map_bytes = b"generated test map"
        for role in ("host", "guest"):
            maps = fixture / role / "Maps"
            maps.mkdir()
            (maps / "LanTwoHumanAcceptanceMap.h3m").write_bytes(map_bytes)
        (fixture / "MAP_SOURCE.txt").write_text(
            "SHA-256: " + hashlib.sha256(map_bytes).hexdigest() + "\n", encoding="utf-8")
        writes = {}
        apk_path = "/data/app/test/base.apk"

        def adb(serial, *args):
            if args == ("get-state",):
                return "device\n"
            if args[:3] == ("shell", "pm", "path"):
                return "package:" + apk_path + "\n"
            if args[:2] == ("shell", "sha256sum"):
                path = args[2]
                digest = expected["apk_sha256"] if path == apk_path else hashlib.sha256(writes[serial, path]).hexdigest()
                return digest + "  " + path + "\n"
            if args[0] == "push":
                self.assertTrue(args[2].startswith(ANDROID_ACCEPTANCE_DATA + "/"))
                writes[serial, args[2]] = Path(args[1]).read_bytes()
                return ""
            if args[0] == "shell":
                if "if pidof " in args[1]:
                    return "private\n" if serial == "guest" and dirty else ".\n..\n"
                if "echo present" in args[1]:
                    return "absent\n"
                return ""
            self.fail(f"unexpected ADB call: {args}")

        with patch("utils.lan_gui_acceptance.android_adb", side_effect=adb):
            dirty = True
            with self.assertRaisesRegex(ValueError, "already contains installed mods"):
                deploy_android_fixture(fixture, "host", "guest", installed_only=installed_only,
                                       direct_control=direct_control)
            self.assertEqual(writes, {})
            dirty = False
            evidence = deploy_android_fixture(fixture, "host", "guest", installed_only=installed_only,
                                              direct_control=direct_control)
            self.assertTrue(evidence["fixture_files_verified"])
            self.assertEqual(evidence["native_publication"], native)
            self.assertEqual(evidence["installed_only"], installed_only)
            self.assertEqual(evidence["direct_control"], direct_control)
            self.assertIn(("host", ANDROID_ACCEPTANCE_DATA + "/Mods/lan-ci-extra/mod.json"), writes)
            self.assertIn(("guest", ANDROID_ACCEPTANCE_DATA + "/Mods/lan-guest-private/mod.json"), writes)
            if installed_only or direct_control:
                for relative in ("mod.json", "assets/payload.bin", "Mods/units/mod.json"):
                    path = ANDROID_ACCEPTANCE_DATA + "/Mods/lan-ci-extra/" + relative
                    self.assertEqual(writes["guest", path], writes["host", path])
            else:
                self.assertNotIn(("guest", ANDROID_ACCEPTANCE_DATA + "/Mods/lan-ci-extra/mod.json"), writes)
            self.assertEqual(any("lan-mod-shares" in path for _, path in writes), not native)
            for serial, role in (("host", "host"), ("guest", "guest")):
                self.assertEqual(writes[serial, ANDROID_ACCEPTANCE_DATA + "/config/modSettings.json"],
                                 (fixture / ("host" if direct_control else role) / "config/modSettings.json").read_bytes())

    def test_android_direct_control_requires_actual_remote_turns_and_no_relaunch(self):
        fixture = self.base / "direct-control"
        fixture.mkdir()
        expected = fixture / "expected.json"
        digest = "a" * 64
        expected.write_text(json.dumps({"root": "lan-ci-extra", "apk_sha256": digest}))
        workspace = self.base / "direct-evidence"
        settings = {"activePreset": "default", "presets": {"default": {
            "mods": ["vcmi", "lan-ci-fixture", "lan-ci-extra"],
            "settings": {"lan-ci-extra": {"units": True}}}}}
        initial = ("Loading mod: OK (lan-ci-fixture)\nLoading mod: OK (lan-ci-extra)\n"
                   "Loading mod: OK (lan-ci-extra.units)\nInitialization of VCMI (together):\n")
        logs = {"host": initial, "guest": initial}
        pids = {"host": "101", "guest": "202"}

        def adb(serial, *args):
            if args == ("get-state",):
                return "device\n"
            if args[:2] == ("shell", "pidof"):
                return pids[serial]
            if args[0] == "pull":
                Path(args[2]).write_text(json.dumps(settings) if args[1].endswith("modSettings.json")
                                         else logs[serial], encoding="utf-8")
                return ""
            if args[0] == "shell" and "lan-mod-archives" in args[1]:
                return ""
            if args[0] == "logcat":
                self.assertEqual(args, ("logcat", "-d", "--pid=" + pids[serial],
                                        "-v", "threadtime", "-s",
                                        "VCMILanActivity:I", "VCMI-network:W"))
                return "native diagnostics for " + serial
            self.fail(f"unexpected ADB call: {args}")

        with patch("utils.lan_gui_acceptance.android_adb", side_effect=adb), \
                patch("utils.lan_gui_acceptance.android_installed_apk_digest", return_value=digest):
            def capture(phase, **kwargs):
                return capture_android_direct_control(phase, workspace, expected, "host", "guest", **kwargs)
            capture("baseline")
            for role, local in (("host", "red"), ("guest", "blue")):
                if role == "guest":
                    logs[role] += "LAN mod preview ready for direct join\n"
                logs[role] += (f"Player {local} will be lead by human\nHuman turn received for player {local}\n"
                               f"Human turn accepted for player {local}\n")
            logs["host"] += "Hero movement applied for player blue\n"
            with self.assertRaisesRegex(ValueError, "other player's hero movement"):
                capture("first-turn")
            self.assertFalse((workspace / "first-turn").exists())
            logs["guest"] += "Hero movement applied for player red\n"
            pids["guest"] = "303"
            with self.assertRaisesRegex(ValueError, "relaunched"):
                capture("first-turn")
            pids["guest"] = "202"
            logs["host"] += "LAN archive payload: unexpected\n"
            with self.assertRaisesRegex(ValueError, "unexpected archive transfer"):
                capture("first-turn")
            logs["host"] = logs["host"].removesuffix("LAN archive payload: unexpected\n")
            before_failures = set(workspace.glob("first-turn-pending-*"))
            with self.assertRaisesRegex(ValueError, "host: second gameplay turn not accepted"):
                capture("first-turn", require_second_turn=True)
            failed, = set(workspace.glob("first-turn-pending-*")) - before_failures
            self.assertFalse((workspace / "first-turn").exists())
            failure = json.loads((failed / "failure.json").read_text(encoding="utf-8"))
            self.assertEqual(failure["status"], "NOT_PASS")
            for role in ("host", "guest"):
                self.assertEqual((failed / (role + ".log")).read_text(encoding="utf-8"), logs[role])
                detail = failure["native_diagnostics"][role]
                self.assertEqual(detail["pid"], int(pids[role]))
                self.assertEqual((failed / detail["log"]).read_text(encoding="utf-8"),
                                 "native diagnostics for " + role)
            for role, local, remote in (("host", "red", "blue"), ("guest", "blue", "red")):
                logs[role] += (f"Server gives turn to {remote}\nServer gives turn to {remote}\n"
                               f"Human turn received for player {local}\nHuman turn accepted for player {local}\n")
            with self.assertRaisesRegex(ValueError, "other player's hero movement"):
                capture("first-turn", require_second_turn=True)
            self.assertFalse((workspace / "first-turn").exists())
            logs["host"] += "Hero movement applied for player blue\n"
            logs["guest"] += "Hero movement applied for player red\n"
            with self.assertRaisesRegex(ValueError, "missing map-resume sequence"):
                capture("first-turn", require_second_turn=True, require_map_resume=True)
            before_resume = logs["guest"]
            logs["guest"] += ("Server gives turn to red\nServer ends turn of blue\n"
                           "Completing adventure map animation before hiding the map\n"
                           "Hero movement applied for player red\n"
                           "Human turn received for player blue\n"
                           "Human turn accepted for player blue\n")
            # A movement logged before the map completion cannot prove continued packet processing.
            logs["guest"] = logs["guest"].replace("Completing adventure map animation before hiding the map\nHero movement applied for player red\n",
                                                  "Hero movement applied for player red\nCompleting adventure map animation before hiding the map\n")
            with self.assertRaisesRegex(ValueError, "missing map-resume sequence"):
                capture("first-turn", require_second_turn=True, require_map_resume=True)
            logs["guest"] = before_resume + ("Server gives turn to red\nServer ends turn of blue\n"
                           "Completing adventure map animation before hiding the map\n"
                           "Hero movement applied for player red\n"
                           "Human turn received for player blue\n"
                           "Human turn accepted for player blue\n")
            turn = capture("first-turn", require_second_turn=True, require_map_resume=True)
            self.assertTrue(turn["guest_map_animation_completed_and_turn_resumed"])
            self.assertTrue(turn["both_turns_and_remote_moves_verified"])
            self.assertTrue(turn["both_clients_accepted_second_turn_and_applied_remote_movement"])
            logs["host"] += "Scenario result screen opened: victory\n"
            logs["guest"] += "Scenario result screen opened: defeat\n"
            result = capture("first-result")
            self.assertTrue(result["both_clients_accepted_second_turn_and_applied_remote_movement"])
            self.assertTrue(result["guest_map_animation_completed_and_turn_resumed"])
            self.assertTrue(result["original_presets_unchanged"])
            self.assertEqual(result["archive_payload_bytes"], 0)
            self.assertEqual(result["client_match_results"]["guest"]["result"], "defeat")

    def test_android_evidence_checks_both_restorations_and_actual_transfer(self):
        data = self.base / "android-data"
        (data / "Mods").mkdir(parents=True)
        (data / "config").mkdir()
        settings = {"activePreset": "personal", "presets": {
            "personal": {"mods": ["vcmi", "private"], "settings": {"private": {"units": False}}},
            "alternate": {"mods": ["vcmi", "installed"], "settings": {}}
        }}
        baseline = self.base / "before.json"
        restored = self.base / "first-restored.json"
        repeat_settings = data / "config" / "modSettings.json"
        for path in (baseline, restored, repeat_settings):
            path.write_text(json.dumps(settings))
        root = "android-fixture"
        payload = b"actual archive bytes"
        digest = hashlib.sha256(payload).hexdigest()
        folder = data / "lan-mod-archives" / hashlib.sha256(root.encode()).hexdigest()
        folder.mkdir(parents=True)
        archive = folder / (digest + ".zip")
        archive.write_bytes(payload)
        first_log = self.base / "first.log"
        repeat_log = self.base / "repeat.log"
        offer = f"LAN archive offer: root={root} sha256={digest}\n"
        chunk = f"LAN archive payload: root={root} sha256={digest} bytes={len(payload)}\n"
        first_log.write_text(offer + chunk)
        repeat_log.write_text(offer)

        def verify():
            return verify_android_evidence(data, baseline, restored, first_log, repeat_log, root, digest)

        evidence = verify()
        self.assertTrue(evidence["preset_restored_after_both_rounds"])
        self.assertEqual(evidence["first_host_payload_bytes"], len(payload))
        self.assertEqual(evidence["repeat_host_payload_bytes"], 0)
        self.assertEqual(evidence["sha256"], digest)
        repeat_log.write_text(offer + chunk)
        with self.assertRaisesRegex(ValueError, "0 repeat payload"):
            verify()
        repeat_log.write_text(offer)
        settings["presets"]["personal"]["settings"]["private"]["units"] = True
        restored.write_text(json.dumps(settings))
        with self.assertRaisesRegex(ValueError, "not fully restored"):
            verify()
        restored.write_bytes(baseline.read_bytes())
        archive.write_bytes(b"corrupted")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            verify()
        archive.write_bytes(payload)
        (data / "Mods" / root).mkdir()
        with self.assertRaisesRegex(ValueError, "private installed Mods"):
            verify()
        (data / "Mods" / root).rmdir()
        with self.assertRaisesRegex(ValueError, "three separate"):
            verify_android_evidence(data, baseline, baseline, first_log, repeat_log, root, digest)
        self.assertEqual(verify(), evidence)

    def test_android_adb_capture_verifies_two_rounds_and_rejects_repeated_payload(self):
        self.exercise_android_capture(native=False)

    def test_android_native_adb_capture_binds_host_archive_and_requires_digest_reuse(self):
        self.exercise_android_capture(native=True)

    def test_android_installed_only_capture_requires_real_result_zero_payload_and_unchanged_mods(self):
        self.exercise_android_capture(native=False, installed_only=True)

    def exercise_android_capture(self, *, native, installed_only=False):
        fixture = self.base / "android-fixture"
        expected = prepare_android_fixture(fixture, native_publication=native)
        host = fixture / "host"
        guest = fixture / "guest"
        if installed_only:
            shutil.copytree(host / "Mods/lan-ci-extra", guest / "Mods/lan-ci-extra")
        expected_file = fixture / "expected.json"
        workspace = self.base / "android-evidence"
        devices = {"host-device": host, "guest-device": guest}
        root = expected["root"]
        host_archive = host / "lan-mod-shares" / (root + ".zip")
        if native:
            self.assertFalse(host_archive.exists())
            self.assertNotIn("sha256", expected)
            self.assertEqual(len(expected["native_files"]), 3)
            # Simulate the output of the native publisher for collector-only regression coverage.
            subprocess.run([sys.executable, str(PUBLISHER), root, "--user-data", str(host),
                            "--confirm-redistributable"], check=True)
            digest = hashlib.sha256(host_archive.read_bytes()).hexdigest()
            size = host_archive.stat().st_size
        else:
            digest, size = expected["sha256"], expected["bytes"]
        relative = "lan-mod-archives/" + hashlib.sha256(root.encode()).hexdigest() + "/" + digest + ".zip"
        cached = guest / relative
        host_log = host / "cache/VCMI_Client_log.txt"
        host_log.parent.mkdir()
        guest_log = guest / "cache/VCMI_Client_log.txt"
        guest_log.parent.mkdir()
        host_result = "Player red will be lead by human\nScenario result screen opened: victory\n"
        guest_host_loads = "".join(f"Loading mod: OK ({mod})\n" for mod in
                                   ("lan-ci-fixture", root, root + ".units"))
        guest_personal_loads = ("Loading mod: OK (lan-guest-private)\n"
                                "Loading mod: OK (lan-guest-private.units)\n")
        guest_personal_log = guest_personal_loads + "Initialization of VCMI (together): 1234 ms\n"
        guest_result = guest_host_loads + "Player blue will be lead by human\nScenario result screen opened: defeat\n"
        offer = f"LAN archive offer: root={root} sha256={digest}\n"
        first_payload = offer
        remaining = size
        while remaining:
            chunk = min(remaining, 65536)
            first_payload += f"LAN archive payload: root={root} sha256={digest} bytes={chunk}\n"
            remaining -= chunk
        pulled = []
        guest_pid = "101"
        native_log_unavailable = set()
        native_logs = {
            "host-device": "12-13 08:00:00.000 202 203 I VCMILanActivity: Game activity resumed\n",
            "guest-device": "12-13 08:00:00.000 101 103 I VCMILanActivity: Game activity paused\n",
        }
        apk_digest = {"host-device": "a" * 64, "guest-device": "a" * 64}
        helper_log = ""
        network_log = ""
        timeout_marker = "TCP receive inactivity timeout; closing connection"

        def fake_adb(command, **kwargs):
            self.assertEqual(command[:2], ["adb", "-s"])
            source = devices[command[2]]
            args = command[3:]
            output = ""
            if args == ["get-state"]:
                output = "device\n"
            elif args == ["shell", "pm", "path", "is.xyz.vcmi.lanacceptance"]:
                output = "package:/data/app/~~fixture/is.xyz.vcmi.lanacceptance-test/base.apk\n"
            elif args == ["shell", "sha256sum", "/data/app/~~fixture/is.xyz.vcmi.lanacceptance-test/base.apk"]:
                output = apk_digest[command[2]] + "  " + args[2] + "\n"
            elif args[:1] == ["pull"]:
                path = args[1].removeprefix(ANDROID_ACCEPTANCE_DATA + "/")
                pulled.append(path)
                shutil.copyfile(source / path, args[2])
            elif args == ["shell", "pidof", "is.xyz.vcmi.lanacceptance"]:
                output = (guest_pid if command[2] == "guest-device" else "202") + "\n"
            elif args[:2] == ["logcat", "-d"] and "VCMILanActivity:I" in args:
                pid = guest_pid if command[2] == "guest-device" else "202"
                self.assertEqual(args, ["logcat", "-d", "--pid=" + pid, "-v", "threadtime",
                                        "-s", "VCMILanActivity:I", "VCMI-network:W"])
                if command[2] in native_log_unavailable:
                    raise subprocess.CalledProcessError(1, command)
                output = native_logs[command[2]]
            elif args == ["logcat", "-d", "-s", "VCMILanRelaunch:I"]:
                self.assertEqual(command[2], "guest-device")
                output = helper_log
            elif args[:2] == ["logcat", "-d"] and "--pid=" in args[2]:
                self.assertEqual(command[2], "guest-device")
                self.assertEqual(args, ["logcat", "-d", "--pid=101", "-v", "threadtime",
                                        "-s", "VCMI-network:W"])
                output = network_log
            elif args[:3] == ["shell", "ls", "-1a"]:
                output = "\n".join(p.name for p in (source / "Mods").iterdir())
            elif args[0] == "shell" and args[1].startswith("if [ -d "):
                self.assertTrue(installed_only)
                output = str(cached) if cached.exists() else ""
            elif args[0] == "shell" and args[1].startswith("if [ -e "):
                self.assertIn(ANDROID_ACCEPTANCE_DATA + "/" + relative, args[1])
                output = "present\n" if cached.exists() else "absent\n"
            else:
                self.fail(f"unexpected ADB request: {command}")
            return subprocess.CompletedProcess(command, 0, stdout=output, stderr="")

        def capture(phase, h="host-device", g="guest-device", **kwargs):
            return capture_android_evidence(phase, workspace, expected_file, h, g, installed_only=installed_only, **kwargs)

        with patch("utils.lan_gui_acceptance.subprocess.run", side_effect=fake_adb):
            with self.assertRaisesRegex(ValueError, "different ADB"):
                capture("baseline", "guest-device", "guest-device")
            expected["apk_sha256"] = "a" * 64
            expected_file.write_text(json.dumps(expected))
            apk_digest["guest-device"] = "b" * 64
            with self.assertRaisesRegex(ValueError, "same acceptance APK"):
                capture("baseline")
            apk_digest["host-device"] = "b" * 64
            with self.assertRaisesRegex(ValueError, "kit SHA-256"):
                capture("baseline")
            apk_digest.update({"host-device": "a" * 64, "guest-device": "a" * 64})
            if native:
                host_log.write_text("host lobby open\n")
                with self.assertRaisesRegex(ValueError, "missing native host publication log"):
                    capture("baseline")
                host_log.write_text(f"LAN mod '{root}': published approved installed root\n")
            baseline = capture("baseline")
            if native:
                self.assertTrue(baseline["native_publication"])
                self.assertEqual((baseline["sha256"], baseline["bytes"]), (digest, size))
                original_archive = host_archive.read_bytes()
                host_archive.write_bytes(b"changed")
                with self.assertRaisesRegex(ValueError, "native host archive changed"):
                    capture("first")
                host_archive.write_bytes(original_archive)
            self.assertTrue(baseline["fresh_cache"])
            self.assertTrue(baseline["apk_matches_kit"])
            self.assertEqual(baseline["apk_sha256"], "a" * 64)
            if not installed_only and not native:
                cached.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(host_archive, cached)
                host_log.write_text(first_payload)
                guest_log.write_text(guest_personal_log)
                with self.assertRaisesRegex(ValueError, "missing completed prepare-only"):
                    capture("prepared-only")
                marker = "LAN archives prepared without join approval; waiting for manual join\n"
                guest_log.write_text(guest_personal_log + marker)
                host_log.write_text(first_payload + first_payload)
                with self.assertRaisesRegex(ValueError, "exactly one complete archive payload"):
                    capture("prepared-only")
                host_log.write_text(first_payload)
                guest_log.write_text(guest_personal_log + "LAN archive download stopped in preview; verified packages retained\n" + marker)
                prepared = capture("prepared-only")
                self.assertTrue(prepared["prepared_without_join"])
                self.assertTrue(prepared["preset_unchanged"])
                self.assertTrue(prepared["stop_before_prepare_observed"])
                self.assertEqual(prepared["host_payload_bytes"], size)
                self.assertEqual(prepared["sha256"], digest)
                self.assertEqual((workspace / "prepared-only/guest/config/modSettings.json").read_bytes(),
                                 (workspace / "baseline/guest/config/modSettings.json").read_bytes())
                host_log.write_text(first_payload + first_payload + host_result)
                guest_log.write_text(guest_result)
                with self.assertRaisesRegex(ValueError, "requires .* host payload bytes"):
                    capture("first-result")
                host_log.write_text("replacement host process\n" + first_payload + host_result)
                with self.assertRaisesRegex(ValueError, "same host without extra payload"):
                    capture("first-result")
                host_log.write_text(first_payload + host_result)
                result = capture("first-result")
                self.assertEqual(result["payload_bytes_after_preparation"], 0)
                shutil.rmtree(workspace / "first-result")  # Continue the independent live-turn fixture below.
                shutil.rmtree(workspace / "prepared-only")
            # Capture the live first match without requiring victory or interrupting either phone.
            settings_path = guest / "config/modSettings.json"
            original_first = settings_path.read_text()
            temporary_first = json.loads(original_first)
            temporary_first["activePreset"] = "__vcmi_lan_session"
            temporary_first["presets"]["__vcmi_lan_session"] = {
                "mods": ["vcmi", "lan-ci-fixture", root],
                "settings": {root: {"units": True}}}
            temporary_first["lanSession"] = {"originalPresetName": json.loads(original_first)["activePreset"]}
            settings_path.write_text(json.dumps(temporary_first))
            if not installed_only:
                cached.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(host_archive, cached)
            host_log.write_text((offer if installed_only else first_payload)
                                + "Player red will be lead by human\n"
                                  "Human turn received for player red\n"
                                  "Human turn accepted for player red\n")
            guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n"
                                 "Human turn received for player blue\n")
            with self.assertRaisesRegex(ValueError, "guest has not accepted.*received but not accepted"):
                capture("first-turn")
            self.assertFalse((workspace / "first-turn").exists())
            failed, = workspace.glob("first-turn-failed-*")
            self.assertEqual((failed / "host.log").read_text(), host_log.read_text())
            self.assertEqual((failed / "guest.log").read_text(), guest_log.read_text())
            failure = json.loads((failed / "failure.json").read_text())
            self.assertEqual(failure["status"], "NOT_PASS")
            self.assertIn("received but not accepted", failure["reason"])
            self.assertFalse((failed / "evidence.json").exists())
            self.assertEqual(failure["native_diagnostics"], {
                "host": {"pid": 202, "log": "host-native.log"},
                "guest": {"pid": 101, "log": "guest-native.log"},
            })
            for role in ("host", "guest"):
                self.assertEqual((failed / (role + "-native.log")).read_text(),
                                 native_logs[role + "-device"])
            # A second failed attempt must not replace the first diagnostic pair,
            # even if ADB cannot retrieve one device's native logs.
            native_log_unavailable.add("host-device")
            guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n")
            with self.assertRaisesRegex(ValueError, "guest has not accepted.*not received"):
                capture("first-turn")
            native_log_unavailable.clear()
            failures = set(workspace.glob("first-turn-failed-*"))
            self.assertEqual(len(failures), 2)
            second, = failures - {failed}
            second_failure = json.loads((second / "failure.json").read_text())
            self.assertEqual(second_failure["status"], "NOT_PASS")
            self.assertIn("error", second_failure["native_diagnostics"]["host"])
            self.assertFalse((second / "host-native.log").exists())
            self.assertEqual((second / "guest-native.log").read_text(), native_logs["guest-device"])
            self.assertEqual((failed / "guest.log").read_text(),
                             guest_host_loads + "Player blue will be lead by human\n"
                             "Human turn received for player blue\n")
            with guest_log.open("a") as log:
                log.write("Human turn received for player blue\n")
            with guest_log.open("a") as log:
                log.write("Human turn accepted for player blue\n")
            with self.assertRaisesRegex(ValueError, "host: expected direct network turn confirmation"):
                capture("first-turn", require_direct_turn=True)
            self.assertFalse((workspace / "first-turn").exists())

            def mark_turn_mode(log_path, color, mode):
                accepted = f"Human turn accepted for player {color}"
                log_path.write_text(log_path.read_text().replace(
                    accepted, f"Human turn confirmation mode for player {color}: {mode}\n" + accepted))

            mark_turn_mode(host_log, "red", "direct")
            mark_turn_mode(guest_log, "blue", "local hotseat")
            with self.assertRaisesRegex(ValueError, "guest: expected direct network turn confirmation"):
                capture("first-turn", require_direct_turn=True)
            self.assertFalse((workspace / "first-turn").exists())
            guest_log.write_text(guest_log.read_text().replace(": local hotseat", ": direct"))
            with host_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player blue\n")
            with self.assertRaisesRegex(ValueError, "host has not applied a remote hero movement for player blue"):
                capture("first-turn", require_direct_turn=True, require_remote_movement=True)
            with host_log.open("a") as log:
                log.write("Hero movement applied for player blue\n")
            guest_log.write_text("Hero movement applied for player red\n" + guest_log.read_text())
            with self.assertRaisesRegex(ValueError, "guest has not applied a remote hero movement for player red"):
                capture("first-turn", require_direct_turn=True, require_remote_movement=True)
            self.assertFalse((workspace / "first-turn").exists())
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            with self.assertRaisesRegex(ValueError, "host has not accepted its second gameplay turn"):
                capture("first-turn", require_direct_turn=True, require_second_turn=True)

            def advance_second_turn(log_path, color, remote):
                content = log_path.read_text()
                movement = f"Hero movement applied for player {remote}"
                # The first remote start precedes its valid first-turn movement.
                offset = content.index(f"Player {color} will be lead by human")
                content = content[:offset] + content[offset:].replace(
                    movement, f"Server gives turn to {remote}\n" + movement, 1)
                log_path.write_text(content + f"Human turn received for player {color}\n"
                                    f"Human turn confirmation mode for player {color}: direct\n"
                                    f"Human turn accepted for player {color}\n"
                                    f"Server gives turn to {remote}\n")

            advance_second_turn(host_log, "red", "blue")
            advance_second_turn(guest_log, "blue", "red")
            with self.assertRaisesRegex(ValueError, "host has not applied a remote hero movement in the second turn"):
                capture("first-turn", require_direct_turn=True, require_second_turn=True)
            with host_log.open("a") as log:
                log.write("Hero movement applied for player blue\n")
            with self.assertRaisesRegex(ValueError, "guest has not applied a remote hero movement in the second turn"):
                capture("first-turn", require_direct_turn=True, require_second_turn=True)
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            def clock_update(color, remaining):
                return (f"Server sets turn timer {{turn: {remaining}, base: 0, battle: 0, "
                        f"creature: 0}} for {color}\n")

            # Clock updates from before the latest acceptance cannot satisfy the live gate.
            guest_log.write_text(clock_update("red", 300000) + clock_update("red", 299000)
                                 + guest_log.read_text())
            for color in ("red", "blue"):
                with host_log.open("a") as log:
                    log.write(clock_update(color, 300000) + clock_update(color, 299000))
            with guest_log.open("a") as log:
                log.write(clock_update("blue", 300000) + clock_update("blue", 299000))
            with self.assertRaisesRegex(ValueError, "guest has not received a running turn clock for red"):
                capture("first-turn", require_direct_turn=True, require_second_turn=True,
                        require_timed_turn=True)
            self.assertFalse((workspace / "first-turn").exists())
            with guest_log.open("a") as log:
                log.write(clock_update("red", 300000) + clock_update("red", 300000))
            with self.assertRaisesRegex(ValueError, "guest has not received a running turn clock for red"):
                capture("first-turn", require_direct_turn=True, require_second_turn=True,
                        require_timed_turn=True)
            with guest_log.open("a") as log:
                log.write(clock_update("red", 299000))
            # Existing host movement must not satisfy the waiting-guest checkpoint.
            with self.assertRaisesRegex(ValueError, "no server-confirmed guest end turn"):
                capture("first-turn", require_waiting_guest_movement=True)
            for log_path in (host_log, guest_log):
                with log_path.open("a") as log:
                    log.write("Server gives turn to red\nServer ends turn of blue\n")
            with self.assertRaisesRegex(ValueError, "host: expected two host movements"):
                capture("first-turn", require_waiting_guest_movement=True)
            with host_log.open("a") as log:
                log.write("Hero movement applied for player red\n" * 2)
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            with self.assertRaisesRegex(ValueError, "guest: expected two host movements"):
                capture("first-turn", require_waiting_guest_movement=True)
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            before_next_turn = guest_log.read_text()
            guest_log.write_text(before_next_turn + "Server gives turn to blue\n")
            with self.assertRaisesRegex(ValueError, "guest has already started another turn"):
                capture("first-turn", require_waiting_guest_movement=True)
            guest_log.write_text(before_next_turn)
            live = capture("first-turn", require_direct_turn=True, require_second_turn=True,
                           require_timed_turn=True, require_waiting_guest_movement=True)
            self.assertTrue(live["both_clients_applied_two_host_moves_after_guest_end_turn"])
            self.assertTrue(live["both_clients_received_both_running_turn_clocks"])
            self.assertTrue(live["both_clients_accepted_second_turn_and_applied_remote_movement"])
            self.assertTrue(live["both_clients_applied_remote_hero_movement"])
            self.assertTrue(live["both_clients_direct_turn_confirmation"])
            with self.assertRaisesRegex(ValueError, "complete the first match"):
                capture("repeat-turn")
            self.assertTrue(live["both_clients_accepted_gameplay_turn"])
            self.assertEqual(live["host_payload_bytes"], 0 if installed_only else size)
            self.assertTrue(live["temporary_preset_active"])
            self.assertEqual(settings_path.read_text(), json.dumps(temporary_first))
            settings_path.write_text(original_first)
            if not installed_only:
                cached.unlink()
                cached.parent.rmdir()
            if installed_only:
                self.assertTrue(baseline["installed_only"])
                with self.assertRaisesRegex(ValueError, "match result before restoration"):
                    capture("first")
                host_log.write_text(first_payload + host_result)
                guest_log.write_text(guest_result)
                with self.assertRaisesRegex(ValueError, "requires 0 host payload bytes"):
                    capture("first-result")
                host_log.write_text(offer + host_result)
                cached.parent.mkdir(parents=True)
                shutil.copyfile(host_archive, cached)
                with self.assertRaisesRegex(ValueError, "unexpectedly has cached archives"):
                    capture("first-result")
                cached.unlink()
                self.assertEqual(capture("first-result")["host_payload_bytes"], 0)
                guest_log.write_text(guest_personal_log)
                installed_mod = guest / "Mods/lan-ci-extra/Mods/units/mod.json"
                original_mod = installed_mod.read_bytes()
                installed_mod.write_bytes(b"changed")
                with self.assertRaisesRegex(ValueError, "original guest fixture changed"):
                    capture("first")
                installed_mod.write_bytes(original_mod)
                proof = capture("first")
                self.assertTrue(proof["preset_restored"])
                self.assertTrue(proof["installed_mods_unchanged"])
                self.assertEqual(proof["host_payload_bytes"], 0)
                self.assertEqual(proof["client_match_results"]["guest"]["result"], "defeat")
                with self.assertRaisesRegex(ValueError, "match result before restoration"):
                    capture("repeat")
                # A second independent match must still require no archive, and
                # both result screens must be captured before the preset is restored.
                settings_path.write_text(json.dumps(temporary_first))
                host_log.write_text(first_payload + "Player red will be lead by human\n"
                                    "Human turn received for player red\n"
                                    "Human turn accepted for player red\n")
                guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n"
                                     "Human turn received for player blue\n"
                                     "Human turn accepted for player blue\n")
                with self.assertRaisesRegex(ValueError, "repeat turn requires 0 host payload bytes"):
                    capture("repeat-turn")
                self.assertFalse((workspace / "repeat-turn").exists())
                host_log.write_text(offer + "Player red will be lead by human\n"
                                    "Human turn received for player red\n"
                                    "Human turn accepted for player red\n")
                mark_turn_mode(host_log, "red", "direct")
                mark_turn_mode(guest_log, "blue", "direct")
                with host_log.open("a") as log:
                    log.write("Hero movement applied for player blue\n")
                with guest_log.open("a") as log:
                    log.write("Hero movement applied for player red\n")
                advance_second_turn(host_log, "red", "blue")
                advance_second_turn(guest_log, "blue", "red")
                with self.assertRaisesRegex(ValueError, "host has not applied a remote hero movement in the second turn"):
                    capture("repeat-turn", require_direct_turn=True, require_second_turn=True)
                with host_log.open("a") as log:
                    log.write("Hero movement applied for player blue\n")
                with guest_log.open("a") as log:
                    log.write("Hero movement applied for player red\n")
                live_repeat = capture("repeat-turn", require_direct_turn=True, require_second_turn=True)
                self.assertTrue(live_repeat["both_clients_accepted_second_turn_and_applied_remote_movement"])
                self.assertTrue(live_repeat["both_clients_applied_remote_hero_movement"])
                self.assertTrue(live_repeat["both_clients_direct_turn_confirmation"])
                self.assertTrue(live_repeat["both_clients_accepted_gameplay_turn"])
                self.assertEqual(live_repeat["host_payload_bytes"], 0)
                self.assertTrue(live_repeat["temporary_preset_active"])
                self.assertEqual(settings_path.read_text(), json.dumps(temporary_first))
                settings_path.write_text(original_first)
                self.assertTrue(live_repeat["installed_only"])
                host_log.write_text(offer + host_result)
                guest_log.write_text(guest_result)
                self.assertEqual(capture("repeat-result")["host_payload_bytes"], 0)
                guest_log.write_text(guest_personal_log)
                repeat = capture("repeat")
                self.assertTrue(repeat["both_rounds_result_screens_verified"])
                self.assertEqual(repeat["first_host_payload_bytes"], 0)
                self.assertEqual(repeat["repeat_host_payload_bytes"], 0)
                self.assertTrue(repeat["installed_mods_unchanged"])

                with self.assertRaisesRegex(ValueError, "record the host loss restoration"):
                    capture("loss-rejoin-result")
                settings_path = guest / "config/modSettings.json"
                original = settings_path.read_text()
                temporary = json.loads(original)
                temporary["activePreset"] = "__vcmi_lan_session"
                temporary["presets"]["__vcmi_lan_session"] = {
                    "mods": ["vcmi", "lan-ci-fixture", root],
                    "settings": {root: {"units": True}}}
                temporary["lanSession"] = {"originalPresetName": json.loads(original)["activePreset"]}
                settings_path.write_text(json.dumps(temporary))
                host_log.write_text(offer + "Player red will be lead by human\n")
                guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n")
                active = capture("loss-active")
                self.assertTrue(active["installed_only"])
                self.assertEqual(active["host_payload_bytes"], 0)
                self.assertNotIn("sha256", active)
                with self.assertRaisesRegex(ValueError, "temporary LAN session"):
                    capture("loss-restored")
                settings_path.write_text(original)
                guest_log.write_text(guest_personal_log)
                guest_pid = "102"
                with self.assertRaisesRegex(ValueError, "missing fresh Android personal-preset"):
                    capture("loss-restored")
                helper_log = "I/VCMILanRelaunch: Personal preset relaunch started for game PID 101\n"
                restored = capture("loss-restored")
                self.assertTrue(restored["personal_relaunch_helper_observed"])
                self.assertTrue(restored["installed_mods_unchanged"])
                self.assertTrue(restored["preset_restored"])
                self.assertNotIn("sha256", restored)

                with self.assertRaisesRegex(ValueError, "capture the replacement match result"):
                    capture("loss-rejoin")
                settings_path.write_text(json.dumps(temporary))
                host_log.write_text(offer + host_result)
                guest_log.write_text(guest_result)
                with self.assertRaisesRegex(ValueError, "did not relaunch"):
                    capture("loss-rejoin-result")
                guest_pid = "104"
                host_log.write_text(first_payload + host_result)
                with self.assertRaisesRegex(ValueError, "requires 0 host payload bytes"):
                    capture("loss-rejoin-result")
                host_log.write_text(offer + host_result)
                self.assertEqual(capture("loss-rejoin-result")["host_payload_bytes"], 0)
                settings_path.write_text(original)
                guest_log.write_text(guest_personal_log)
                with self.assertRaisesRegex(ValueError, "has not relaunched"):
                    capture("loss-rejoin")
                guest_pid = "105"
                replacement = capture("loss-rejoin")
                self.assertTrue(replacement["replacement_match_verified"])
                self.assertTrue(replacement["preset_restored"])
                self.assertEqual(replacement["host_payload_bytes"], 0)

                # Guest crash uses the same no-cache profile but must not be
                # mistaken for a graceful relaunch.
                settings_path.write_text(json.dumps(temporary))
                guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n")
                guest_pid = "106"
                with self.assertRaisesRegex(ValueError, "capture an unfinished third match"):
                    capture("crash-active")
                host_log.write_text(offer + "Player red will be lead by human\n")
                crashed = capture("crash-active")
                self.assertEqual(crashed["guest_game_pid"], 106)
                (workspace / "controlled-guest-crash.json").write_text(json.dumps({
                    "guest_game_pid_before_force_stop": 106, "isolated_guest_force_stopped": True}))
                settings_path.write_text(original)
                guest_log.write_text(guest_personal_log)
                guest_pid = "107"
                recovered = capture("crash-restored")
                self.assertTrue(recovered["controlled_guest_crash_recovered"])
                self.assertTrue(recovered["installed_mods_unchanged"])
                self.assertTrue(recovered["preset_restored"])
                self.assertFalse(cached.exists())
                self.assertNotIn(relative, pulled)
                return
            # Even a matched pair of upgraded devices cannot reuse old match evidence.
            apk_digest.update({"host-device": "b" * 64, "guest-device": "b" * 64})
            expected["apk_sha256"] = "b" * 64
            expected_file.write_text(json.dumps(expected))
            with self.assertRaisesRegex(ValueError, "changed since baseline"):
                capture("first")
            apk_digest.update({"host-device": "a" * 64, "guest-device": "a" * 64})
            expected["apk_sha256"] = "a" * 64
            expected_file.write_text(json.dumps(expected))
            with self.assertRaisesRegex(ValueError, "first match"):
                capture("repeat")
            with self.assertRaisesRegex(ValueError, "same devices"):
                capture("first", "guest-device", "host-device")
            cached.parent.mkdir(parents=True)
            shutil.copyfile(host / "lan-mod-shares" / (root + ".zip"), cached)
            # Independently exercise a first-download loss before either normal result screen.
            early = self.base / "android-first-loss"
            shutil.copytree(workspace / "baseline", early / "baseline")

            def capture_early(phase, **kwargs):
                return capture_android_evidence(phase, early, expected_file,
                                                "host-device", "guest-device", **kwargs)

            settings_path = guest / "config/modSettings.json"
            original = settings_path.read_text()
            temporary = json.loads(original)
            temporary["activePreset"] = "__vcmi_lan_session"
            temporary["presets"]["__vcmi_lan_session"] = {
                "mods": ["vcmi", "lan-ci-fixture", root],
                "settings": {root: {"units": True}}}
            temporary["lanSession"] = {"originalPresetName": json.loads(original)["activePreset"]}
            settings_path.write_text(json.dumps(temporary))
            host_log.write_text(offer + "Player red will be lead by human\n")
            guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n")
            with self.assertRaisesRegex(ValueError, "full initial archive payload"):
                capture_early("first-loss-active")
            host_log.write_text(first_payload + "Player red will be lead by human\n")
            with self.assertRaisesRegex(ValueError, "before rejoining"):
                capture_early("first-loss-rejoin-result")
            active = capture_early("first-loss-active", require_receive_timeout=True)
            self.assertEqual(active["host_payload_bytes"], size)
            self.assertTrue(active["temporary_preset_active"])
            with self.assertRaisesRegex(ValueError, "temporary LAN session"):
                capture_early("first-loss-restored")
            settings_path.write_text(original)
            guest_log.write_text(guest_personal_log)
            guest_pid = "102"
            helper_log = "I/VCMILanRelaunch: Personal preset relaunch started for game PID 101\n"
            with self.assertRaisesRegex(ValueError, "missing fresh TCP receive inactivity"):
                capture_early("first-loss-restored")
            network_log = "12-05 08:05:00.000 101 103 W VCMI-network: " + timeout_marker + "\n"
            restored = capture_early("first-loss-restored")
            self.assertTrue(restored["receive_timeout_observed"])
            self.assertTrue(restored["personal_relaunch_helper_observed"])
            self.assertTrue(restored["preset_restored"])
            with self.assertRaisesRegex(ValueError, "match result before restoration"):
                capture_early("first-loss-rejoin")
            host_log.write_text(first_payload + host_result)
            guest_log.write_text(guest_result)
            with self.assertRaisesRegex(ValueError, "requires 0 host payload bytes"):
                capture_early("first-loss-rejoin-result")
            host_log.write_text(offer + host_result)
            self.assertEqual(capture_early("first-loss-rejoin-result")["host_payload_bytes"], 0)
            guest_log.write_text(guest_personal_log)
            rejoined = capture_early("first-loss-rejoin")
            self.assertTrue(rejoined["first_download_loss_rejoin_verified"])
            self.assertEqual(rejoined["first_host_payload_bytes"], size)
            self.assertEqual(rejoined["repeat_host_payload_bytes"], 0)
            self.assertTrue(rejoined["guest_personal_mods_loaded"])
            self.assertTrue(rejoined["preset_restored"])
            self.assertEqual(rejoined["client_match_results"]["guest"]["result"], "defeat")
            self.assertNotIn("both_rounds_result_screens_verified", rejoined)
            with self.assertRaisesRegex(ValueError, "continue the first-download loss scenario"):
                capture_early("first")
            guest_pid = "101"
            helper_log = network_log = ""

            host_log.write_text(first_payload + host_result)
            guest_log.write_text(guest_result.replace("defeat", "victory"))
            with self.assertRaisesRegex(ValueError, "complementary results"):
                capture("first-result")
            self.assertFalse((workspace / "first-result").exists())
            guest_log.write_text(guest_result)
            host_log.write_text(offer + host_result)
            with self.assertRaisesRegex(ValueError, "first-result requires"):
                capture("first-result")
            self.assertFalse((workspace / "first-result").exists())
            host_log.write_text(first_payload + host_result)
            guest_log.write_text(guest_result.replace(guest_host_loads, guest_personal_loads))
            with self.assertRaisesRegex(ValueError, "host runtime mod load mismatch"):
                capture("first-result")
            guest_log.write_text(guest_result)
            result = capture("first-result")
            self.assertTrue(result["guest_host_mods_loaded"])
            self.assertEqual(result["client_match_results"]["guest"]["result"], "defeat")
            self.assertEqual(result["host_payload_bytes"], size)
            # A guest relaunch can replace both current log files; use the saved result.
            host_log.write_text("restarted host")
            guest_log.write_text("restarted guest")
            with self.assertRaisesRegex(ValueError, "personal runtime mod load mismatch"):
                capture("first")
            guest_log.write_text(guest_personal_log)
            self.assertTrue(capture("first")["guest_personal_mods_loaded"])
            with self.assertRaisesRegex(ValueError, "already exists"):
                capture("first-result")
            settings_path.write_text(json.dumps(temporary_first))
            host_log.write_text(first_payload + "Player red will be lead by human\n"
                                "Human turn received for player red\n"
                                "Human turn accepted for player red\n")
            guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n"
                                 "Human turn received for player blue\n"
                                 "Human turn accepted for player blue\n")
            with self.assertRaisesRegex(ValueError, "repeat turn requires 0 host payload bytes"):
                capture("repeat-turn")
            self.assertFalse((workspace / "repeat-turn").exists())
            host_log.write_text(offer + "Player red will be lead by human\n"
                                "Human turn received for player red\n"
                                "Human turn accepted for player red\n")
            mark_turn_mode(host_log, "red", "direct")
            mark_turn_mode(guest_log, "blue", "direct")
            with host_log.open("a") as log:
                log.write("Hero movement applied for player blue\n")
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            advance_second_turn(host_log, "red", "blue")
            advance_second_turn(guest_log, "blue", "red")
            with self.assertRaisesRegex(ValueError, "host has not applied a remote hero movement in the second turn"):
                capture("repeat-turn", require_direct_turn=True, require_second_turn=True)
            with host_log.open("a") as log:
                log.write("Hero movement applied for player blue\n")
            with guest_log.open("a") as log:
                log.write("Hero movement applied for player red\n")
            with self.assertRaisesRegex(ValueError, "missing map-resume sequence"):
                capture("repeat-turn", require_direct_turn=True, require_second_turn=True, require_map_resume=True)
            with guest_log.open("a") as log:
                log.write("Server gives turn to red\nServer ends turn of blue\n"
                          "Completing adventure map animation before hiding the map\n"
                          "Hero movement applied for player red\n")
            with self.assertRaisesRegex(ValueError, "missing map-resume sequence"):
                capture("repeat-turn", require_direct_turn=True, require_second_turn=True, require_map_resume=True)
            with guest_log.open("a") as log:
                log.write("Human turn received for player blue\nHuman turn accepted for player blue\n")
            live_repeat = capture("repeat-turn", require_direct_turn=True, require_second_turn=True, require_map_resume=True)
            self.assertTrue(live_repeat["guest_map_animation_completed_and_turn_resumed"])
            self.assertTrue(live_repeat["both_clients_accepted_second_turn_and_applied_remote_movement"])
            self.assertTrue(live_repeat["both_clients_applied_remote_hero_movement"])
            self.assertTrue(live_repeat["both_clients_direct_turn_confirmation"])
            self.assertTrue(live_repeat["both_clients_accepted_gameplay_turn"])
            self.assertEqual(live_repeat["host_payload_bytes"], 0)
            self.assertTrue(live_repeat["temporary_preset_active"])
            self.assertEqual(settings_path.read_text(), json.dumps(temporary_first))
            settings_path.write_text(original_first)
            self.assertEqual(live_repeat["sha256"], digest)
            self.assertEqual(live_repeat["bytes"], size)
            guest_log.write_text(guest_personal_log)
            host_log.write_text(first_payload)
            with self.assertRaisesRegex(ValueError, "0 repeat payload"):
                capture("repeat")
            self.assertFalse((workspace / "repeat").exists())
            host_log.write_text(first_payload + host_result)
            guest_log.write_text(guest_result)
            with self.assertRaisesRegex(ValueError, "repeat-result requires 0 host payload bytes"):
                capture("repeat-result")
            self.assertFalse((workspace / "repeat-result").exists())
            host_log.write_text(offer + host_result)
            with self.assertRaisesRegex(ValueError, "map-resume result is not from the recorded live match"):
                capture("repeat-result")
            self.assertFalse((workspace / "repeat-result").exists())
            host_log.write_bytes((workspace / "repeat-turn/host.log").read_bytes()
                                 + b"Scenario result screen opened: victory\n")
            guest_log.write_bytes((workspace / "repeat-turn/guest.log").read_bytes()
                                  + b"Scenario result screen opened: defeat\n")
            original_pid = guest_pid
            guest_pid = str(int(guest_pid) + 1)
            with self.assertRaisesRegex(ValueError, "same guest game process"):
                capture("repeat-result")
            guest_pid = original_pid
            result = capture("repeat-result")
            self.assertEqual(result["host_payload_bytes"], 0)
            self.assertTrue(result["guest_map_animation_completed_and_turn_resumed"])
            host_log.write_text("restarted host")
            guest_log.write_text(guest_personal_log)
            evidence = capture("repeat")
            self.assertTrue(evidence["guest_personal_mods_loaded"])
            self.assertEqual(evidence["first_host_payload_bytes"], size)
            self.assertEqual(evidence["repeat_host_payload_bytes"], 0)
            self.assertTrue(evidence["preset_restored_after_both_rounds"])
            with self.assertRaisesRegex(ValueError, "already exists"):
                capture("repeat")
            with self.assertRaisesRegex(ValueError, "record the host loss restoration"):
                capture("loss-rejoin-result")
            with self.assertRaisesRegex(ValueError, "active LAN match"):
                capture("loss-restored")
            with self.assertRaisesRegex(ValueError, "active host LAN preset"):
                capture("loss-active")
            settings_path = guest / "config/modSettings.json"
            original = settings_path.read_text()
            temporary = json.loads(original)
            temporary["activePreset"] = "__vcmi_lan_session"
            temporary["presets"]["__vcmi_lan_session"] = {
                "mods": ["vcmi", "lan-ci-fixture", root],
                "settings": {root: {"units": True}}}
            temporary["lanSession"] = {"originalPresetName": "personal"}
            settings_path.write_text(json.dumps(temporary))
            host_log.write_text(offer + host_result)
            guest_log.write_text(guest_result)
            with self.assertRaisesRegex(ValueError, "unfinished third match"):
                capture("loss-active")
            host_log.write_text(offer + "Player red will be lead by human\n")
            guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n")
            helper_log = "I/VCMILanRelaunch: Personal preset relaunch started for game PID 101\n"
            network_log = "12-05 08:00:00.000 101 103 W VCMI-network: " + timeout_marker + "\n"
            active = capture("loss-active", require_receive_timeout=True)
            self.assertTrue(active["require_receive_timeout"])
            self.assertTrue(active["temporary_preset_active"])
            self.assertEqual(active["guest_game_pid"], 101)
            with self.assertRaisesRegex(ValueError, "temporary LAN session"):
                capture("loss-restored")
            settings_path.write_text(original)
            cache_bytes = cached.read_bytes()
            cached.write_bytes(b"corrupted")
            with self.assertRaisesRegex(ValueError, "cache does not match"):
                capture("loss-restored")
            cached.write_bytes(cache_bytes)
            with self.assertRaisesRegex(ValueError, "has not restarted"):
                capture("loss-restored")
            guest_pid = "102"
            with self.assertRaisesRegex(ValueError, "missing fresh Android"):
                capture("loss-restored")
            helper_log += "I/VCMILanRelaunch: Personal preset relaunch started for game PID 101\n"
            with self.assertRaisesRegex(ValueError, "personal runtime mod load mismatch"):
                capture("loss-restored")
            guest_log.write_text(guest_personal_loads)
            with self.assertRaisesRegex(ValueError, "fresh personal-preset client"):
                capture("loss-restored")
            guest_log.write_text(guest_personal_log)
            with self.assertRaisesRegex(ValueError, "missing fresh TCP receive inactivity"):
                capture("loss-restored")
            self.assertFalse((workspace / "loss-restored").exists())
            network_log += "12-05 08:05:00.000 101 103 W VCMI-network: " + timeout_marker + "\n"
            restored = capture("loss-restored")
            self.assertTrue(restored["receive_timeout_observed"])
            self.assertEqual((workspace / "loss-restored/guest-network.log").read_text(), network_log)
            self.assertTrue(restored["preset_restored"])
            self.assertTrue(restored["personal_relaunch_helper_observed"])
            self.assertTrue(restored["personal_client_initialized"])
            self.assertEqual((restored["old_guest_game_pid"], restored["guest_game_pid"]), (101, 102))
            with self.assertRaisesRegex(ValueError, "capture the replacement match result"):
                capture("loss-rejoin")
            settings_path.write_text(json.dumps(temporary))
            host_log.write_text(offer + host_result)
            guest_log.write_text(guest_result)
            with self.assertRaisesRegex(ValueError, "did not relaunch"):
                capture("loss-rejoin-result")
            guest_pid = "104"
            host_log.write_text(first_payload + host_result)
            with self.assertRaisesRegex(ValueError, "requires 0 host payload bytes"):
                capture("loss-rejoin-result")
            host_log.write_text(offer + host_result)
            self.assertEqual(capture("loss-rejoin-result")["host_payload_bytes"], 0)
            settings_path.write_text(original)
            guest_log.write_text(guest_personal_log)
            with self.assertRaisesRegex(ValueError, "has not relaunched"):
                capture("loss-rejoin")
            guest_pid = "105"
            replacement = capture("loss-rejoin")
            self.assertTrue(replacement["replacement_match_verified"])
            self.assertTrue(replacement["preset_restored"])
            self.assertEqual(replacement["host_payload_bytes"], 0)
            # A separate match with the same cached archive is interrupted by a guest crash.
            settings_path.write_text(json.dumps(temporary))
            host_log.write_text(offer + "Player red will be lead by human\n")
            guest_log.write_text(guest_host_loads + "Player blue will be lead by human\n")
            guest_pid = "106"
            self.assertEqual(capture("crash-active")["guest_game_pid"], 106)
            settings_path.write_text(original)
            guest_pid = "107"
            guest_log.write_text(guest_personal_log)
            receipt = workspace / "controlled-guest-crash.json"
            receipt.write_text(json.dumps({"guest_game_pid_before_force_stop": 999,
                                           "isolated_guest_force_stopped": True}))
            with self.assertRaisesRegex(ValueError, "missing controlled guest"):
                capture("crash-restored")
            receipt.write_text(json.dumps({"guest_game_pid_before_force_stop": 106,
                                           "isolated_guest_force_stopped": True}))
            restored = capture("crash-restored")
            self.assertTrue(restored["controlled_guest_crash_recovered"])
            self.assertFalse(restored["personal_relaunch_helper_observed"])
            self.assertEqual((restored["old_guest_game_pid"], restored["guest_game_pid"]), (106, 107))
        self.assertIn("cache/VCMI_Client_log.txt", pulled)
        allowed_paths = ("config/", "Mods/", "lan-mod-archives/", "cache/")
        if native:
            allowed_paths += ("lan-mod-shares/",)
            self.assertIn("lan-mod-shares/" + root + ".zip", pulled)
        self.assertTrue(all(path.startswith(allowed_paths) for path in pulled))
        self.assertTrue(evidence["both_rounds_result_screens_verified"])
        self.assertEqual(evidence["client_match_results"]["repeat"]["host"]["result"], "victory")
        self.assertEqual((workspace / "first/host.log").read_text(), first_payload + host_result)
        expected_repeat_host = (workspace / "repeat-turn/host.log").read_bytes() + b"Scenario result screen opened: victory\n"
        expected_repeat_guest = (workspace / "repeat-turn/guest.log").read_bytes() + b"Scenario result screen opened: defeat\n"
        self.assertEqual((workspace / "repeat-result/host.log").read_bytes(), expected_repeat_host)
        self.assertEqual((workspace / "repeat/host.log").read_bytes(), expected_repeat_host)
        self.assertEqual((workspace / "repeat-result/guest.log").read_bytes(), expected_repeat_guest)
        self.assertFalse(any(p.suffix.lower() in {".lod", ".snd", ".vid", ".h3c"}
                             for p in workspace.rglob("*")))

    def test_controlled_android_loss_stops_only_host_and_waits_for_guest(self):
        workspace = self.base / "controlled"
        workspace.mkdir()
        expected = self.base / "expected.json"
        package = "is.xyz.vcmi.lanacceptance"
        restored = {"preset_restored": True, "guest_game_pid": 102}
        with patch("utils.lan_gui_acceptance.capture_android_evidence",
                   side_effect=[{"guest_game_pid": 101}, ValueError("still active"), restored]) as capture, \
                patch("utils.lan_gui_acceptance.subprocess.run") as adb, \
                patch("utils.lan_gui_acceptance.time.sleep"):
            adb.side_effect = [subprocess.CompletedProcess([], 0, stdout=value)
                               for value in ("201", "101", "", "stopped")]
            evidence = interrupt_android_host(workspace, expected, "host", "guest")
            self.assertEqual(evidence["guest_recovery"], restored)
            self.assertEqual(evidence["host_game_pid_before_force_stop"], 201)
            self.assertTrue(evidence["isolated_host_force_stopped"])
            self.assertEqual(adb.call_args_list[2].args[0],
                             ["adb", "-s", "host", "shell", "am", "force-stop", package])
            self.assertEqual(adb.call_count, 4)
            self.assertEqual([call.args[0] for call in capture.call_args_list],
                             ["loss-active", "loss-restored", "loss-restored"])
            self.assertEqual(json.loads((workspace / "controlled-host-loss.json").read_text()), evidence)

    def test_controlled_android_guest_crash_stops_only_guest(self):
        workspace = self.base / "guest-crash"
        workspace.mkdir()
        expected = self.base / "expected.json"
        package = "is.xyz.vcmi.lanacceptance"
        with patch("utils.lan_gui_acceptance.capture_android_evidence",
                   return_value={"guest_game_pid": 101}) as capture, \
                patch("utils.lan_gui_acceptance.subprocess.run") as adb:
            adb.side_effect = [subprocess.CompletedProcess([], 0, stdout=value)
                               for value in ("101", "", "stopped")]
            evidence = interrupt_android_guest(workspace, expected, "host", "guest")
            capture.assert_called_once_with("crash-active", workspace, expected, "host", "guest", installed_only=False)
            self.assertEqual(adb.call_args_list[1].args[0],
                             ["adb", "-s", "guest", "shell", "am", "force-stop", package])
            self.assertTrue(all(call.args[0][2] == "guest" for call in adb.call_args_list))
            self.assertEqual(json.loads((workspace / "controlled-guest-crash.json").read_text()), evidence)

    def test_controlled_android_loss_rejects_changed_guest_before_stopping_host(self):
        with patch("utils.lan_gui_acceptance.capture_android_evidence",
                   return_value={"guest_game_pid": 101}), \
                patch("utils.lan_gui_acceptance.subprocess.run") as adb:
            adb.side_effect = [subprocess.CompletedProcess([], 0, stdout=value)
                               for value in ("201", "102")]
            with self.assertRaisesRegex(ValueError, "process changed"):
                interrupt_android_host(self.base, self.base / "expected.json", "host", "guest")
            self.assertEqual(adb.call_count, 2)

    def test_requires_owned_data_and_does_not_touch_workspace_on_failure(self):
        (self.owned / "Data" / "H3sprite.lod").unlink()
        workspace = self.base / "session"
        with self.assertRaisesRegex(ValueError, "original Heroes III"):
            stage_fixture(self.owned, workspace)
        self.assertFalse(workspace.exists())


if __name__ == "__main__":
    unittest.main()
