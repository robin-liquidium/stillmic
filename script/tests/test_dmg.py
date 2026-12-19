import plistlib
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "script"))

import dmg


def _attach_plist(content_hint: str = "Apple_APFS") -> str:
    return plistlib.dumps({"system-entities": [{"content-hint": content_hint}]}).decode("utf-8")


class DmgTests(unittest.TestCase):
    def test_tarball_checksum_mismatch_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cache = root / "create-dmg-1.3.0.tar.gz"

            def fake_download(_url, dest):
                Path(dest).write_bytes(b"corrupted-tarball")

            with patch.object(dmg, "TARBALL_CACHE", cache), patch.object(
                dmg.urllib.request, "urlretrieve", side_effect=fake_download
            ):
                with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                    dmg.ensure_create_dmg(root)

    def test_cached_tarball_checksum_mismatch_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cache = root / "create-dmg-1.3.0.tar.gz"
            cache.write_bytes(b"tampered-cache")

            with patch.object(dmg, "TARBALL_CACHE", cache):
                with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
                    dmg.ensure_create_dmg(root)

    def test_create_dmg_command_matches_layout_contract(self):
        cmd = dmg.create_dmg_command(
            Path("/tmp/create-dmg"),
            Path("/tmp/StillmicDMGBackground.png"),
            Path("/tmp/Stillmic.dmg"),
            Path("/tmp/dmg-root"),
        )
        joined = " ".join(cmd)
        self.assertIn("--overwrite", cmd)
        self.assertIn("--volname Stillmic", joined)
        self.assertIn("--window-pos 200 120", joined)
        self.assertIn("--window-size 640 390", joined)
        self.assertIn("--icon-size 112", joined)
        self.assertIn("--text-size 14", joined)
        self.assertIn("--icon Stillmic.app 160 160", joined)
        self.assertIn("--hide-extension Stillmic.app", joined)
        self.assertIn("--app-drop-link 480 160", joined)
        self.assertIn("--filesystem APFS", joined)

    def test_build_dmg_signs_only_with_real_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            app = root / "Stillmic.app"
            app.mkdir()
            out_dmg = root / "Stillmic.dmg"
            calls = []

            def fake_run(*args, **_kwargs):
                calls.append(list(map(str, args)))
                return ""

            with patch.object(dmg, "ensure_create_dmg", return_value=Path("/usr/local/bin/create-dmg")), patch.object(
                dmg, "run", side_effect=fake_run
            ):
                dmg.build_dmg(app, out_dmg, signing_identity="-")
            self.assertFalse(any(call[0] == "/usr/bin/codesign" for call in calls))

            calls.clear()
            with patch.object(dmg, "ensure_create_dmg", return_value=Path("/usr/local/bin/create-dmg")), patch.object(
                dmg, "run", side_effect=fake_run
            ):
                dmg.build_dmg(app, out_dmg, signing_identity="Developer ID Application: Test (TEAMID)")
            self.assertEqual(
                calls[-1],
                [
                    "/usr/bin/codesign",
                    "--force",
                    "--timestamp",
                    "--sign",
                    "Developer ID Application: Test (TEAMID)",
                    str(out_dmg),
                ],
            )

    def test_verify_dmg_layout_validates_all_contract_elements(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fake_dmg = root / "Stillmic.dmg"
            fake_dmg.write_bytes(b"dmg")

            def populate_mount(*args, **kwargs):
                if args[0] == "/usr/bin/hdiutil" and args[1] == "attach":
                    mount = Path(args[args.index("-mountpoint") + 1])
                    (mount / "Stillmic.app").mkdir()
                    (mount / "Applications").symlink_to("/Applications")
                    bg_dir = mount / ".background"
                    bg_dir.mkdir()
                    (bg_dir / "StillmicDMGBackground.png").write_bytes(b"png")
                    (mount / ".DS_Store").write_bytes(b"header StillmicDMGBackground.png footer")
                    return _attach_plist("Apple_APFS")
                if args[0] == "/usr/bin/sips":
                    prop = args[2]
                    return f"  {prop}: {640 if prop == 'pixelWidth' else 320}\n"
                return ""

            with patch.object(dmg, "run", side_effect=populate_mount), patch.object(
                dmg.subprocess, "run"
            ) as detach:
                detach.return_value.returncode = 0
                dmg.verify_dmg_layout(fake_dmg)

    def test_verify_dmg_layout_rejects_missing_ds_store(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fake_dmg = root / "Stillmic.dmg"
            fake_dmg.write_bytes(b"dmg")

            def populate_mount(*args, **kwargs):
                if args[0] == "/usr/bin/hdiutil" and args[1] == "attach":
                    mount = Path(args[args.index("-mountpoint") + 1])
                    (mount / "Stillmic.app").mkdir()
                    (mount / "Applications").symlink_to("/Applications")
                    return _attach_plist("Apple_APFS")
                return ""

            with patch.object(dmg, "run", side_effect=populate_mount), patch.object(
                dmg.subprocess, "run"
            ) as detach:
                detach.return_value.returncode = 0
                with self.assertRaisesRegex(ValueError, "DS_Store"):
                    dmg.verify_dmg_layout(fake_dmg)

    def test_verify_dmg_layout_rejects_non_apfs_image(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            fake_dmg = root / "Stillmic.dmg"
            fake_dmg.write_bytes(b"dmg")

            def populate_mount(*args, **kwargs):
                if args[0] == "/usr/bin/hdiutil" and args[1] == "attach":
                    return _attach_plist("Apple_HFS")
                return ""

            with patch.object(dmg, "run", side_effect=populate_mount), patch.object(
                dmg.subprocess, "run"
            ) as detach:
                detach.return_value.returncode = 0
                with self.assertRaisesRegex(ValueError, "APFS"):
                    dmg.verify_dmg_layout(fake_dmg)


if __name__ == "__main__":
    unittest.main()
