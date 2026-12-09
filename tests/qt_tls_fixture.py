#!/usr/bin/env python3
"""Publish fresh, test-only RSA TLS fixtures for the native Qt suites.

Uses local OpenSSL and the shared rehearsal certificate primitives. Never
changes system trust, downloads inputs, or accepts production credentials.
"""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile


_SPEC = importlib.util.spec_from_file_location(
    "_mmogame_rehearsal_certificate_helpers",
    Path(__file__).resolve().parents[1] / "tools" / "generate_rehearsal_certs.py")
_helpers = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(_helpers)
SetupError = _helpers.SetupError


def generate(openssl, output):
    """Return a public manifest after publishing an entirely verified fixture."""
    output = _helpers._destination(output)
    openssl = _helpers._executable(openssl)
    stage = Path(tempfile.mkdtemp(prefix=".mmogame-qt-tls-stage-", dir=output.parent))
    try:
        _helpers._server_certificate(openssl, stage, "node1", "node1.mmo.internal")
        (stage / "node1-ca.crt").rename(stage / "ca.crt")
        config = stage / "untrusted-ca.cnf"
        config.write_text(
            "[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ca\n"
            "[dn]\nCN=MMOGame Qt unrelated TEST CA\n[ca]\n"
            "basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\n",
            encoding="ascii")
        _helpers._run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes",
            "-sha256", "-days", "1", "-config", str(config),
            "-keyout", str(stage / "untrusted-ca.key"),
            "-out", str(stage / "untrusted-ca.crt")])
        _helpers._run([openssl, "verify", "-CAfile", str(stage / "untrusted-ca.crt"),
            str(stage / "untrusted-ca.crt")])
        config.unlink()
        (stage / "untrusted-ca.key").unlink()
        if (stage / "ca.crt").read_bytes() == (stage / "untrusted-ca.crt").read_bytes():
            raise SetupError("test authorities must be distinct")
        expected = {"ca.crt", "node1.crt", "node1.key", "untrusted-ca.crt"}
        if {p.name for p in stage.iterdir()} != expected or any(
                _helpers._linked(p) or not p.is_file() or not p.stat().st_size for p in stage.iterdir()):
            raise SetupError("incomplete Qt TLS fixture")
        if os.name != "nt":
            (stage / "node1.key").chmod(0o600)
        manifest = {"testOnly": True, "hostname": "node1.mmo.internal",
            "validity": "one day; generate before each test run",
            "publicCertificateSha256": {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                for p in sorted(stage.glob("*.crt"))}}
        (stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        _helpers._destination(output)
        if output.exists():
            output.rmdir()
        stage.rename(output)
        return manifest
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openssl", required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        generate(args.openssl, args.output)
    except (SetupError, OSError):
        print("Qt TLS fixture generation failed; no ready fixture was published.", file=sys.stderr)
        return 1
    print("Generated fresh test-only Qt RSA TLS fixtures; no system trust changes.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
