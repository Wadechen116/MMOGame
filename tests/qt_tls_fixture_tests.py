#!/usr/bin/env python3
"""Publication guards and a local OpenSSL integration test for Qt fixtures."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch


_SPEC = importlib.util.spec_from_file_location("qt_tls_fixture", Path(__file__).with_name("qt_tls_fixture.py"))
fixture = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(fixture)


class FixtureTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="mmogame_qt_fixture_tests_")
        self.root = Path(self.temporary.name)
        self.output = self.root / "tls"

    def tearDown(self):
        self.temporary.cleanup()

    def leaf(self, openssl, stage, prefix, hostname):
        self.assertEqual((prefix, hostname), ("node1", "node1.mmo.internal"))
        for name, value in (("node1-ca.crt", "CA"), ("node1.crt", "CERT"), ("node1.key", "PRIVATE")):
            (stage / name).write_text(value)

    @staticmethod
    def command(arguments, **kwargs):
        for flag in ("-out", "-keyout"):
            if flag in arguments:
                Path(arguments[arguments.index(flag) + 1]).write_text("UNRELATED")
        return b""

    def generate(self, leaf=None, command=None):
        with patch.object(fixture._helpers, "_executable", return_value="openssl"), \
                patch.object(fixture._helpers, "_server_certificate", side_effect=leaf or self.leaf), \
                patch.object(fixture._helpers, "_run", side_effect=command or self.command):
            return fixture.generate("openssl", self.output)

    def assert_no_stage(self):
        self.assertEqual(list(self.root.glob(".mmogame-qt-tls-stage-*")), [])

    def test_publish_verified_set_and_public_manifest(self):
        manifest = self.generate()
        self.assertTrue(manifest["testOnly"])
        self.assertEqual(manifest["hostname"], "node1.mmo.internal")
        self.assertEqual(set(p.name for p in self.output.iterdir()),
                         {"ca.crt", "node1.crt", "node1.key", "untrusted-ca.crt", "manifest.json"})
        self.assertEqual(set(manifest["publicCertificateSha256"]), {"ca.crt", "node1.crt", "untrusted-ca.crt"})
        self.assertEqual(json.loads((self.output / "manifest.json").read_text()), manifest)
        self.assertNotIn("PRIVATE", json.dumps(manifest))
        if os.name != "nt":
            self.assertEqual((self.output / "node1.key").stat().st_mode & 0o777, 0o600)
        self.assert_no_stage()

    def test_existing_empty_output(self):
        self.output.mkdir()
        self.generate()
        self.assertTrue((self.output / "node1.key").is_file())

    def test_nonempty_output_is_never_overwritten(self):
        self.output.mkdir()
        sentinel = self.output / "keep"
        sentinel.write_text("unchanged")
        with self.assertRaises(fixture.SetupError):
            self.generate()
        self.assertEqual(sentinel.read_text(), "unchanged")
        self.assert_no_stage()

    def test_file_and_missing_parent_rejected(self):
        self.output.write_text("unchanged")
        with self.assertRaises(fixture.SetupError):
            self.generate()
        self.assertEqual(self.output.read_text(), "unchanged")
        self.output = self.root / "missing" / "tls"
        with self.assertRaises(fixture.SetupError):
            self.generate()
        self.assertFalse(self.output.parent.exists())
        self.assert_no_stage()

    def test_symbolic_link_or_linked_parent_rejected(self):
        real = self.root / "real"
        real.mkdir()
        try:
            self.output.symlink_to(real, target_is_directory=True)
        except (OSError, NotImplementedError):
            self.skipTest("symbolic link creation unavailable")
        with self.assertRaises(fixture.SetupError):
            self.generate()
        self.output = self.output / "child"
        with self.assertRaises(fixture.SetupError):
            self.generate()
        self.assertFalse((real / "child").exists())

    def test_generation_failure_cleans_owned_staging(self):
        self.output.mkdir()
        def broken(*args):
            self.leaf(*args)
            raise fixture.SetupError("local failure")
        with self.assertRaises(fixture.SetupError):
            self.generate(leaf=broken)
        self.assertTrue(self.output.is_dir())
        self.assertEqual(list(self.output.iterdir()), [])
        self.assert_no_stage()

    def test_unrelated_authority_must_be_distinct(self):
        def duplicate(arguments, **kwargs):
            self.command(arguments, **kwargs)
            if "-out" in arguments:
                Path(arguments[arguments.index("-out") + 1]).write_text("CA")
            return b""
        with self.assertRaises(fixture.SetupError):
            self.generate(command=duplicate)
        self.assertFalse(self.output.exists())
        self.assert_no_stage()

    def test_cli_failure_sanitizes_subprocess_details(self):
        captured = io.StringIO()
        with patch.object(fixture, "generate", side_effect=fixture.SetupError("PRIVATE KEY /private/path")), \
                contextlib.redirect_stderr(captured):
            status = fixture.main(["--openssl", "local", "--output", str(self.output)])
        self.assertEqual(status, 1)
        self.assertNotIn("PRIVATE", captured.getvalue())
        self.assertNotIn("/private/path", captured.getvalue())

    @unittest.skipUnless(shutil.which("openssl"), "local OpenSSL unavailable")
    def test_real_openssl_chain_hostname_key_and_wrong_ca(self):
        openssl = shutil.which("openssl")
        fixture.generate(openssl, self.output)
        def run(*arguments):
            return subprocess.run([openssl, *map(str, arguments)], capture_output=True, timeout=15)
        good = run("verify", "-CAfile", self.output / "ca.crt", "-purpose", "sslserver",
                   "-verify_hostname", "node1.mmo.internal", self.output / "node1.crt")
        self.assertEqual(good.returncode, 0)
        wrong_name = run("verify", "-CAfile", self.output / "ca.crt", "-verify_hostname",
                         "node2.mmo.internal", self.output / "node1.crt")
        self.assertNotEqual(wrong_name.returncode, 0)
        wrong_ca = run("verify", "-CAfile", self.output / "untrusted-ca.crt", self.output / "node1.crt")
        self.assertNotEqual(wrong_ca.returncode, 0)
        public_key = run("x509", "-in", self.output / "node1.crt", "-pubkey", "-noout")
        public_details = subprocess.run([openssl, "pkey", "-pubin", "-text", "-noout"],
                                        input=public_key.stdout, capture_output=True, timeout=15)
        self.assertEqual(public_details.returncode, 0)
        self.assertIn(b"2048 bit", public_details.stdout)
        self.assertFalse(list(self.output.glob("*ca.key")))
        self.assertFalse(list(self.output.glob("*.cnf")))
        self.assert_no_stage()


if __name__ == "__main__":
    unittest.main()
