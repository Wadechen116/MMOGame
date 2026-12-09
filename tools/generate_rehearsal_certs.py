#!/usr/bin/env python3
"""Generate fresh test-only MMOGame service, frontend and PG TLS credentials.

No production inputs, downloads, trust-store changes, or service startup.
Requires the existing gateway_fixture_export and a local OpenSSL executable.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile


class SetupError(Exception):
    pass


def _linked(path):
    try:
        info = path.lstat()
    except FileNotFoundError:
        return False
    return stat.S_ISLNK(info.st_mode) or bool(
        getattr(info, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400))


def _destination(output):
    output = Path(os.path.abspath(output))
    if any(_linked(p) for p in (output, *output.parents)):
        raise SetupError("output path must not contain symbolic links or reparse points")
    if not output.parent.is_dir():
        raise SetupError("output parent directory must already exist")
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        raise SetupError("output must be new or an existing empty directory")
    return output


def _executable(value):
    found = shutil.which(str(value))
    if not found:
        raise SetupError("required local executable is unavailable")
    return str(Path(found).resolve())


def _run(arguments, *, data=None):
    try:
        result = subprocess.run(arguments, input=data, capture_output=True, timeout=30, check=False)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SetupError("local certificate command could not complete") from error
    if result.returncode:
        # A subprocess may emit private configuration: deliberately withhold it.
        raise SetupError("local certificate command failed")
    return result.stdout


def _check_pair(openssl, directory, certificate, key, ca, hostname, *, client=False):
    purpose = "sslclient" if client else "sslserver"
    _run([openssl, "verify", "-CAfile", str(directory / ca), "-purpose", purpose,
          "-verify_hostname", hostname,
          str(directory / certificate)])
    names = _run([openssl, "x509", "-in", str(directory / certificate), "-noout", "-ext", "subjectAltName"])
    # Require the exact DNS SAN, not a successful CN fallback or wildcard.
    listed = " ".join(names.decode("ascii").splitlines()[1:]).strip()
    if listed != "DNS:" + hostname:
        raise SetupError("certificate has an unexpected subject alternative name")
    public = _run([openssl, "x509", "-in", str(directory / certificate), "-pubkey", "-noout"])
    expected = _run([openssl, "pkey", "-pubin", "-outform", "DER"], data=public)
    actual = _run([openssl, "pkey", "-in", str(directory / key), "-pubout", "-outform", "DER"])
    if actual != expected:
        raise SetupError("certificate and private key do not match")


def _dns_name(value):
    value = value.lower()
    label = r"[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?"
    if len(value) > 253 or not re.fullmatch(label + r"(?:\." + label + r")+", value):
        raise SetupError("server name must be an ordinary DNS name")
    return value


def _server_certificate(openssl, stage, prefix, hostname):
    ca_config = stage / f"{prefix}-ca.cnf"
    ca_config.write_text("[req]\nprompt=no\ndistinguished_name=dn\nx509_extensions=ca\n"
        f"[dn]\nCN=MMOGame rehearsal {prefix} TEST CA\n[ca]\n"
        "basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\n", encoding="ascii")
    leaf_config = stage / f"{prefix}.cnf"
    leaf_config.write_text("[req]\nprompt=no\ndistinguished_name=dn\nreq_extensions=leaf\n"
        f"[dn]\nCN={hostname}\n[leaf]\nbasicConstraints=critical,CA:FALSE\n"
        "keyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n"
        f"subjectAltName=DNS:{hostname}\n", encoding="ascii")
    _run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256", "-days", "1",
          "-config", str(ca_config), "-keyout", str(stage / f"{prefix}-ca.key"),
          "-out", str(stage / f"{prefix}-ca.crt")])
    _run([openssl, "req", "-new", "-newkey", "rsa:2048", "-nodes", "-sha256",
          "-config", str(leaf_config), "-keyout", str(stage / f"{prefix}.key"),
          "-out", str(stage / f"{prefix}.csr")])
    _run([openssl, "x509", "-req", "-sha256", "-days", "1", "-set_serial", "1",
          "-in", str(stage / f"{prefix}.csr"), "-CA", str(stage / f"{prefix}-ca.crt"),
          "-CAkey", str(stage / f"{prefix}-ca.key"), "-extfile", str(leaf_config),
          "-extensions", "leaf", "-out", str(stage / f"{prefix}.crt")])
    _check_pair(openssl, stage, f"{prefix}.crt", f"{prefix}.key", f"{prefix}-ca.crt", hostname)
    for name in (f"{prefix}-ca.key", f"{prefix}.csr", f"{prefix}-ca.cnf", f"{prefix}.cnf"):
        (stage / name).unlink()


def generate(fixture_exporter, openssl, output, frontend_name="gateway.rehearsal.test", pg_name="pg.rehearsal.test"):
    frontend_name, pg_name = _dns_name(frontend_name), _dns_name(pg_name)
    output = _destination(output)
    fixture_exporter, openssl = _executable(fixture_exporter), _executable(openssl)
    stage = Path(tempfile.mkdtemp(prefix=".mmogame-cert-stage-", dir=output.parent))
    try:
        _run([fixture_exporter, str(stage)])
        expected = {"ca.crt"} | {f"node{n}.{suffix}" for n in range(1, 5) for suffix in ("crt", "key")}
        if {p.name for p in stage.iterdir()} != expected or any(_linked(p) for p in stage.iterdir()):
            raise SetupError("fixture exporter produced an unexpected file set")
        for name in expected:
            if not (stage / name).is_file() or not (stage / name).stat().st_size:
                raise SetupError("fixture exporter produced an incomplete file set")
        for n in range(1, 5):
            for client in (False, True):
                _check_pair(openssl, stage, f"node{n}.crt", f"node{n}.key", "ca.crt",
                            f"node{n}.mmo.internal", client=client)
        # Each server-facing trust domain has its own fresh CA and signing key.
        _server_certificate(openssl, stage, "frontend", frontend_name)
        _server_certificate(openssl, stage, "pg", pg_name)
        if os.name != "nt":
            for key in stage.glob("*.key"):
                key.chmod(0o600)
        manifest = {"testOnly": True, "validity": "one day; regenerate before rehearsal",
            "serviceNodes": {str(n): {"san": f"node{n}.mmo.internal", "certificate": f"node{n}.crt",
                "privateKey": f"node{n}.key"} for n in range(1, 5)},
            "frontend": {"san": frontend_name, "certificate": "frontend.crt",
                "privateKey": "frontend.key", "ca": "frontend-ca.crt"},
            "pg": {"san": pg_name, "certificate": "pg.crt", "privateKey": "pg.key", "ca": "pg-ca.crt"},
            "publicCertificateSha256": {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                for p in sorted(stage.glob("*.crt"))}}
        (stage / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        # Recheck immediately before publication; never merge into an old tree.
        _destination(output)
        if output.exists():
            output.rmdir()
        stage.rename(output)
        return manifest
    finally:
        if stage.exists():
            shutil.rmtree(stage)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture-exporter", required=True)
    parser.add_argument("--openssl", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--frontend-name", default="gateway.rehearsal.test")
    parser.add_argument("--pg-name", default="pg.rehearsal.test")
    args = parser.parse_args(argv)
    try:
        generate(args.fixture_exporter, args.openssl, args.output, args.frontend_name, args.pg_name)
    except (SetupError, OSError):
        print("Test certificate generation failed; no ready credential tree was published.", file=sys.stderr)
        return 1
    print("Generated fresh test-only service, frontend and PG certificates; no system trust changes.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
