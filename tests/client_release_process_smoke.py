#!/usr/bin/env python3
"""Real server release-gate checks using an owned SQLite DB and dynamic ports."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import socket
import shutil
import sqlite3
import struct
import subprocess
import tempfile
import time

from client_release import MAGIC, RELEASE, BUILD, check_result, hello_body
from server_smoke import Peer, check, listening, packet, stop_owned_process, text32


def authority(path):
    with sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True) as db:
        db.execute("BEGIN")
        names = {r[0] for r in db.execute("SELECT name FROM sqlite_schema WHERE type='table'")}
        rows = {name: sorted(db.execute('SELECT * FROM "' + name + '"').fetchall(), key=repr)
                for name in ("accounts", "characters", "character_leases", "party_auth_presence") if name in names}
        return hashlib.sha256(repr(rows).encode()).hexdigest()


@contextmanager
def server(executable, work, required):
    with socket.socket() as reserve:
        reserve.bind(("127.0.0.1", 0))
        port = reserve.getsockname()[1]
    database = work / ("gate-%d.db" % required)
    with (work / ("server-%d.log" % required)).open("wb") as log:
        child = subprocess.Popen([str(executable), "--port", str(port), "--db", str(database),
                                  "--required-client-build", str(required), "--kdf-iterations", "1000"],
                                 cwd=work, stdout=log, stderr=subprocess.STDOUT,
                                 creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
        try:
            deadline = time.monotonic() + 15
            while not listening("127.0.0.1", port):
                check(child.poll() is None, "server exited before listening")
                check(time.monotonic() < deadline, "server startup timeout")
                time.sleep(.02)
            yield port, database
        finally:
            stop_owned_process(child)


def raw(port):
    return Peer("127.0.0.1", port, 5, release_handshake=False)


def registration():
    return text32("hello_probe") + text32("probe-secret") + b"probe@example.invalid".ljust(64, b"\0")


def receive_hello(client, expected):
    opcode, body = client.receive(time.monotonic() + 5)
    check(opcode == 1048 and len(body) == 9, "missing exact typed HelloResult")
    code, release, build = struct.unpack("<BII", body)
    check((code, release, build) == expected, "wrong Hello classification/release/build")


def run(executable, work, qt_client=None):
    checks = []
    with server(executable, work, BUILD) as (port, database):
        baseline = authority(database)
        client = raw(port)
        try:
            client.send(packet(1, text32("legacy_probe") + text32("probe-secret")))
            opcode, body = client.receive(time.monotonic() + 5)
            check(opcode == 1026 and len(body) == 132 and struct.unpack_from("<I", body)[0] == 426,
                  "legacy Login-first must receive bounded426")
            client.expect_closed(forbidden=(1001, 1002))
        finally:
            client.close()
        check(authority(database) == baseline, "legacy rejection changed authority tables")
        checks.append("legacy-no-Hello-refused-without-authority-writes")
        for label, magic, release, build, code in [
                ("magic", 0, RELEASE, BUILD, 2), ("zero-release", MAGIC, 0, BUILD, 2),
                ("zero-build", MAGIC, RELEASE, 0, 2), ("release", MAGIC, RELEASE + 1, BUILD, 1),
                ("build", MAGIC, RELEASE, BUILD + 1, 1)]:
            client = raw(port)
            try:
                client.send(packet(44, struct.pack("<III", magic, release, build)) + packet(2, registration()))
                receive_hello(client, (code, RELEASE, BUILD))
                client.expect_closed(forbidden=(1001, 1002, 1003))
            finally:
                client.close()
            check(authority(database) == baseline, label + " rejection changed authority tables")
            checks.append(label + "-pipelined-register-refused-without-writes")
        client = raw(port)
        try:
            client.send(packet(44, hello_body()))
            receive_hello(client, (0, RELEASE, BUILD))
            client.send(packet(44, hello_body()) + packet(2, registration()))
            opcode, body = client.receive(time.monotonic() + 5)
            check(opcode == 1026 and struct.unpack_from("<I", body)[0] == 400, "duplicate Hello refusal")
            client.expect_closed(forbidden=(1001, 1002))
        finally:
            client.close()
        check(authority(database) == baseline, "duplicate Hello changed authority tables")
        checks.append("duplicate-Hello-pipelined-register-refused")
        client = Peer("127.0.0.1", port, 5)
        try:
            client.send(packet(2, registration()))
            opcode, body = client.receive(time.monotonic() + 5)
            check(opcode == 1002 and len(body) == 69 and body[0] == 1, "matching Hello did not unlock Register")
        finally:
            client.close()
        check(authority(database) != baseline, "positive registration did not persist")
        checks.append("exact-Hello-unlocks-real-Register")
    with server(executable, work, BUILD + 1) as (port, database):
        baseline = authority(database)
        try:
            Peer("127.0.0.1", port, 5)
        except AssertionError:
            pass
        else:
            raise AssertionError("current probe accepted a different required latest build")
        check(authority(database) == baseline, "latest build refusal wrote account/lease/presence")
        checks.append("configured-latest-build-mismatch-refused")
        if qt_client is not None:
            env = os.environ.copy()
            env["MMO_RELEASE_PROBE_PASSWORD"] = os.urandom(12).hex()
            env["QT_QPA_PLATFORM"] = "offscreen"
            response = subprocess.run([str(qt_client), "--smoke", "--register", "--host", "127.0.0.1",
                                       "--port", str(port), "--account", "qt_release_probe", "--character", "GateHero",
                                       "--password-env", "MMO_RELEASE_PROBE_PASSWORD", "--timeout-ms", "5000"],
                                      capture_output=True, text=True, env=env, cwd=work, timeout=10)
            reports = [json.loads(line) for line in response.stdout.splitlines() if line.startswith('{"')]
            check(response.returncode == 1 and reports and reports[-1].get("ok") is False,
                  "Qt must report update refusal for another required build")
            check(authority(database) == baseline, "Qt update refusal sent credentials/changed authority")
            checks.append("real-Qt-build-mismatch-refused-without-authority-writes")
    invalid_db = work / "invalid-build.db"
    result = subprocess.run([str(executable), "--required-client-build", "0", "--db", str(invalid_db)],
                            capture_output=True, timeout=10, cwd=work)
    check(result.returncode == 2 and not invalid_db.exists(), "requiredBuild0 must fail before DB open")
    checks.append("zero-required-build-startup-refused")
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--qt-client", type=Path)
    args = parser.parse_args()
    executable = args.server.resolve(strict=True)
    record = {"serverSha256": hashlib.sha256(executable.read_bytes()).hexdigest(), "status": "FAIL"}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix="mmogame-client-release-process-", dir=args.report.parent.resolve()))
    try:
        record["checks"] = run(executable, scratch, args.qt_client.resolve(strict=True) if args.qt_client else None)
        shutil.rmtree(scratch)
        record.update(status="PASS", scratchRemoved=not scratch.exists())
    except Exception as error:
        record.update(error=str(error), retainedFailureScratch=str(scratch))
    args.report.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"status": record["status"], "checks": len(record.get("checks", [])), "error": record.get("error")}))
    return 0 if record["status"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
