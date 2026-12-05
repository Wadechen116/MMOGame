#!/usr/bin/env python3
"""Inject a real SQLite save failure and verify recovery through real TCP.

Requires a persistence-enabled server executable (--db PATH --port N). All
accounts, triggers, files and processes belong to this isolated test run. The
optional online shutdown check requires working Ctrl+Break/SIGINT delivery.
"""

import argparse
from contextlib import closing
import math
import os
from pathlib import Path
import signal
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from persistence_smoke import OwnedServer, credentials, create, login, logout, peer
from server_smoke import (
    REGISTER, LOGIN, CREATE, MOVE, CREATED, MOVED, HEARTBEAT, HEARTBEAT_ACK,
    PLAYER_MOVE, check, packet, player_packet, text32,
)

ERROR = 1026
TRIGGER = "durability_smoke_reject_save"


def free_port():
    # The reservation is released before the child binds; OwnedServer.start()
    # checks again and refuses to interfere if another process won the race.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def wait_until(probe, deadline, description):
    while True:
        value = probe()
        if value:
            return value
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("deadline waiting for " + description)
        # Delays pace polling; a successful observation is always the evidence.
        time.sleep(min(0.05, remaining))


def row(db_path, character):
    with closing(sqlite3.connect(str(db_path), timeout=0.25, isolation_level=None)) as database:
        result = database.execute(
            "SELECT id, account_id, class_id, hp, map_id, x, y FROM characters WHERE name = ? COLLATE NOCASE",
            (character,)).fetchall()
        check(len(result) <= 1, "character identity was duplicated")
        return result[0] if result else None


def near(position, expected):
    return all(math.isfinite(value) for value in position) and math.hypot(
        position[0] - expected[0], position[1] - expected[1]) < 0.005


def wait_position(db_path, character, expected, deadline):
    def probe():
        current = row(db_path, character)
        return current if current and current[3] > 0 and current[4] == 1 and near(current[5:7], expected) else None
    return wait_until(probe, deadline, "committed character position")


def snapshot(client, identifier):
    position = player_packet(client, MOVED, identifier, PLAYER_MOVE)
    check(math.isfinite(position[1]) and math.isfinite(position[2]), "nonfinite self snapshot")
    return position[1:3]


def move_character(client, identifier, initial):
    # Credit comes from server time; this pause is not evidence of acceptance.
    time.sleep(0.1)
    target = (initial[0] + 0.05 if initial[0] < 99 else initial[0] - 0.05, initial[1])
    client.send(packet(MOVE, struct.pack("<ffB", *target, 3)))
    accepted = snapshot(client, identifier)
    check(math.hypot(accepted[0] - initial[0], accepted[1] - initial[1]) > 0.01,
          "character did not actually move; durability proof would be vacuous")
    client.send(packet(HEARTBEAT, b"\1"))
    check(client.wait(HEARTBEAT_ACK) == b"\1", "movement barrier failed")
    return accepted


def log_text(log_path):
    return log_path.read_text(encoding="utf-8", errors="replace")


def install_trigger(db_path, identifier):
    with closing(sqlite3.connect(str(db_path), timeout=1, isolation_level=None)) as database:
        database.execute(
            "CREATE TRIGGER " + TRIGGER + " BEFORE UPDATE ON characters "
            "WHEN OLD.id = %d BEGIN SELECT RAISE(ABORT, 'injected_save_failure'); END" % identifier)
        check(database.execute("SELECT count(*) FROM sqlite_master WHERE type='trigger' AND name=?",
                               (TRIGGER,)).fetchone()[0] == 1, "failure injection trigger was not installed")


def remove_trigger(db_path):
    with closing(sqlite3.connect(str(db_path), timeout=1, isolation_level=None)) as database:
        database.execute("DROP TRIGGER IF EXISTS " + TRIGGER)


def read_selection(client):
    deadline = time.monotonic() + client.timeout
    while True:
        opcode, body = client.receive(deadline)
        if opcode == CREATED:
            check(len(body) == 4, "invalid CREATED size")
            return struct.unpack("<I", body)[0]
        if opcode == ERROR:
            check(len(body) == 132, "invalid selection error size")
            return None


def denied_while_unsaved(host, port, timeout, account, password, character):
    with peer(host, port, timeout) as client:
        result = credentials(client, LOGIN, account, password)
        if result[0] == 0:
            return
        check(result[0] == 1, "invalid login success flag")
        client.send(packet(CREATE, text32(character) + b"\0"))
        check(read_selection(client) is None, "server loaded a character while its newer logout save was unresolved")
        client.send(packet(HEARTBEAT, b"\1"))
        deadline = time.monotonic() + timeout
        while True:
            opcode, body = client.receive(deadline)
            check(opcode != CREATED, "server emitted delayed CREATED despite unresolved failed save")
            if opcode == HEARTBEAT_ACK:
                check(body == b"\1", "invalid heartbeat response after save failure")
                break
        logout(client)


def recover_session(host, port, timeout, account, password, character, expected, deadline):
    def attempt():
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return False
        with peer(host, port, min(timeout, remaining)) as client:
            result = credentials(client, LOGIN, account, password)
            if result[0] == 0:
                return False
            check(result[0] == 1, "invalid recovered login success flag")
            client.send(packet(CREATE, text32(character) + b"\0"))
            identifier = read_selection(client)
            if identifier is None:
                logout(client)
                return False
            check(near(snapshot(client, identifier), expected), "recovery loaded stale state instead of the failed logout snapshot")
            logout(client)
            return True
    wait_until(attempt, deadline, "login/select recovery after trigger removal")


