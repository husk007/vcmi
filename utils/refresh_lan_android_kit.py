#!/usr/bin/env python3
"""Refresh the acceptance tools in an already built, isolated Android kit.

The APK, map, generated mod payloads and their original SHA-256 bindings stay
unchanged. A fixture format/content change requires a new complete APK kit.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil


APK = "VCMI-LAN-acceptance-arm64.apk"
MAP = "Maps/LanTwoHumanAcceptanceMap.h3m"
ARCHIVE = "lan-mod-shares/lan-ci-extra.zip"
TOOLS = ("lan_gui_acceptance.py", "lan_mod_share.py")
FIXTURES = ("fixture", "fixture-native")


def digest(path: Path) -> str:
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def overlay_files(profile: Path) -> dict:
    return {
        path.relative_to(profile).as_posix(): digest(path)
        for path in profile.rglob("*")
        if path.is_file() and path.relative_to(profile).as_posix() not in (MAP, ARCHIVE)
    }


def refresh_kit(kit: Path, fresh: Path, tools: Path, apk_source: str, tools_source: str):
    for revision in (apk_source, tools_source):
        if not re.fullmatch(r"[0-9a-f]{40}", revision):
            raise ValueError("expected full Git commit SHA")
    source = (kit / "SOURCE.txt").read_text(encoding="utf-8").splitlines()[0]
    if source != f"Corresponding source: https://github.com/husk007/vcmi/tree/{apk_source}":
        raise ValueError("APK artifact source does not match the selected successful run")
    if any(path.is_symlink() or path.suffix.lower() in (".lod", ".snd", ".vid", ".h3c")
           for path in kit.rglob("*")):
        raise ValueError("unexpected linked or commercial data in Android kit")
    apk_digest = digest(kit / APK)
    if (kit / "SHA256SUMS").read_text(encoding="utf-8").split() != [apk_digest, APK]:
        raise ValueError("APK digest does not match the original kit")

    # Validate both profiles and the original bindings before replacing any tool.
    for name in FIXTURES:
        old = kit / name
        new = fresh / name
        expected = json.loads((old / "expected.json").read_text(encoding="utf-8"))
        generated = json.loads((new / "expected.json").read_text(encoding="utf-8"))
        if expected.get("apk_sha256") != apk_digest:
            raise ValueError(f"{name}: APK digest is not bound to the fixture")
        # Generated ZIP timestamps can differ; retain the old verified archive.
        excluded = {"apk_sha256", "sha256", "bytes"}
        if ({k: v for k, v in expected.items() if k not in excluded}
                != {k: v for k, v in generated.items() if k not in excluded}):
            raise ValueError(f"{name}: fixture metadata changed; rebuild the APK kit")
        map_source = (old / "MAP_SOURCE.txt").read_text(encoding="utf-8")
        match = re.search(r"^SHA-256: ([0-9a-f]{64})$", map_source, re.MULTILINE)
        if not match:
            raise ValueError(f"{name}: missing original map digest")
        for role in ("host", "guest"):
            if digest(old / role / MAP) != match[1]:
                raise ValueError(f"{name}/{role}: generated map digest mismatch")
            if overlay_files(old / role) != overlay_files(new / role):
                raise ValueError(f"{name}/{role}: fixture content changed; rebuild the APK kit")
        if (old / "guest" / ARCHIVE).exists() or (old / "guest" / "lan-mod-archives").exists():
            raise ValueError(f"{name}: guest must start without the host archive or cache")
        archive = old / "host" / ARCHIVE
        if name == "fixture-native":
            if archive.exists():
                raise ValueError("native publication fixture must not have a prepublished ZIP")
        elif digest(archive) != expected.get("sha256") or archive.stat().st_size != expected.get("bytes"):
            raise ValueError("original host archive digest or size mismatch")

    for name in TOOLS:
        shutil.copyfile(tools / name, kit / "utils" / name)
    for name in FIXTURES:
        shutil.copyfile(fresh / name / "README.txt", kit / name / "README.txt")
    (kit / "TOOLS_SOURCE.txt").write_text(
        f"APK source: https://github.com/husk007/vcmi/tree/{apk_source}\n"
        f"Acceptance tools: https://github.com/husk007/vcmi/tree/{tools_source}\n",
        encoding="utf-8")
    readme = kit / "README.txt"
    original = readme.read_text(encoding="utf-8")
    readme.write_text(
        "Ready-to-deploy acceptance kit: existing signed APK plus refreshed tools.\n"
        "See TOOLS_SOURCE.txt for the two separate source revisions. No APK rebuild.\n"
        "After importing owned assets and stopping both isolated apps, use:\n"
        "  python3 utils/lan_gui_acceptance.py --deploy-android-fixture fixture "
        "--host-serial HOST_SERIAL --guest-serial GUEST_SERIAL\n"
        "Use fixture/expected.json for all captures and follow fixture/README.txt.\n\n"
        + original, encoding="utf-8")
    return apk_digest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kit", required=True, type=Path)
    parser.add_argument("--fresh", required=True, type=Path)
    parser.add_argument("--tools", required=True, type=Path)
    parser.add_argument("--apk-source", required=True)
    parser.add_argument("--tools-source", required=True)
    args = parser.parse_args()
    print("Verified unchanged APK SHA-256:", refresh_kit(
        args.kit, args.fresh, args.tools, args.apk_source, args.tools_source))


if __name__ == "__main__":
    main()
