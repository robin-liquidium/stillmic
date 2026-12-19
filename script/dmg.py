#!/usr/bin/env python3
"""Build and verify the Stillmic drag-to-Applications DMG installer."""

import argparse
import hashlib
import os
import plistlib
import re
import subprocess
import tempfile
import urllib.request
from pathlib import Path
from typing import Optional

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "dist" / "release"
APP_NAME = "Stillmic"
DMG_BACKGROUND_SOURCE = ROOT / "Resources" / "StillmicDMGBackground.svg"
DMG_BACKGROUND_NAME = "StillmicDMGBackground.png"
DMG_BACKGROUND_WIDTH = 640
DMG_BACKGROUND_HEIGHT = 320

CREATE_DMG_VERSION = "1.3.0"
CREATE_DMG_TARBALL_URL = (
    f"https://github.com/create-dmg/create-dmg/archive/refs/tags/v{CREATE_DMG_VERSION}.tar.gz"
)
CREATE_DMG_TARBALL_SHA256 = "c50d2bc97c3d6292642bac55f530d247eaf4bf65ee605f26b4caf339383e381c"
TARBALL_CACHE = ROOT / ".build" / f"create-dmg-{CREATE_DMG_VERSION}.tar.gz"
CREATE_DMG_TIMEOUT_SECONDS = 300

WINDOW_POS = ("200", "120")
WINDOW_SIZE = ("640", "390")
ICON_SIZE = "112"
TEXT_SIZE = "14"
APP_ICON_POS = ("160", "160")
DROP_LINK_POS = ("480", "160")


def run(*args: object, capture: bool = False, timeout: Optional[int] = None) -> str:
    result = subprocess.run(
        list(map(str, args)),
        check=True,
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        timeout=timeout,
    )
    return result.stdout or ""


def ensure_create_dmg(extract_dir: Path) -> Path:
    TARBALL_CACHE.parent.mkdir(parents=True, exist_ok=True)
    if not TARBALL_CACHE.is_file():
        tmp_archive = extract_dir / TARBALL_CACHE.name
        urllib.request.urlretrieve(CREATE_DMG_TARBALL_URL, tmp_archive)
        digest = hashlib.sha256(tmp_archive.read_bytes()).hexdigest()
        if digest != CREATE_DMG_TARBALL_SHA256:
            raise ValueError(f"create-dmg tarball SHA-256 mismatch: {digest}")
        tmp_archive.replace(TARBALL_CACHE)

    digest = hashlib.sha256(TARBALL_CACHE.read_bytes()).hexdigest()
    if digest != CREATE_DMG_TARBALL_SHA256:
        raise ValueError(f"Cached create-dmg tarball SHA-256 mismatch: {digest}")

    tool_dir = extract_dir / "create-dmg"
    tool_dir.mkdir()
    run("tar", "-xzf", TARBALL_CACHE, "--strip-components=1", "-C", tool_dir)
    binary = tool_dir / "create-dmg"
    if not binary.is_file():
        raise FileNotFoundError("Missing create-dmg executable in extracted archive")
    binary.chmod(0o755)
    return binary


def create_dmg_command(create_dmg_bin: Path, background_png: Path, dmg_path: Path, staging_dir: Path) -> list[str]:
    return [
        str(create_dmg_bin),
        "--overwrite",
        "--volname",
        APP_NAME,
        "--background",
        str(background_png),
        "--window-pos",
        *WINDOW_POS,
        "--window-size",
        *WINDOW_SIZE,
        "--icon-size",
        ICON_SIZE,
        "--text-size",
        TEXT_SIZE,
        "--icon",
        f"{APP_NAME}.app",
        *APP_ICON_POS,
        "--hide-extension",
        f"{APP_NAME}.app",
        "--app-drop-link",
        *DROP_LINK_POS,
        "--filesystem",
        "APFS",
        str(dmg_path),
        str(staging_dir),
    ]


