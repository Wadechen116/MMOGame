#!/usr/bin/env python3
"""Run the native Qt client against an isolated, owned SQLite game server."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import secrets
import socket
import sqlite3
import subprocess
import tempfile
import time

from persistence_smoke import OwnedServer


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--render", type=Path, required=True)
    parser.add_argument("--require-motion", action="store_true")
    args = parser.parse_args()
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
            result = subprocess.run(
                [str(client_path), "--smoke", "--register", "--host", "127.0.0.1", "--port", str(port),
                 "--account", "qt_smoke_account", "--character", "QtHero", "--password-env", "MMO_QT_SMOKE_PASSWORD",
                 "--timeout-ms", "20000", "--render", str(render)] + (["--require-motion"] if args.require_motion else []),
                env=environment, cwd=directory, capture_output=True, text=True, timeout=30)
            # Only the client's deliberately sanitized summary is surfaced.
            reports = [json.loads(line) for line in result.stdout.splitlines() if line.startswith('{"')]
            for report in reports:
                print(json.dumps({"clientReport": report}), flush=True)
            if result.returncode != 0 or not reports or not reports[-1].get("ok"):
                raise RuntimeError("Qt real-server smoke failed (client exit %s)" % result.returncode)
            if args.require_motion and not (reports[-1].get("motionReady") and reports[-1].get("motionAcks",0) and reports[-1].get("motionSnapshots",0) and reports[-1].get("actionResults",0)):
                raise AssertionError("required authoritative motion exchange missing")
            if not render.is_file() or render.stat().st_size < 1000:
                raise AssertionError("client did not produce a game rendering")
            deadline = time.monotonic() + 5
            while True:
                with closing(sqlite3.connect(database)) as connection:
                    counts = connection.execute("SELECT (SELECT COUNT(*) FROM accounts),(SELECT COUNT(*) FROM characters)").fetchone()
                    character = connection.execute("SELECT name,hp,map_id FROM characters").fetchone()
                if counts == (1, 1) and character and character[0] == "QtHero" and character[1] > 0:
                    break
                if time.monotonic() >= deadline:
                    raise AssertionError("account/character logout persistence was not observed")
                time.sleep(0.05)
            print(json.dumps({"status": "passed", "client": reports[-1], "accounts": counts[0],
                              "characters": counts[1], "render": str(render)}))
        finally:
            server.stop()


if __name__ == "__main__":
    main()
