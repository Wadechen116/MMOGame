#!/usr/bin/env python3
"""Check real TCP AOI cell-boundary transitions in an isolated large world.

The fixture uses three persisted characters, map sizes 1024/4096, 16-tile cells,
3x3 observer interest, no monsters, and a deterministic server seed. Password
work factor 1000 is private test setup, not a production authentication setting.
"""

import argparse
from contextlib import ExitStack, closing
import hashlib
import json
import math
import os
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile
import time

from benchmark_common import describe_binary
from durability_smoke import free_port
from persistence_smoke import OwnedServer, login, create, logout
from server_smoke import (
    Peer, CREATED, ENTER, LEAVE, MOVED, MOVE, HEARTBEAT, HEARTBEAT_ACK,
    PLAYER_ENTER, PLAYER_MOVE, packet, check,
)

MAP_DATA = 1004  # S2C_MapData in Shared/Protocol.h; not a new wire opcode.
MAP_HEADER = struct.Struct("<IIII")
PASSWORD = "isolated_aoi_password"


def seed_fixture(db_path, map_size):
    positions = {"observer": (175.95, 175.0), "mover": (192.05, 175.0),
                 "remote": (map_size * .75, map_size * .75)}
    with closing(sqlite3.connect(str(db_path), timeout=5, isolation_level=None)) as database:
        check(database.execute("PRAGMA user_version").fetchone()[0] >= 1, "server did not migrate the database")
        database.execute("PRAGMA foreign_keys=ON")
        database.execute("BEGIN IMMEDIATE")
        for role, (x, y) in positions.items():
            salt = os.urandom(16)
            digest = hashlib.pbkdf2_hmac("sha256", PASSWORD.encode("ascii"), salt, 1000, dklen=32)
            encoded = "$pbkdf2-sha256$1000$%s$%s" % (salt.hex(), digest.hex())
            account = database.execute("INSERT INTO accounts(username,password_hash) VALUES(?,?)",
                                       ("aoi_" + role, encoded)).lastrowid
            database.execute("INSERT INTO characters(account_id,name,class_id,level,hp,mp,map_id,x,y) "
                             "VALUES(?,?,0,1,100,50,1,?,?)", (account, role, x, y))
        database.execute("COMMIT")
    return positions


class TrackingPeer(Peer):
    def __init__(self, host, port, timeout, deadline, map_size):
        super().__init__(host, port, timeout)
        self.deadline, self.map_size = deadline, map_size
        self.identifier = 0
        self.visible = {}
        self.events = []
        self.map_headers = []

    def receive(self, deadline):
        opcode, body = super().receive(min(deadline, self.deadline))
        if opcode == MAP_DATA:
            check(len(body) == MAP_HEADER.size, "large world unexpectedly sent an unchunked tile dump")
            header = MAP_HEADER.unpack(body)
            check(header[1:] == (self.map_size, self.map_size, 0),
                  "large map must advertise the real dimensions and tileCount 0")
            self.map_headers.append(header)
        elif opcode == ENTER:
            check(len(body) == PLAYER_ENTER.size, "wrong player entry size")
            entry = PLAYER_ENTER.unpack(body)
            check(math.isfinite(entry[4]) and math.isfinite(entry[5]), "nonfinite ENTER coordinates")
            self.visible[entry[0]] = (entry[4], entry[5])
            self.events.append((ENTER, entry[0], entry[4], entry[5]))
        elif opcode == MOVED:
            check(len(body) == PLAYER_MOVE.size, "wrong movement response size")
            identifier, x, y, _ = PLAYER_MOVE.unpack(body)
            check(math.isfinite(x) and math.isfinite(y), "nonfinite MOVE coordinates")
            self.events.append((MOVED, identifier, x, y))
            self.visible[identifier] = (x, y)
        elif opcode == LEAVE:
            check(len(body) == 4, "wrong player leave size")
            identifier = struct.unpack("<I", body)[0]
            self.visible.pop(identifier, None)
            self.events.append((LEAVE, identifier, None, None))
        elif opcode == 1026:
            check(len(body) == 132, "wrong server error size")
            raise RuntimeError("server error: " + body[4:].split(b"\0", 1)[0].decode("ascii", "replace"))
        check(len(self.events) <= 2000 and len(self.map_headers) <= 4, "fixture event cap exceeded")
        return opcode, body

    def barrier(self):
        self.send(packet(HEARTBEAT, b"\1"))
        check(self.wait(HEARTBEAT_ACK) == b"\1", "heartbeat barrier failed")

    def own_position(self):
        body = self.wait(MOVED, lambda value: len(value) == PLAYER_MOVE.size
                         and struct.unpack_from("<I", value)[0] == self.identifier)
        result = PLAYER_MOVE.unpack(body)
        return result[1:3]

    def move(self, x, y):
        self.send(packet(MOVE, struct.pack("<ffB", x, y, 3)))
        return self.own_position()

    def enter(self, role, expected):
        self.identifier = login(self, "aoi_" + role, PASSWORD)
        check(create(self, role, 0) == self.identifier, "character selection returned the wrong session identity")
        actual = self.own_position()  # Consume initial restored self MOVED.
        check(near(actual, expected), "stored large-world position was clamped or reset")
        self.barrier()  # Also records the owner's initial full ENTER snapshot.
        check(self.map_headers, "server did not send a large-map metadata header")
        check(self.identifier in self.visible, "missing self snapshot")
        return actual

    def credit(self, position):
        # Idempotent inputs receive authoritative tick responses. These responses
        # prove actual simulation progress while accumulating distance budget;
        # a fixed sleep is never treated as evidence of an AOI outcome.
        until = time.monotonic() + .10
        while time.monotonic() < until:
            check(near(self.move(*position), position), "idempotent input changed authoritative position")

    def move_exact(self, previous, target):
        self.credit(previous)
        actual = self.move(*target)
        check(near(actual, target), "server did not actually cross the requested cell boundary")
        return actual