def build_dmg(app_path: Path, dmg_path: Path, signing_identity: Optional[str] = None) -> Path:
    if not app_path.is_dir():
        raise FileNotFoundError(f"Missing app bundle: {app_path}")
    if not DMG_BACKGROUND_SOURCE.is_file():
        raise FileNotFoundError(f"Missing DMG background: {DMG_BACKGROUND_SOURCE}")

    dmg_path.parent.mkdir(parents=True, exist_ok=True)
    dmg_path.unlink(missing_ok=True)

    with tempfile.TemporaryDirectory(prefix="stillmic-dmg-") as tmp:
        tmp_path = Path(tmp)
        create_dmg_bin = ensure_create_dmg(tmp_path)
        background_png = tmp_path / DMG_BACKGROUND_NAME
        staging_dir = tmp_path / "dmg-root"
        staging_dir.mkdir()

        run("/usr/bin/sips", "-s", "format", "png", DMG_BACKGROUND_SOURCE, "--out", background_png)
        run("/usr/bin/ditto", app_path, staging_dir / f"{APP_NAME}.app")
        run(
            *create_dmg_command(create_dmg_bin, background_png, dmg_path, staging_dir),
            timeout=CREATE_DMG_TIMEOUT_SECONDS,
        )

    if signing_identity and signing_identity != "-":
        run("/usr/bin/codesign", "--force", "--timestamp", "--sign", signing_identity, dmg_path)

    return dmg_path


def _sips_dimension(image_path: Path, prop: str) -> int:
    output = run("/usr/bin/sips", "-g", prop, image_path, capture=True)
    match = re.search(rf"{re.escape(prop)}:\s*(\d+)", output)
    if not match:
        raise ValueError(f"Could not read {prop} from {image_path}: {output}")
    return int(match.group(1))


def verify_dmg_layout(dmg_path: Path) -> None:
    if not dmg_path.is_file():
        raise FileNotFoundError(f"Missing DMG: {dmg_path}")

    with tempfile.TemporaryDirectory(prefix="stillmic-dmg-verify-") as mount_dir:
        mount = Path(mount_dir)
        attach_plist = run(
            "/usr/bin/hdiutil",
            "attach",
            "-readonly",
            "-nobrowse",
            "-plist",
            "-mountpoint",
            mount,
            dmg_path,
            capture=True,
        )
        try:
            entities = plistlib.loads(attach_plist.encode("utf-8")).get("system-entities", [])
            if not any(entity.get("content-hint") == "Apple_APFS" for entity in entities):
                raise ValueError("DMG does not use an APFS filesystem")

            if not (mount / f"{APP_NAME}.app").is_dir():
                raise ValueError(f"DMG is missing {APP_NAME}.app")

            applications = mount / "Applications"
            if not applications.is_symlink() or os.readlink(applications) != "/Applications":
                raise ValueError("DMG is missing the /Applications drop link")

            ds_store = mount / ".DS_Store"
            if not ds_store.is_file():
                raise ValueError("DMG is missing Finder layout metadata (.DS_Store)")
            if DMG_BACKGROUND_NAME.encode("ascii") not in ds_store.read_bytes():
                raise ValueError("DMG Finder metadata does not reference the custom background")

            background = mount / ".background" / DMG_BACKGROUND_NAME
            if not background.is_file():
                raise ValueError(f"DMG is missing background image: {DMG_BACKGROUND_NAME}")

            width = _sips_dimension(background, "pixelWidth")
            height = _sips_dimension(background, "pixelHeight")
            if (width, height) != (DMG_BACKGROUND_WIDTH, DMG_BACKGROUND_HEIGHT):
                raise ValueError(
                    f"DMG background dimensions are {width}x{height}, expected {DMG_BACKGROUND_WIDTH}x{DMG_BACKGROUND_HEIGHT}"
                )
        finally:
            detach = subprocess.run(
                ["/usr/bin/hdiutil", "detach", str(mount)],
                cwd=ROOT,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if detach.returncode != 0:
                subprocess.run(
                    ["/usr/bin/hdiutil", "detach", "-force", str(mount)],
                    cwd=ROOT,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, default=OUT / f"{APP_NAME}.app")
    parser.add_argument("--output", type=Path, default=OUT / f"{APP_NAME}.dmg")
    parser.add_argument("--verify-only", action="store_true")
    args = parser.parse_args()

    if not args.verify_only:
        signing_identity = os.environ.get("SIGNING_IDENTITY", "-")
        build_dmg(args.app, args.output, signing_identity=signing_identity)
    verify_dmg_layout(args.output)
    run("/usr/bin/hdiutil", "verify", args.output)
    print(args.output)


if __name__ == "__main__":
    main()
