"""Verify that refreshed Android kits keep the original device/fixture binding."""
import json
from pathlib import Path
import tempfile
import unittest

from utils.lan_gui_acceptance import prepare_android_fixture
from utils.refresh_lan_android_kit import APK, MAP, digest, refresh_kit


class RefreshLanAndroidKitTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        base = Path(temp.name)
        self.kit, self.fresh = base / "kit", base / "fresh"
        self.kit.mkdir()
        self.fresh.mkdir()
        self.apk_source, self.tools_source = "a" * 40, "b" * 40
        self.tools = base / "tools"
        self.tools.mkdir()
        (self.kit / "utils").mkdir()
        for name in ("lan_gui_acceptance.py", "lan_mod_share.py"):
            (self.tools / name).write_text("new tool\n", encoding="utf-8")
            (self.kit / "utils" / name).write_text("old tool\n", encoding="utf-8")
        (self.kit / APK).write_bytes(b"synthetic APK identity for packaging test")
        self.apk_digest = digest(self.kit / APK)
        (self.kit / "SHA256SUMS").write_text(f"{self.apk_digest}  {APK}\n")
        (self.kit / "SOURCE.txt").write_text(
            f"Corresponding source: https://github.com/husk007/vcmi/tree/{self.apk_source}\n")
        (self.kit / "README.txt").write_text("original instructions\n")
        for name in ("fixture", "fixture-native"):
            native = name == "fixture-native"
            expected = prepare_android_fixture(self.kit / name, native_publication=native)
            prepare_android_fixture(self.fresh / name, native_publication=native)
            expected["apk_sha256"] = self.apk_digest
            (self.kit / name / "expected.json").write_text(json.dumps(expected))
            for role in ("host", "guest"):
                path = self.kit / name / role / MAP
                path.parent.mkdir()
                path.write_bytes(b"generated map placeholder")
            map_digest = digest(self.kit / name / "host" / MAP)
            (self.kit / name / "MAP_SOURCE.txt").write_text(f"SHA-256: {map_digest}\n")

    def refresh(self):
        return refresh_kit(self.kit, self.fresh, self.tools, self.apk_source, self.tools_source)

    def test_refresh_preserves_apk_map_and_archive_bindings(self):
        before = {path: digest(path) for path in self.kit.rglob("*") if path.is_file()
                  and path.name != "README.txt" and path.parent.name != "utils"}
        self.assertEqual(self.refresh(), self.apk_digest)
        self.assertEqual(before, {path: digest(path) for path in before})
        self.assertEqual((self.kit / "utils/lan_gui_acceptance.py").read_text(), "new tool\n")
        self.assertIn(self.tools_source, (self.kit / "TOOLS_SOURCE.txt").read_text())
        self.assertIn("--deploy-android-fixture", (self.kit / "README.txt").read_text())

    def test_changed_fixture_cannot_be_paired_with_old_apk(self):
        (self.fresh / "fixture/guest/config/modSettings.json").write_text("{}")
        with self.assertRaisesRegex(ValueError, "fixture content changed"):
            self.refresh()
        self.assertEqual((self.kit / "utils/lan_gui_acceptance.py").read_text(), "old tool\n")

    def test_changed_map_cannot_be_published(self):
        (self.kit / "fixture-native/guest" / MAP).write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "map digest mismatch"):
            self.refresh()
        self.assertEqual((self.kit / "utils/lan_gui_acceptance.py").read_text(), "old tool\n")