def near(actual, expected):
    return math.hypot(actual[0] - expected[0], actual[1] - expected[1]) < .001


def no_foreign_updates(client, identifiers, start=0):
    check(not any(event[0] in (ENTER, MOVED) and event[1] in identifiers for event in client.events[start:]),
          "far or departed actor leaked an ENTER/MOVE outside observer interest")


def enter_event(client, identifier, expected):
    # TrackingPeer records packets even when a different wait consumed them.
    matches = [event for event in client.events if event[0] == ENTER and event[1] == identifier]
    check(matches, "AOI transition did not send a full ENTER snapshot")
    check(near(matches[-1][2:4], expected), "AOI ENTER snapshot did not contain the latest full position")
    check(identifier in client.visible and near(client.visible[identifier], expected), "newly visible actor state differs")


def wait_leave(client, identifier):
    client.wait(LEAVE, lambda body: len(body) == 4 and struct.unpack("<I", body)[0] == identifier)
    check(identifier not in client.visible, "LEAVE did not clear the tracked actor")
    return len(client.events)


def run_checks(server, map_size, timeout, positions):
    deadline = time.monotonic() + timeout * 3 + 10
    checks = []
    with ExitStack() as stack:
        peers = {role: stack.enter_context(closing(TrackingPeer(server.host, server.port, timeout, deadline, map_size)))
                 for role in ("observer", "mover", "remote")}
        for role, client in peers.items():
            positions[role] = client.enter(role, positions[role])
        observer, mover, remote = (peers[role] for role in ("observer", "mover", "remote"))
        # Self acknowledgements come from FlushWorldSync. Once received, the
        # matching tick has computed and queued observer deltas; a subsequent
        # observer heartbeat drains those deltas without guessing tick duration.
        for role, client in peers.items():
            check(near(client.move(*positions[role]), positions[role]), "initial sync marker moved its source")
        for client in peers.values():
            client.barrier()
        for role, client in peers.items():
            no_foreign_updates(client, {other.identifier for key, other in peers.items() if key != role})
        checks.append("cell10 observer and cell12 mover start mutually invisible")
        checks.append("large map advertises real dimensions, tileCount0, and preserves remote coordinates")

        positions["mover"] = mover.move_exact(positions["mover"], (191.95, 175.0))
        observer.barrier()
        check(int(positions["mover"][0] // 16) == 11, "mover did not enter cell11")
        enter_event(observer, mover.identifier, positions["mover"])
        mover.barrier()
        enter_event(mover, observer.identifier, positions["observer"])
        checks.append("target crossing into adjacent cell sends mutual full ENTER snapshots")

        positions["mover"] = mover.move_exact(positions["mover"], (192.05, 175.0))
        leave_mark = wait_leave(observer, mover.identifier)
        observer.barrier()
        check(int(positions["mover"][0] // 16) == 12, "mover did not return to cell12")
        positions["mover"] = mover.move_exact(positions["mover"], (192.15, 175.0))
        positions["mover"] = mover.move_exact(positions["mover"], (192.05, 175.0))
        observer.barrier()
        no_foreign_updates(observer, {mover.identifier}, leave_mark)
        checks.append("target exit sends LEAVE and further far movement creates no ghost updates")

        positions["remote"] = remote.move_exact(positions["remote"],
                                                  (map_size * .75 + .05, map_size * .75))
        check(positions["remote"][0] > 99.5, "large-world movement was clamped to the legacy 100-tile map")
        for client in (observer, mover):
            client.barrier()
            no_foreign_updates(client, {remote.identifier})
        remote.barrier()
        no_foreign_updates(remote, {observer.identifier, mover.identifier})
        checks.append("far large-map movement remains private to its actual AOI")

        # The target does not move during this phase. Observer motion alone must
        # recompute interest and discover the now-neighbouring stationary actor.
        positions["observer"] = observer.move_exact(positions["observer"], (176.05, 175.0))
        observer.barrier()
        check(int(positions["observer"][0] // 16) == 11, "observer did not enter cell11")
        enter_event(observer, mover.identifier, positions["mover"])
        checks.append("observer-only boundary crossing discovers stationary target without target dirtiness")

        logout(mover)
        departure_mark = wait_leave(observer, mover.identifier)
        for _ in range(2):
            check(near(observer.move(*positions["observer"]), positions["observer"]), "post-logout sync marker moved observer")
        observer.barrier()
        no_foreign_updates(observer, {mover.identifier}, departure_mark)
        check(mover.identifier not in observer.visible, "logged-out target remains as a ghost")
        remote.barrier()
        no_foreign_updates(remote, {observer.identifier, mover.identifier})
        checks.append("logout sends observer LEAVE with no later stale movement or re-entry")
        logout(observer)
        logout(remote)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True, metavar="SERVER_EXE")
    parser.add_argument("--map-size", type=int, choices=(1024, 4096), default=1024)
    parser.add_argument("--timeout", type=float, default=10)
    parser.add_argument("--port", type=int)
    parser.add_argument("--label", default="aoi-boundary")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 15 or args.port is not None and not 1 <= args.port <= 65535:
        parser.error("timeout must be 1..15 seconds and port 1..65535")
    result = {"label": args.label, "map_size": args.map_size, "aoi_cell_size": 16,
              "observer_cell_radius": 1, "monsters": 0, "seed": 1,
              "private_fixture_pbkdf2_iterations": 1000, "checks": [], "status": "failed"}
    exit_code = 1
    server = None
    with tempfile.TemporaryDirectory(prefix="mmogame_aoi_") as temporary:
        work = Path(temporary)
        log_path = work / "server.log"
        with log_path.open("wb") as log:
            try:
                executable = args.spawn.resolve(strict=True)
                result["binary"] = describe_binary(executable)
                extra_args = ("--kdf-iterations", "1000", "--map-size", str(args.map_size), "--monsters", "0", "--seed", "1")
                server = OwnedServer(executable, work / "aoi.db", "127.0.0.1", args.port or free_port(),
                                     args.timeout, log, extra_args=extra_args)
                server.start()
                server.stop()
                positions = seed_fixture(server.db_path, args.map_size)
                server.start()
                result["checks"] = run_checks(server, args.map_size, args.timeout, positions)
                result["status"] = "passed"
                exit_code = 0
            except (OSError, EOFError, RuntimeError, ValueError, AssertionError, sqlite3.Error) as error:
                result["error"] = "%s: %s" % (type(error).__name__, error)
                print(log_path.read_text(encoding="utf-8", errors="replace")[-8000:], file=sys.stderr)
            finally:
                if server is not None:
                    server.stop()
        serialized = json.dumps(result, indent=2, sort_keys=True, allow_nan=False)
        if args.output:
            args.output.write_text(serialized + "\n", encoding="utf-8")
        print(serialized, flush=True)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
