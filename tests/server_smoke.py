#!/usr/bin/env python3
"""Exercise the MMOGame server over real TCP; Python standard library only."""

import argparse
import contextlib
import math
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from client_release import hello_body, check_result

from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments


HEADER = struct.Struct("<HI")
PLAYER_ENTER = struct.Struct("<I32sBHffI32s")
PLAYER_MOVE = struct.Struct("<IffB")
LOGIN_RESULT = struct.Struct("<BI64s")
LOGIN, REGISTER, CREATE, MOVE = 1, 2, 3, 4
HEARTBEAT, LOGOUT = 19, 20
LOGIN_RESULT_TYPE, REGISTER_RESULT, CREATED = 1001, 1002, 1003
ENTER, LEAVE, MOVED, HEARTBEAT_ACK = 1005, 1006, 1007, 1027
MAX_SERVER_BODY = 1024 * 1024


def packet(opcode, body=b""):
    return HEADER.pack(opcode, len(body)) + body


def text32(value):
    encoded = value.encode("ascii")
    if len(encoded) >= 32:
        raise ValueError("test name is too long")
    return encoded.ljust(32, b"\0")


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class Peer:
    def __init__(self, host, port, timeout, *, release_handshake=True):
        self.socket = socket.create_connection((host, port), timeout=timeout)
        self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.timeout = timeout
        self.buffer = bytearray()
        if release_handshake:
            try:
                self.release_hello()
            except BaseException:
                self.close()
                raise

    def release_hello(self):
        self.send(packet(44, hello_body()))
        # No ignored game packets before acceptance, including in subclasses
        # whose gameplay bookkeeping is initialized only after super().__init__.
        opcode, body = Peer.receive(self, time.monotonic() + self.timeout)
        check(opcode == 1048, "expected release HelloResult before authentication")
        check_result(body)

    def close(self):
        self.socket.close()

    def send(self, data, split=False):
        self.socket.settimeout(self.timeout)
        if split:
            # Separate writes plus a small delay exercise incremental framing.
            # TCP may still coalesce writes, which is legal and unavoidable.
            deadline = time.monotonic() + self.timeout
            for value in data:
                check(time.monotonic() < deadline, "byte-split send timed out")
                self.socket.sendall(bytes((value,)))
                time.sleep(0.002)
        else:
            self.socket.sendall(data)

    def receive(self, deadline):
        while True:
            if time.monotonic() >= deadline:
                raise TimeoutError("timed out waiting for a complete server packet")
            if len(self.buffer) >= HEADER.size:
                opcode, size = HEADER.unpack_from(self.buffer)
                check(size <= MAX_SERVER_BODY, "server advertised an excessive body")
                end = HEADER.size + size
                if len(self.buffer) >= end:
                    body = bytes(self.buffer[HEADER.size:end])
                    del self.buffer[:end]
                    return opcode, body
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("timed out waiting for a complete server packet")
            self.socket.settimeout(remaining)
            data = self.socket.recv(65536)
            if not data:
                check(not self.buffer, "server closed with a truncated outbound packet")
                raise EOFError("server closed connection")
            self.buffer.extend(data)

    def wait(self, opcode, predicate=None):
        deadline = time.monotonic() + self.timeout
        while True:
            actual, body = self.receive(deadline)
            if actual == opcode and (predicate is None or predicate(body)):
                return body

    def expect_closed(self, forbidden=()):
        deadline = time.monotonic() + self.timeout
        while True:
            try:
                opcode, _ = self.receive(deadline)
                check(opcode not in forbidden,
                      "server processed a packet after logout: opcode %d" % opcode)
            except (EOFError, ConnectionResetError, ConnectionAbortedError):
                return

    def login(self, name, split=False):
        # Deliberately does not register: unknown users must remain a meaningful
        # negative case for callers such as persistence_smoke.py.
        self.send(packet(LOGIN, text32(name) + text32("smoke-only")), split)
        body = self.wait(LOGIN_RESULT_TYPE)
        check(len(body) == LOGIN_RESULT.size, "wrong login result size")
        success, account, _ = LOGIN_RESULT.unpack(body)
        check(success == 1 and account != 0, "test login was rejected")
        return account

    def register(self, name):
        self.send(packet(REGISTER, text32(name) + text32("smoke-only")
                         + b"smoke@example.invalid".ljust(64, b"\0")))
        body = self.wait(REGISTER_RESULT)
        check(len(body) == LOGIN_RESULT.size, "wrong registration result size")
        success, account, _ = LOGIN_RESULT.unpack(body)
        check(success == 1 and account != 0, "test account registration was rejected")
        return account

    def create(self, name, split=False):
        self.send(packet(CREATE, text32(name) + b"\0"), split)
        body = self.wait(CREATED)
        check(len(body) == 4, "wrong character-created result size")
        return struct.unpack("<I", body)[0]


