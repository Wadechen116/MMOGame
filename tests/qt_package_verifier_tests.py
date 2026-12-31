#!/usr/bin/env python3
"""Integrity and malformed-input controls for the offline Qt package verifier."""

import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import stat
import tempfile
import unittest
import warnings
import zipfile

SPEC = importlib.util.spec_from_file_location(
    "verify_qt_package", Path(__file__).resolve().parents[1] / "tools/verify_qt_package.py")
verifier = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(verifier)


class PackageTests(unittest.TestCase):
    def setUp(self):
        scratch = (Path(__file__).resolve().parents[1] / ".work" / "tmp" /
                   ("windows" if os.name == "nt" else "linux") / "python-tests")
        scratch.mkdir(parents=True, exist_ok=True)
        self.temp = tempfile.TemporaryDirectory(prefix="mmo-qt-package-verifier-", dir=scratch)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.package = self.root / "package"
        self.package.mkdir()
        for name in ("MMOGameQtClient.exe", "Qt6Core.dll", "Qt6Gui.dll", "Qt6Network.dll",
                     "Qt6Widgets.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll",
                     "plugins/platforms/qwindows.dll", "plugins/platforms/qoffscreen.dll",
                     "plugins/tls/qschannelbackend.dll", "README.txt"):
            self.write(name, ("fixture:" + name).encode())
        self.write("qt.conf", b"[Paths]\nPrefix=.\nPlugins=plugins\n")
        self.write("release.json", b'{"releaseProtocolVersion":1,"clientBuild":1}')
        self.write("操作說明.txt", "操作說明：保留整個資料夾。".encode("utf-8-sig"))
        self.write("啟動遊戲.cmd", b'"%~dp0MMOGameQtClient.exe" --language zh-TW %*\r\n')
        self.write("Start-English.cmd", b'"%~dp0MMOGameQtClient.exe" --language en %*\r\n')
        self.remanifest()

    def write(self, name, content):
        path = self.package / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)

    def remanifest(self):
        manifest = {p.relative_to(self.package).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                    for p in self.package.rglob("*") if p.is_file() and p.name != "manifest.json"}
        self.write("manifest.json", json.dumps(manifest).encode())

    def archive(self, extras=(), prefix="TestClient/"):
        archive = self.root / "package.zip"
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
                for p in self.package.rglob("*"):
                    if p.is_file():
                        z.write(p, prefix + p.relative_to(self.package).as_posix())
                for name, content in extras:
                    z.writestr(name, content)
        return archive

    def reject(self, path):
        with self.assertRaises(verifier.VerificationError):
            verifier.verify(path)

    def test_valid_directory_and_wrapped_or_flat_archive(self):
        self.assertEqual(verifier.verify(self.package)["status"], "passed")
        self.assertEqual(verifier.verify(self.archive())["status"], "passed")
        self.assertEqual(verifier.verify(self.archive(prefix=""))["status"], "passed")

    def test_tampered_runtime(self):
        self.write("Qt6Core.dll", b"truncated")
        self.reject(self.package)
        self.reject(self.archive())

    def test_missing_file(self):
        (self.package / "plugins/platforms/qwindows.dll").unlink()
        self.reject(self.package)

    def test_missing_required_file_even_with_fresh_manifest(self):
        (self.package / "啟動遊戲.cmd").unlink()
        self.remanifest()
        self.reject(self.package)

    def test_extra_unlisted_file(self):
        self.write("unexpected.dll", b"extra")
        self.reject(self.package)

    def test_empty_required_runtime_even_with_fresh_manifest(self):
        self.write("MMOGameQtClient.exe", b"")
        self.remanifest()
        self.reject(self.package)

    def test_directory_case_collision(self):
        upper = self.package / "Plugins"
        upper.mkdir(exist_ok=True)
        if upper.samefile(self.package / "plugins"):
            self.skipTest("host filesystem folds directory case")
        self.reject(self.package)

    def test_manifest_unsafe_paths(self):
        original = json.loads((self.package / "manifest.json").read_text())
        for name in ("../outside", "/absolute", "C:/outside", "plugins\\evil.dll", "aux.txt", "name."):
            with self.subTest(name=name):
                self.write("manifest.json", json.dumps({**original, name: "0" * 64}).encode())
                self.reject(self.package)

    def test_duplicate_manifest_key(self):
        self.write("manifest.json", b'{"Qt6Core.dll":"a","Qt6Core.dll":"b"}')
        self.reject(self.package)

    def test_archive_traversal_and_outside_root(self):
        for name in ("TestClient/../escape", "/absolute", "TestClient/plugins\\evil", "other.txt"):
            with self.subTest(name=name):
                self.reject(self.archive(((name, b"x"),)))

    def test_archive_duplicate_and_case_collision(self):
        for name in ("TestClient/Qt6Core.dll", "TestClient/qt6core.dll"):
            with self.subTest(name=name):
                self.reject(self.archive(((name, b"x"),)))

    def test_directory_symlink_and_symlink_root(self):
        target = self.root / "outside"
        target.write_bytes(b"not part of package")
        try:
            (self.package / "linked").symlink_to(target)
        except OSError as exc:
            self.skipTest("host cannot create symlinks: " + str(exc))
        self.reject(self.package)
        (self.package / "linked").unlink()
        link = self.root / "package-link"
        link.symlink_to(self.package, target_is_directory=True)
        self.reject(link)

    def test_archive_symlink(self):
        info = zipfile.ZipInfo("TestClient/link")
        info.create_system = 3
        info.external_attr = (stat.S_IFLNK | 0o777) << 16
        self.reject(self.archive(((info, b"/outside"),)))

    def test_release_rejects_bool_zero_and_extra_fields(self):
        for value in ({"releaseProtocolVersion": True, "clientBuild": 1},
                      {"releaseProtocolVersion": 1, "clientBuild": 0},
                      {"releaseProtocolVersion": 1, "clientBuild": 1, "extra": 1}):
            with self.subTest(value=value):
                self.write("release.json", json.dumps(value).encode())
                self.remanifest()
                self.reject(self.package)

    def test_external_qt_plugin_config_rejected_even_when_hashed(self):
        self.write("qt.conf", b"[Paths]\nPrefix=C:/Qt\nPlugins=plugins\n")
        self.remanifest()
        self.reject(self.package)

    def test_wrong_language_launcher_rejected_even_when_hashed(self):
        self.write("Start-English.cmd", b'MMOGameQtClient.exe --language zh-TW\n')
        self.remanifest()
        self.reject(self.package)

    def test_file_and_metadata_limits(self):
        old_limit = verifier.MAX_FILE
        self.addCleanup(setattr, verifier, "MAX_FILE", old_limit)
        verifier.MAX_FILE = 32
        self.reject(self.archive())
        verifier.MAX_FILE = old_limit
        old_metadata = verifier.MAX_METADATA
        self.addCleanup(setattr, verifier, "MAX_METADATA", old_metadata)
        verifier.MAX_METADATA = 32
        self.reject(self.package)

    def test_cli_exit_status_and_json(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(verifier.main([str(self.package)]), 0)
        self.assertEqual(json.loads(output.getvalue())["status"], "passed")
        self.write("Qt6Core.dll", b"changed")
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(verifier.main([str(self.package)]), 1)
        self.assertEqual(json.loads(output.getvalue())["status"], "failed")


if __name__ == "__main__":
    unittest.main()
