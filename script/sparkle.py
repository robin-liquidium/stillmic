"""Shared Sparkle-compatible appcast configuration and on-demand release signing tools."""

import hashlib
import json
import plistlib
import shutil
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CONFIG = json.loads((ROOT / "sparkle.json").read_text())
PUBLIC_KEY = CONFIG["public_key"]
SPARKLE_VERSION = "2.10.0"
SPARKLE_TARBALL_URL = f"https://github.com/sparkle-project/Sparkle/releases/download/{SPARKLE_VERSION}/Sparkle-{SPARKLE_VERSION}.tar.xz"
SPARKLE_TARBALL_SHA256 = "c2bf58aa8387266ac179357b1415d6f2635f044da8be41042af32425dae6da0c"
LEGACY_ARTIFACT = ROOT / ".build/artifacts/sparkle/Sparkle"
TOOLS_CACHE = ROOT / ".build/sparkle-tools"


def tool(name: str) -> Path:
    for root in (TOOLS_CACHE, LEGACY_ARTIFACT):
        path = root / "bin" / name
        if path.is_file():
            return path
    TOOLS_CACHE.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="sparkle-tools-", dir=str(TOOLS_CACHE)) as tmp:
        tmp_path = Path(tmp)
        archive = tmp_path / f"Sparkle-{SPARKLE_VERSION}.tar.xz"
        urllib.request.urlretrieve(SPARKLE_TARBALL_URL, archive)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        if digest != SPARKLE_TARBALL_SHA256:
            raise ValueError(f"Sparkle tarball SHA-256 mismatch: {digest}")
        extracted = tmp_path / "extracted"
        extracted.mkdir()
        subprocess.run(["tar", "-xf", str(archive), "-C", str(extracted), "bin"], check=True)
        extracted_bin = extracted / "bin"
        if not (extracted_bin / name).is_file():
            raise FileNotFoundError(f"Missing Sparkle tool: {name}")
        target_bin = TOOLS_CACHE / "bin"
        if target_bin.exists():
            shutil.rmtree(target_bin)
        extracted_bin.rename(target_bin)
    path = TOOLS_CACHE / "bin" / name
    if not path.is_file():
        raise FileNotFoundError(f"Missing Sparkle tool: {name}")
    return path


def plist_settings() -> dict:
    return {
        "SUFeedURL": CONFIG["feed_url"],
        "SUPublicEDKey": PUBLIC_KEY,
        "SUEnableAutomaticChecks": True,
        "SUAutomaticallyUpdate": True,
        "SUEnableSystemProfiling": False,
        "SUVerifyUpdateBeforeExtraction": True,
        "SURequireSignedFeed": True,
    }


if __name__ == "__main__":
    app = Path(sys.argv[1])
    plist = app / "Contents/Info.plist"
    info = plistlib.loads(plist.read_bytes())
    info.update(plist_settings())
    plist.write_bytes(plistlib.dumps(info))
