#!/usr/bin/env python3
"""Verify persistent accounts and characters over real TCP (stdlib only).

Attach: python tests/persistence_smoke.py --host 127.0.0.1 --port 9000
Spawn:  python tests/persistence_smoke.py --spawn path/to/MMOGameServer.exe
The spawned executable must accept --db PATH and --port NUMBER. Its database and
logs are isolated in a temporary directory. Only this script's child is stopped.
"""

import argparse
import contextlib
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from pg_smoke_support import (
    PostgresFixture, PostgresNotConfigured, add_postgres_arguments, sql_literal,
)

from server_smoke import (
    Peer, LOGIN, REGISTER, CREATE, MOVE, LOGOUT, LOGIN_RESULT_TYPE,
    REGISTER_RESULT, LOGIN_RESULT, CREATED, ENTER, LEAVE, MOVED,
    PLAYER_ENTER, PLAYER_MOVE, HEARTBEAT, HEARTBEAT_ACK, packet, text32,
    player_packet, check, listening, stop_owned_process,
)


@contextlib.contextmanager
def peer(host, port, timeout):
    client = Peer(host, port, timeout)
    try:
        yield client
    finally:
        client.close()


def credentials(client, opcode, name, password):
    body = text32(name) + text32(password)
    if opcode == REGISTER:
        body += b"persistence-smoke@example.invalid".ljust(64, b"\0")
    client.send(packet(opcode, body))
    result = client.wait(REGISTER_RESULT if opcode == REGISTER else LOGIN_RESULT_TYPE)
    check(len(result) == LOGIN_RESULT.size, "invalid credential response length")
    success, account, message = LOGIN_RESULT.unpack(result)
    return success, account, message.split(b"\0", 1)[0]


def login(client, name, password):
    success, account, _ = credentials(client, LOGIN, name, password)
    check(success == 1 and account != 0, "registered account login failed")
    # Legacy wire accountId remains the session ID; persistent IDs stay internal.
    return account


def create(client, name, character_class):
    client.send(packet(CREATE, text32(name) + bytes((character_class,))))
    result = client.wait(CREATED)
    check(len(result) == 4, "invalid character selection result length")
    identifier = struct.unpack("<I", result)[0]
    check(identifier != 0, "server returned zero player/session ID")
    return identifier


def logout(client):
    client.send(packet(LOGOUT))
    client.expect_closed()


def account_checks(host, port, timeout, names):
    with peer(host, port, timeout) as client:
        unknown = credentials(client, LOGIN, names["account"], names["password"])
        check(unknown[0] == 0, "unknown account was accepted; login is still a stub")
        registered = credentials(client, REGISTER, names["account"], names["password"])
        check(registered[0] == 1, "new account registration failed")
        duplicate = credentials(client, REGISTER, names["account"].upper(), names["password"])
        check(duplicate[0] == 0, "case-insensitive duplicate account registration succeeded")
        wrong = credentials(client, LOGIN, names["account"], "wrong-password")
        check(wrong[0] == 0, "wrong password was accepted")
        check(wrong[2] == unknown[2], "unknown user and wrong password disclose different errors")
        login(client, names["account"], names["password"])
        with peer(host, port, timeout) as duplicate_session:
            duplicate_login = credentials(duplicate_session, LOGIN, names["account"], names["password"])
            check(duplicate_login[0] == 0, "same account was accepted into two simultaneous sessions")
        logout(client)
    print("PASS account contract: unknown/wrong password/duplicate registration/concurrent login denied", flush=True)

    with peer(host, port, timeout) as client:
        login(client, names["account"], names["password"])
        logout(client)
    with peer(host, port, timeout) as client:
        registered = credentials(client, REGISTER, names["observer"], names["password"])
        check(registered[0] == 1, "observer account registration failed")
    print("PASS registered accounts remain usable across distinct TCP connections", flush=True)


def decode_enter(values):
    return (values[1].split(b"\0", 1)[0], values[2], values[4], values[5])


def check_character(actual, expected):
    check(actual[0] == expected[0], "restored character name differs")
    check(actual[1] == expected[1], "restored character class differs")
    check(math.isfinite(actual[2]) and math.isfinite(actual[3]), "restored coordinates are nonfinite")
    check(math.hypot(actual[2] - expected[2], actual[3] - expected[3]) < 0.005,
          "saved character position was reset or lost")