def failure_recovery(server, log_path, timeout, recovery_timeout, names):
    host, port = server.host, server.port
    with peer(host, port, timeout) as client:
        registered = credentials(client, REGISTER, names["account"], names["password"])
        check(registered[0] == 1, "durability account registration failed")
        login(client, names["account"], names["password"])
        identifier = create(client, names["character"], 2)
        initial = snapshot(client, identifier)
        committed = wait_position(server.db_path, names["character"], initial,
                                  time.monotonic() + timeout)
        install_trigger(server.db_path, committed[0])
        expected = move_character(client, identifier, initial)
        logout(client)

    wait_until(lambda: "SAVE FAILED" in log_text(log_path), time.monotonic() + timeout,
               "server acknowledgement of an actual failed save")
    stale = row(server.db_path, names["character"])
    check(stale[:3] == committed[:3] and near(stale[5:7], initial),
          "injected failure did not preserve the earlier committed row")
    check(not near(stale[5:7], expected), "database already contains moved position; injection was not effective")
    for _ in range(2):
        denied_while_unsaved(host, port, timeout, names["account"], names["password"], names["character"])
    print("PASS real SQLite failure rolls back logout save and blocks stale character reload", flush=True)

    remove_trigger(server.db_path)
    deadline = time.monotonic() + recovery_timeout
    recovered = wait_position(server.db_path, names["character"], expected, deadline)
    check(recovered[:3] == committed[:3], "save recovery recreated or changed character identity")
    recover_session(host, port, timeout, names["account"], names["password"], names["character"], expected, deadline)
    print("PASS removing the trigger retries the retained logout snapshot and restores moved state", flush=True)
    return expected


def online_shutdown(server, log_path, timeout, names):
    with peer(server.host, server.port, timeout) as client:
        login(client, names["account"], names["password"])
        identifier = create(client, names["character"], 0)
        initial = snapshot(client, identifier)
        baseline = wait_position(server.db_path, names["character"], initial, time.monotonic() + timeout)
        expected = move_character(client, identifier, initial)
        before = row(server.db_path, names["character"])
        check(not near(before[5:7], expected), "position saved before shutdown; shutdown-save proof would be vacuous")
        process = server.process
        log_offset = len(log_path.read_bytes())
        try:
            process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
        except OSError as error:
            logout(client)
            print("SKIP online graceful shutdown: signal delivery unavailable (%s)" % error, flush=True)
            return
        try:
            exit_code = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired as error:
            raise AssertionError("graceful shutdown with an online character exceeded deadline") from error
        check(exit_code == 0, "graceful shutdown exited with code %s" % exit_code)
        shutdown_log = log_path.read_bytes()[log_offset:].decode("utf-8", errors="replace")
        check("[SHUTDOWN] saved" in shutdown_log and "SAVE FAILED" not in shutdown_log,
              "server did not confirm a successful graceful shutdown save")
        durable = row(server.db_path, names["character"])
        check(durable[:3] == baseline[:3] and near(durable[5:7], expected),
              "shutdown failed to save the live character's latest position")
        server.process = None
        # No explicit logout or socket close has been sent before the process
        # committed and exited: this case proves the online shutdown save path.
    server.start()
    with peer(server.host, server.port, timeout) as restored:
        login(restored, names["account"], names["password"])
        identifier = create(restored, names["character"], 0)
        check(near(snapshot(restored, identifier), expected), "restart lost the online shutdown snapshot")
        logout(restored)
    print("PASS graceful shutdown saves a live socket's character and restart restores it", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True, metavar="SERVER_EXE")
    parser.add_argument("--port", type=int, help="default: choose an available local port")
    parser.add_argument("--timeout", type=float, default=10, help="seconds per network/startup observation")
    parser.add_argument("--recovery-timeout", type=float, default=20, help="seconds for failed-save retry and login recovery")
    parser.add_argument("--skip-online-shutdown", action="store_true")
    args = parser.parse_args()
    if args.port is not None and not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    if not 1 <= args.timeout <= 30 or not 1 <= args.recovery_timeout <= 60:
        parser.error("timeout must be 1..30 seconds; recovery timeout must be 1..60")
    suffix = uuid.uuid4().hex[:10]
    names = {"account": "durable_" + suffix, "password": "secret_" + suffix,
             "character": "dc" + suffix}
    with tempfile.TemporaryDirectory(prefix="mmogame_durability_") as temporary:
        work = Path(temporary)
        log_path = work / "server.log"
        server = None
        with log_path.open("wb") as log:
            try:
                server = OwnedServer(args.spawn.resolve(strict=True), work / "durability.db", "127.0.0.1",
                                     args.port or free_port(), args.timeout, log)
                server.start()
                failure_recovery(server, log_path, args.timeout, args.recovery_timeout, names)
                if not args.skip_online_shutdown:
                    online_shutdown(server, log_path, args.timeout, names)
                else:
                    print("SKIP online graceful shutdown: explicitly disabled", flush=True)
                return 0
            except (OSError, EOFError, AssertionError, RuntimeError, ValueError, sqlite3.Error) as error:
                print("FAIL: %s" % error, file=sys.stderr, flush=True)
                print(log_text(log_path)[-8000:], file=sys.stderr, flush=True)
                return 1
            finally:
                # Remove our injection before cleanup so server shutdown is
                # never asked to drain a permanently failing test-only trigger.
                try:
                    if server is not None and server.db_path.is_file():
                        remove_trigger(server.db_path)
                finally:
                    if server is not None:
                        server.stop()


if __name__ == "__main__":
    sys.exit(main())
