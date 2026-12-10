#!/usr/bin/env python3
"""Run the native Qt client against an isolated, owned SQLite game server."""

import argparse
from contextlib import closing, contextmanager, nullcontext
import json
import os
from pathlib import Path
import secrets
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import queue

from persistence_smoke import OwnedServer
from adaptive_remote_fixture import moving_remote


@contextmanager
def delayed_endpoint(port, rtt_ms, jitter_ms):
    """Own a byte-stream delay relay, including bounded startup and cleanup."""
    if rtt_ms == 0 and jitter_ms == 0:
        yield port
        return
    process = subprocess.Popen(
        [sys.executable, str(Path(__file__).with_name("wan_tcp_relay.py")),
         "--upstream-port", str(port), "--up-delay-ms", str(rtt_ms / 2),
         "--down-delay-ms", str(rtt_ms / 2), "--jitter-ms", str(jitter_ms)],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    ready = queue.Queue(maxsize=1)
    def read_ready():
        ready.put(process.stdout.readline())
    reader = threading.Thread(target=read_ready, daemon=True)
    reader.start()
    try:
        try:
            report = json.loads(ready.get(timeout=10))
        except (queue.Empty, ValueError) as error:
            raise RuntimeError("delay relay did not become ready") from error
        endpoint = report.get("port")
        if report.get("event") != "ready" or type(endpoint) is not int or not 0 < endpoint < 65536:
            raise RuntimeError("delay relay returned an invalid endpoint")
        yield endpoint
    finally:
        if process.poll() is None:
            process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
        reader.join(timeout=1)
        process.stdout.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--render", type=Path, required=True)
    parser.add_argument("--require-motion", action="store_true")
    parser.add_argument("--require-party-vitals", action="store_true")
    parser.add_argument("--party-version", type=int, choices=(1, 2), default=2)
    parser.add_argument("--adaptive-interpolation", action="store_true")
    parser.add_argument("--relay-rtt-ms", type=float, default=0,
                        help="optional ordered byte-stream delay model; excludes packet loss")
    parser.add_argument("--relay-jitter-ms", type=float, default=0)
    args = parser.parse_args()
    if args.require_party_vitals and args.party_version != 2:
        parser.error("party vitals requires version 2")
    import math
    if any(not math.isfinite(value) or value < 0 for value in (args.relay_rtt_ms, args.relay_jitter_ms)):
        parser.error("relay delays must be finite and nonnegative")
    server_path = args.server.resolve(strict=True)
    client_path = args.client.resolve(strict=True)
    render = args.render.resolve()
    render.parent.mkdir(parents=True, exist_ok=True)
    # Use a private environment value rather than a command-line password.
    environment = os.environ.copy()
    environment["MMO_QT_SMOKE_PASSWORD"] = secrets.token_hex(12)
    environment["QT_QPA_PLATFORM"] = "offscreen"
    if os.name == "nt":
        import ctypes
        buffer = ctypes.create_unicode_buffer(32768)
        if not ctypes.windll.kernel32.GetWindowsDirectoryW(buffer, len(buffer)):
            raise RuntimeError("Windows system directory unavailable")
        windows = Path(buffer.value)
        environment["SystemRoot"] = str(windows)
        environment["WINDIR"] = str(windows)
        environment["PATH"] = os.pathsep.join((str(windows / "System32"), str(windows)))
    environment.pop("QT_PLUGIN_PATH", None)
    environment.pop("QT_QPA_PLATFORM_PLUGIN_PATH", None)
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    with tempfile.TemporaryDirectory(prefix="mmogame_qt_") as directory, tempfile.TemporaryFile() as log:
        database = Path(directory) / "game.db"
        server = OwnedServer(server_path, database, "127.0.0.1", port, 20, log,
                             extra_args=("--kdf-iterations", "1000", "--monsters", "1", "--seed", "43"))
        try:
            server.start()
            if args.require_motion:
                # Private offline setup only. The client still exercises the
                # real login, AOI metadata, motion and action-result protocols.
                server.stop()
                with closing(sqlite3.connect(database)) as connection:
                    count = connection.execute("SELECT COUNT(*) FROM world_entities").fetchone()[0]
                    if count != 1:
                        raise AssertionError("expected one isolated monster fixture")
                    connection.execute("UPDATE world_entities SET state=?,hp=0,hp_generation=0,cx=NULL,cy=NULL",
                                       (b"m1 0 53 50 50",))
                    connection.commit()
                server.start()
            with (moving_remote(port, environment["MMO_QT_SMOKE_PASSWORD"]) if args.adaptive_interpolation else nullcontext(None)) as remote, \
                    delayed_endpoint(port, args.relay_rtt_ms, args.relay_jitter_ms) as endpoint:
                result = subprocess.run(
                    [str(client_path), "--smoke", "--register", "--host", "127.0.0.1", "--port", str(endpoint),
                     "--account", "qt_smoke_account", "--character", "QtHero", "--password-env", "MMO_QT_SMOKE_PASSWORD",
                     "--timeout-ms", "20000", "--render", str(render), "--party-version", str(args.party_version)] + (["--require-motion"] if args.require_motion else [])
                    + (["--require-party-vitals"] if args.require_party_vitals else [])
                    + (["--adaptive-interpolation"] if args.adaptive_interpolation else []),
                    env=environment, cwd=directory, capture_output=True, text=True, timeout=30)
            # Only the client's deliberately sanitized summary is surfaced.
            reports = [json.loads(line) for line in result.stdout.splitlines() if line.startswith('{"')]
            for report in reports:
                print(json.dumps({"clientReport": report}), flush=True)
            if result.returncode != 0 or not reports or not reports[-1].get("ok"):
                raise RuntimeError("Qt real-server smoke failed (client exit %s)" % result.returncode)
            if args.require_motion and not (reports[-1].get("motionReady") and reports[-1].get("motionAcks",0) and reports[-1].get("motionSnapshots",0) and reports[-1].get("actionResults",0)):
                raise AssertionError("required authoritative motion exchange missing")
            if args.require_party_vitals:
                report = reports[-1]
                if not (report.get("partyVersion") == 2 and report.get("partyVitalsReady") is True and
                        report.get("partyMembers") == 1 and type(report.get("partySelfHp")) is int and
                        type(report.get("partySelfHpMax")) is int and
                        0 < report["partySelfHp"] <= report["partySelfHpMax"] and
                        report["partySelfHp"] == report.get("localHp") and
                        report.get("partySelfShieldAvailable") is False):
                    raise AssertionError("required authoritative party HP exchange missing")
            if args.adaptive_interpolation and (reports[-1].get("adaptiveInterpolation") is not True or
                    reports[-1].get("interpolationCadenceKnown") is not True or
                    type(reports[-1].get("interpolationDelayMs")) is not int or
                    not 1 <= reports[-1]["interpolationDelayMs"] <= 250):
                raise AssertionError("adaptive timing configuration missing or unbounded")
            if remote is not None and (remote["ack_count"] < 3 or remote["max_distance"] <= 0.05):
                raise AssertionError("owned remote fixture did not move authoritatively")
            if not render.is_file() or render.stat().st_size < 1000:
                raise AssertionError("client did not produce a game rendering")
            deadline = time.monotonic() + 5
            while True:
                with closing(sqlite3.connect(database)) as connection:
                    counts = connection.execute("SELECT (SELECT COUNT(*) FROM accounts),(SELECT COUNT(*) FROM characters)").fetchone()
                    character = connection.execute("SELECT name,hp,map_id FROM characters WHERE name='QtHero'").fetchone()
                expected = (2, 2) if args.adaptive_interpolation else (1, 1)
                if counts == expected and character and character[0] == "QtHero" and character[1] > 0:
                    break
                if time.monotonic() >= deadline:
                    raise AssertionError("account/character logout persistence was not observed")
                time.sleep(0.05)
            print(json.dumps({"status": "passed", "client": reports[-1], "accounts": counts[0],
                              "characters": counts[1], "render": str(render),
                              "remoteFixture": remote,
                              "relay_rtt_ms": args.relay_rtt_ms, "relay_jitter_ms": args.relay_jitter_ms}))
        finally:
            server.stop()


if __name__ == "__main__":
    main()