def reject_foreign_character(client, name):
    client.send(packet(CREATE, text32(name) + b"\0"))
    deadline = time.monotonic() + client.timeout
    while True:
        opcode, body = client.receive(deadline)
        check(opcode != CREATED, "another account selected an existing character name")
        if opcode == 1026:  # S2C_Error, unchanged legacy protocol.
            check(len(body) == 132, "foreign-character rejection has invalid error size")
            break
    # A barrier proves that any already queued CREATED is detected, without
    # treating an arbitrary sleep or lack of traffic as successful rejection.
    client.send(packet(HEARTBEAT, b"\1"))
    deadline = time.monotonic() + client.timeout
    while True:
        opcode, body = client.receive(deadline)
        check(opcode != CREATED, "foreign-character rejection still emitted a delayed CREATED")
        if opcode == HEARTBEAT_ACK:
            check(body == b"\1", "unexpected heartbeat after rejected character selection")
            break


def character_roundtrip(host, port, timeout, names):
    with peer(host, port, timeout) as observer, peer(host, port, timeout) as first:
        login(first, names["account"], names["password"])
        first_id = create(first, names["character"], 2)
        # Selection always begins with an authoritative self position. Consume
        # it before sending a real move so that it cannot satisfy that response.
        first_snapshot = player_packet(first, MOVED, first_id, PLAYER_MOVE)
        login(observer, names["observer"], names["password"])
        reject_foreign_character(observer, names["character"])
        create(observer, names["observer_char"], 0)
        initial = decode_enter(player_packet(observer, ENTER, first_id, PLAYER_ENTER))
        check(initial[0] == names["character"].encode("ascii") and initial[1] == 2,
              "new character identity does not match requested creation")
        check(math.hypot(first_snapshot[1] - initial[2], first_snapshot[2] - initial[3]) < 0.005,
              "initial self snapshot differs from observer world entry")
        print("PASS cross-account character selection rejects with error and no CREATED", flush=True)
        time.sleep(0.1)
        first.send(packet(MOVE, struct.pack("<ffB", initial[2] + 0.05, initial[3], 3)))
        moved = player_packet(first, MOVED, first_id, PLAYER_MOVE)
        expected = (initial[0], initial[1], moved[1], moved[2])
        check(math.hypot(moved[1] - initial[2], moved[2] - initial[3]) > 0.01,
              "test character did not move; cannot prove saved position restoration")
        logout(first)
        observer.wait(LEAVE, lambda body: len(body) == 4 and struct.unpack("<I", body)[0] == first_id)

        with peer(host, port, timeout) as second:
            login(second, names["account"], names["password"])
            # The legacy client still sends CreateCharacter to select its saved
            # character; server must load that record rather than create a copy.
            second_id = create(second, names["character"], 0)
            restored_self = player_packet(second, MOVED, second_id, PLAYER_MOVE)
            check(math.hypot(restored_self[1] - expected[2], restored_self[2] - expected[3]) < 0.005,
                  "relogin self snapshot did not restore saved position")
            check(second_id != first_id, "reconnect reused a live-process session ID")
            restored = decode_enter(player_packet(observer, ENTER, second_id, PLAYER_ENTER))
            check_character(restored, expected)
            logout(second)
        logout(observer)
    print("PASS logout/relogin restores identity, saved class despite changed dropdown, and position", flush=True)
    return expected


def verify_after_restart(host, port, timeout, names, expected):
    with peer(host, port, timeout) as client, peer(host, port, timeout) as observer:
        login(client, names["account"], names["password"])
        identifier = create(client, names["character"], 0)
        login(observer, names["observer"], names["password"])
        create(observer, names["observer_char"], 0)
        restored = decode_enter(player_packet(observer, ENTER, identifier, PLAYER_ENTER))
        check_character(restored, expected)
        logout(client)
        logout(observer)
    print("PASS full process restart preserves registered accounts and saved character", flush=True)