def player_packet(peer, opcode, player_id, layout):
    body = peer.wait(opcode, lambda value: len(value) == layout.size
                     and struct.unpack_from("<I", value)[0] == player_id)
    return layout.unpack(body)


def run_smoke(host, port, timeout):
    count = 0

    @contextlib.contextmanager
    def peer():
        client = Peer(host, port, timeout)
        try:
            yield client
        finally:
            client.close()

    def passed(label):
        nonlocal count
        count += 1
        print("PASS " + label, flush=True)

    # A partial header is valid while in flight. Closing the write side must
    # release that session without poisoning a subsequent connection.
    with peer() as client:
        client.send(packet(LOGIN)[:3])
        client.socket.shutdown(socket.SHUT_WR)
        client.expect_closed()
    passed("incomplete header plus EOF disconnects cleanly")

    invalid = [
        ("incorrect declared body size", HEADER.pack(LOGIN, 63)),
        ("excessive declared body size", HEADER.pack(LOGIN, 0xFFFFFFFF)),
        ("unterminated login username", packet(LOGIN, b"u" * 32 + text32("p"))),
        ("unterminated register email", packet(REGISTER,
             text32("bad-register") + text32("p") + b"e" * 64)),
        ("unknown client opcode", packet(65535)),
        ("server opcode sent by client", packet(LOGIN_RESULT_TYPE)),
    ]
    for label, data in invalid:
        with peer() as client:
            client.send(data)
            client.expect_closed()
        passed(label + " is rejected")

    suffix = uuid.uuid4().hex[:10]
    with peer() as first, peer() as second:
        # Each real account is created explicitly; login must never manufacture
        # accounts. Random names keep repeated runs independent on attached DBs.
        first.register("one" + suffix)
        second.register("two" + suffix)
        passed("explicit account registration wire response")

        first_account = first.login("one" + suffix, split=True)
        first_id = first.create("one" + suffix, split=True)
        check(first_id == first_account, "legacy wire player/session IDs disagree")
        second.login("two" + suffix)
        second_id = second.create("two" + suffix)
        first_seen = player_packet(second, ENTER, first_id, PLAYER_ENTER)
        second_seen = player_packet(first, ENTER, second_id, PLAYER_ENTER)
        check(first_id != second_id and all(math.isfinite(value)
              for value in (first_seen[4], first_seen[5], second_seen[4], second_seen[5])),
              "players did not receive distinct finite world entries")
        passed("byte-split login/create and two-player world entry")

        first.send(packet(HEARTBEAT, b"\1") * 3)
        for _ in range(3):
            check(first.wait(HEARTBEAT_ACK) == b"\1", "wrong heartbeat acknowledgement")
        passed("coalesced heartbeat packets receive individual acknowledgements")

        start_x, start_y = first_seen[4], first_seen[5]
        time.sleep(0.08)
        destination = (start_x + 0.01, start_y)
        first.send(packet(MOVE, struct.pack("<ffB", *destination, 3)))
        observed = player_packet(second, MOVED, first_id, PLAYER_MOVE)
        accepted_self = player_packet(first, MOVED, first_id, PLAYER_MOVE)
        check(math.hypot(observed[1] - destination[0], observed[2] - destination[1]) < 0.005,
              "nearby peer did not receive the accepted movement")
        check(accepted_self == observed,
              "sender and observer received different authoritative movement")
        passed("accepted movement is broadcast to the other player")

        # Gross movement must produce an authoritative response to its sender.
        # It may clamp or reject; do not assume rejected movement is broadcast.
        first.send(packet(MOVE, struct.pack("<ffB", 90.0, 90.0, 3)))
        corrected = player_packet(first, MOVED, first_id, PLAYER_MOVE)
        check(math.isfinite(corrected[1]) and math.isfinite(corrected[2]),
              "movement correction contains nonfinite coordinates")
        check(math.hypot(corrected[1] - 90.0, corrected[2] - 90.0) > 1.0,
              "server accepted a remote teleport")
        passed("remote movement receives an authoritative self correction")

        # Ignore legitimate monster/world broadcasts, but no response from the
        # trailing heartbeat/login/create may escape after this logout.
        # Drain by heartbeat first, so earlier protocol replies cannot satisfy
        # this assertion accidentally.
        first.send(packet(HEARTBEAT, b"\1"))
        first.wait(HEARTBEAT_ACK)
        first.send(packet(LOGOUT) + packet(HEARTBEAT, b"\1")
                   + packet(LOGIN, text32("tail" + suffix) + text32("smoke-only"))
                   + packet(CREATE, text32("tail" + suffix) + b"\0"))
        first.expect_closed(forbidden=(HEARTBEAT_ACK, LOGIN_RESULT_TYPE, CREATED))
        left = second.wait(LEAVE, lambda body: len(body) == 4
                           and struct.unpack("<I", body)[0] == first_id)
        check(struct.unpack("<I", left)[0] == first_id, "peer leave ID differs")
        passed("logout disconnects and does not process trailing packets")

    with peer() as client:
        client.register("alive" + suffix)
        client.login("alive" + suffix)
        client.send(packet(HEARTBEAT, b"\1"))
        check(client.wait(HEARTBEAT_ACK) == b"\1", "server is not responsive after reconnect")
        client.send(packet(LOGOUT))
        client.expect_closed()
    passed("server stays alive and accepts reconnect after malformed traffic")
    print("%d real TCP smoke checks passed" % count, flush=True)


