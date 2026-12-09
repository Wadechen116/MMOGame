#!/usr/bin/env python3
"""Publication and failure-path tests; real TLS-tool integration runs separately."""

import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

SPEC = importlib.util.spec_from_file_location("rehearsal_certs", Path(__file__).resolve().parents[1] / "tools/generate_rehearsal_certs.py")
certs = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(certs)


class Commands:
    def __init__(self, fail=False, wrong_san=False, wrong_key=False):
        self.fail, self.wrong_san, self.wrong_key = fail, wrong_san, wrong_key
        self.calls = []

    def __call__(self, args, *, data=None):
        self.calls.append(args)
        if args[0] == "fixture":
            stage = Path(args[1])
            for name in ["ca.crt"] + [f"node{n}.{s}" for n in range(1, 5) for s in ("crt", "key")]:
                (stage / name).write_text("PUBLIC" if name.endswith("crt") else "PRIVATE")
            if self.fail:
                raise certs.SetupError("fixture failed")
            return b"fixture public success"
        for option in ("-keyout", "-out"):
            if option in args:
                Path(args[args.index(option) + 1]).write_text("GENERATED")
        if "-ext" in args:
            name = Path(args[args.index("-in") + 1]).stem
            dns = name + ".mmo.internal" if name.startswith("node") else (
                "pg.rehearsal.test" if name == "pg" else "gateway.rehearsal.test")
            if self.wrong_san:
                dns = "wrong.example.test"
            return ("X509v3 Subject Alternative Name:\n DNS:" + dns + "\n").encode()
        if "-pubkey" in args:
            return b"PUBLIC PEM"
        if "pkey" in args:
            return b"WRONG" if self.wrong_key and "-pubout" in args else b"PUBLIC DER"
        return b""


class RehearsalCertTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="mmogame_cert_tests_")
        self.root = Path(self.temporary.name)
        self.out = self.root / "tls"

    def tearDown(self):
        self.temporary.cleanup()

    def generate(self, commands=None, **kwargs):
        with patch.object(certs, "_executable", side_effect=lambda x: x), patch.object(certs, "_run", side_effect=commands or Commands()):
            return certs.generate("fixture", "openssl", self.out, **kwargs)

    def assert_no_stage(self):
        self.assertFalse(list(self.root.glob(".mmogame-cert-stage-*")))

    def test_new_destination_publishes_only_ready_tree(self):
        commands = Commands()
        result = self.generate(commands)
        self.assertTrue(result["testOnly"])
        self.assertEqual(result["frontend"]["san"], "gateway.rehearsal.test")
        self.assertEqual(set(result["serviceNodes"]), {"1", "2", "3", "4"})
        self.assertEqual(result["pg"]["san"], "pg.rehearsal.test")
        self.assertEqual(len(result["publicCertificateSha256"]), 9)
        self.assertFalse(any(name.endswith("key") for name in result["publicCertificateSha256"]))
        self.assertEqual(json.loads((self.out / "manifest.json").read_text()), result)
        self.assertFalse((self.out / "frontend-ca.key").exists())
        self.assertFalse((self.out / "frontend.csr").exists())
        self.assertFalse((self.out / "pg-ca.key").exists())
        self.assertFalse((self.out / "pg.csr").exists())
        self.assertFalse(list(self.out.glob("*.cnf")))
        self.assert_no_stage()
        verify = [c for c in commands.calls if "verify" in c]
        self.assertEqual(len(verify), 10)
        self.assertTrue(all("-verify_hostname" in c for c in verify))

    def test_existing_empty_destination(self):
        self.out.mkdir()
        self.generate()
        self.assertTrue((self.out / "manifest.json").is_file())

    def test_existing_contents_never_overwritten(self):
        self.out.mkdir()
        protected = self.out / "keep"
        protected.write_text("unchanged")
        with self.assertRaises(certs.SetupError):
            self.generate()
        self.assertEqual(protected.read_text(), "unchanged")
        self.assert_no_stage()

    def test_destination_file_rejected(self):
        self.out.write_text("unchanged")
        with self.assertRaises(certs.SetupError):
            self.generate()
        self.assertEqual(self.out.read_text(), "unchanged")

    def test_missing_parent_rejected(self):
        self.out = self.root / "missing" / "tls"
        with self.assertRaises(certs.SetupError):
            self.generate()
        self.assertFalse(self.out.parent.exists())

    def test_symlink_destination_or_parent_rejected(self):
        real = self.root / "real"
        real.mkdir()
        try:
            self.out.symlink_to(real, target_is_directory=True)
        except (OSError, NotImplementedError):
            self.skipTest("symlink creation unavailable")
        with self.assertRaises(certs.SetupError):
            self.generate()
        self.out = self.out / "child"
        with self.assertRaises(certs.SetupError):
            self.generate()
        self.assertFalse((real / "child").exists())

    def test_fixture_failure_cleans_only_staging(self):
        self.out.mkdir()
        with self.assertRaises(certs.SetupError):
            self.generate(Commands(fail=True))
        self.assertTrue(self.out.is_dir())
        self.assertFalse(list(self.out.iterdir()))
        self.assert_no_stage()

    def test_wrong_san_not_published(self):
        with self.assertRaises(certs.SetupError):
            self.generate(Commands(wrong_san=True))
        self.assertFalse(self.out.exists())
        self.assert_no_stage()

    def test_wrong_private_key_not_published(self):
        with self.assertRaises(certs.SetupError):
            self.generate(Commands(wrong_key=True))
        self.assertFalse(self.out.exists())
        self.assert_no_stage()

    def test_config_injection_and_wildcards_rejected(self):
        for name in ("*.test", "one", "bad\nDNS:evil.test", "a..test", "-bad.test", "bad_.test", "a." + "b" * 64):
            with self.subTest(name=name), self.assertRaises(certs.SetupError):
                self.generate(frontend_name=name)
        self.assert_no_stage()

    def test_pg_name_injection_rejected(self):
        for name in ("*.test", "bad\nDNS:evil.test", "a..test", "-bad.test"):
            with self.subTest(name=name), self.assertRaises(certs.SetupError):
                self.generate(pg_name=name)
        self.assert_no_stage()

    def test_command_failure_is_sanitized(self):
        import subprocess
        result = subprocess.CompletedProcess([], 1, stdout=b"PRIVATE", stderr=b"SECRET")
        with patch.object(certs.subprocess, "run", return_value=result):
            with self.assertRaises(certs.SetupError) as raised:
                certs._run(["tool", "private-command"])
        self.assertNotIn("SECRET", str(raised.exception))
        self.assertNotIn("private-command", str(raised.exception))


if __name__ == "__main__":
    unittest.main()