class OwnedServer:
    def __init__(self, executable, db_path, host, port, timeout, log, *, extra_args=(),
                 db_url=None, workdir=None):
        if isinstance(db_path, str) and db_path.startswith("postgres:"):
            raise ValueError("pass PostgreSQL URLs through db_url, with a separate local workdir/db_path")
        self.executable = executable
        self.db_path = Path(db_path) if db_path is not None else None
        self.db_url = db_url
        if workdir is None and self.db_path is None:
            raise ValueError("OwnedServer needs a local database path or explicit workdir")
        self.workdir = Path(workdir) if workdir is not None else self.db_path.parent
        self.host, self.port, self.timeout, self.log = host, port, timeout, log
        self.process = None
        self.extra_args = tuple(extra_args)
        self.pg_fixture = None

    def start(self):
        if listening(self.host, self.port):
            raise RuntimeError("port already occupied; existing server will not be stopped")
        self.process = subprocess.Popen(
            [str(self.executable), "--db", self.db_url if self.db_url is not None else str(self.db_path),
             "--port", str(self.port), *self.extra_args],
            cwd=str(self.workdir), stdout=self.log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
        deadline = time.monotonic() + self.timeout
        while not listening(self.host, self.port):
            if self.process.poll() is not None:
                raise RuntimeError("spawned server exited with code %s" % self.process.returncode)
            if time.monotonic() >= deadline:
                raise TimeoutError("spawned server did not listen within startup deadline")
            time.sleep(0.05)

    def stop(self):
        if self.process is not None:
            stop_owned_process(self.process)
        self.process = None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9000)
    parser.add_argument("--timeout", type=float, default=10,
                        help="deadline in seconds per network operation/startup")
    parser.add_argument("--spawn", type=Path, metavar="SERVER_EXE")
    parser.add_argument("--accounts-only", action="store_true",
                        help="test account integration before character restoration is implemented")
    add_postgres_arguments(parser)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535 or not 0.5 <= args.timeout <= 30:
        parser.error("port must be 1..65535; timeout must be 0.5..30 seconds")
    if args.spawn and args.host not in ("127.0.0.1", "localhost"):
        parser.error("--spawn requires a local host")
    if args.db_url is not None and not args.spawn:
        parser.error("--db-url requires --spawn so the test can own an isolated database schema")
    suffix = uuid.uuid4().hex[:10]
    names = {"account": "persist_" + suffix, "password": "secret_" + suffix,
             "observer": "observe_" + suffix, "character": "pc" + suffix,
             "observer_char": "oc" + suffix}
    server = None
    pg_fixture = None
    fixtures = contextlib.ExitStack()
    result = 1
    with tempfile.TemporaryDirectory(prefix="mmogame_persistence_") as temporary, tempfile.TemporaryFile() as log:
        try:
            if args.spawn:
                if args.db_url is not None:
                    pg_fixture = fixtures.enter_context(PostgresFixture(args.db_url, args.psql))
                server = OwnedServer(args.spawn.resolve(strict=True), Path(temporary) / "smoke.db",
                                     args.host, args.port, args.timeout, log,
                                     db_url=pg_fixture.db_url if pg_fixture is not None else None)
                server.start()
            account_checks(args.host, args.port, args.timeout, names)
            expected = None
            if not args.accounts_only:
                expected = character_roundtrip(args.host, args.port, args.timeout, names)
            if server is not None:
                server.stop()
                if pg_fixture is not None:
                    check(int(pg_fixture.scalar("SELECT count(*) FROM accounts WHERE lower(username)=lower(" +
                                                sql_literal(names["account"]) + ")")) == 1,
                          "server did not persist its account in the isolated PostgreSQL schema")
                else:
                    check(server.db_path.is_file(), "server did not create the requested database file")
                server.start()
                if expected is not None:
                    verify_after_restart(args.host, args.port, args.timeout, names, expected)
                else:
                    with peer(args.host, args.port, args.timeout) as client:
                        login(client, names["account"], names["password"])
                        logout(client)
                    print("PASS process restart preserves registered account", flush=True)
            else:
                print("SKIP process restart: use --spawn to verify durability across server processes", flush=True)
            result = 0
        except PostgresNotConfigured:
            print("SKIP: PostgreSQL persistence test configuration is unset", flush=True)
            result = 77
        except (OSError, EOFError, AssertionError, RuntimeError, ValueError) as error:
            print("FAIL: %s" % error, file=sys.stderr, flush=True)
            if server is not None:
                server.stop()
                if args.db_url is None:
                    log.seek(0, 2)
                    size = log.tell()
                    log.seek(max(0, size - 8000))
                    print(log.read().decode("utf-8", errors="replace"), file=sys.stderr)
            result = 1
        finally:
            try:
                if server is not None:
                    server.stop()
            finally:
                try:
                    fixtures.close()
                except (OSError, RuntimeError, ValueError):
                    print("FAIL: PostgreSQL own-schema cleanup failed", file=sys.stderr, flush=True)
                    result = 1

    return result


if __name__ == "__main__":
    sys.exit(main())