def listening(host, port):
    try:
        with socket.create_connection((host, port), timeout=0.25):
            return True
    except OSError:
        return False


def stop_owned_process(process):
    """Ask our own child to stop cleanly, then use bounded fallback waits."""
    if process.poll() is not None:
        return
    try:
        process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
    except OSError:
        # CTRL_BREAK needs a console. A detached/non-console invocation may
        # reject it; still stop only this invocation's child, never by name.
        pass
    try:
        process.wait(timeout=3)
        return
    except subprocess.TimeoutExpired:
        pass
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9000)
    parser.add_argument("--timeout", type=float, default=5.0,
                        help="deadline in seconds per send/wait operation")
    parser.add_argument("--spawn", type=Path, metavar="SERVER_EXE",
                        help="optionally launch and clean up this server process only")
    add_postgres_arguments(parser)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535 or not 0.5 <= args.timeout <= 30:
        parser.error("port must be 1..65535 and timeout must be 0.5..30 seconds")
    if args.spawn and args.host not in ("127.0.0.1", "localhost"):
        parser.error("--spawn requires a localhost host")

    if args.db_url is not None and not args.spawn:
        parser.error("--db-url requires --spawn so the test can own an isolated database schema")

    process = None
    log = None
    workspace = None
    pg_fixture = None
    fixtures = contextlib.ExitStack()
    result = 1
    try:
        if args.spawn:
            if listening(args.host, args.port):
                raise RuntimeError("port is already occupied; no server was launched or stopped")
            executable = args.spawn.resolve(strict=True)
            workspace = tempfile.TemporaryDirectory(prefix="mmogame-server-smoke-")
            work_path = Path(workspace.name)
            log = tempfile.TemporaryFile(dir=work_path)
            if args.db_url is not None:
                pg_fixture = fixtures.enter_context(PostgresFixture(args.db_url, args.psql))
            database = pg_fixture.db_url if pg_fixture is not None else str(work_path / "smoke.db")
            process = subprocess.Popen(
                [str(executable), "--db", database,
                 "--port", str(args.port)],
                cwd=str(work_path), stdout=log, stderr=subprocess.STDOUT,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
            deadline = time.monotonic() + args.timeout
            while not listening(args.host, args.port):
                if process.poll() is not None:
                    raise RuntimeError("spawned server exited with code %s" % process.returncode)
                if time.monotonic() >= deadline:
                    raise TimeoutError("spawned server did not start listening")
                time.sleep(0.05)
        run_smoke(args.host, args.port, args.timeout)
        result = 0
    except PostgresNotConfigured:
        print("SKIP: PostgreSQL smoke test configuration is unset", flush=True)
        result = 77
    except (OSError, EOFError, AssertionError, RuntimeError, ValueError) as error:
        print("FAIL: %s" % error, file=sys.stderr, flush=True)
        if log and args.db_url is None:
            log.seek(0, 2)
            size = log.tell()
            log.seek(max(0, size - 8000))
            print(log.read().decode("utf-8", errors="replace"), file=sys.stderr)
        result = 1
    finally:
        try:
            if process is not None:
                stop_owned_process(process)
        finally:
            try:
                fixtures.close()
            except (OSError, RuntimeError, ValueError):
                print("FAIL: PostgreSQL own-schema cleanup failed", file=sys.stderr, flush=True)
                result = 1
            finally:
                if log:
                    log.close()
                if workspace:
                    workspace.cleanup()

    return result


if __name__ == "__main__":
    sys.exit(main())
