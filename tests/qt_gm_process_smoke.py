#!/usr/bin/env python3
"""Pair two Chinese Qt GameWindows with a private, provisioned SQLite GM server.

Qt checks real input/rendered System replies; gold is checked in the owned DB,
because the current client protocol does not expose a gold resource.
"""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import secrets
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

from durability_smoke import free_port
from persistence_smoke import OwnedServer, create, credentials, login, logout, peer
from server_smoke import REGISTER, check


class PrivateParser(argparse.ArgumentParser):
    def error(self, message):
        self.exit(2, "ERROR stage=arguments\n")


def executable(value):
    path = Path(value).resolve(strict=True)
    check(path.is_file(), "fixture executable must be a file")
    return path


def gold_rows(database):
    with closing(sqlite3.connect(database, timeout=5)) as connection:
        return dict(connection.execute("SELECT name,gold FROM characters"))


def main():
    parser = PrivateParser(description=__doc__)
    parser.add_argument("--spawn", default=os.environ.get("MMO_QT_GM_SERVER_EXE"))
    parser.add_argument("--gmctl", default=os.environ.get("MMO_QT_GMCTL_EXE"))
    parser.add_argument("--client", required=True)
    parser.add_argument("--junit", type=Path)
    parser.add_argument("--render", type=Path)
    args = parser.parse_args()
    stage, server, work = "arguments", None, None
    success = False
    try:
        # Explicitly supplied invalid paths are failures even when another
        # optional executable has not been configured.
        client = executable(args.client)
        spawn = executable(args.spawn) if args.spawn else None
        gmctl = executable(args.gmctl) if args.gmctl else None
        if spawn is None or gmctl is None:
            print("SKIP real Qt GM process: server/gmctl is not configured", flush=True)
            return 77
        reports = Path(__file__).resolve().parents[1] / "build-reports"
        reports.mkdir(parents=True, exist_ok=True)
        work = Path(tempfile.mkdtemp(prefix="qt-gm-process-", dir=reports)).resolve()
        database = work / "gm.db"
        suffix = secrets.token_hex(4)
        gm_account, user_account = "qgm_" + suffix, "quser_" + suffix
        gm_character, user_character = "Gm" + suffix, "User" + suffix
        password = secrets.token_hex(12)  # 24 ASCII characters, never argv or output.
        port = free_port()
        check(port != 19001, "reserved port selected")
        base = ("--kdf-iterations", "1000", "--monsters", "0", "--seed", "3", "--bind", "127.0.0.1")
        with (work / "server.log").open("wb") as server_log:
            try:
                stage = "bootstrap"
                server = OwnedServer(spawn,database,"127.0.0.1",port,15,server_log,extra_args=base)
                server.start()
                for account, character in ((gm_account,gm_character),(user_account,user_character)):
                    # peer performs the current ClientHello before any credentials.
                    with peer("127.0.0.1",port,15) as connection:
                        ok, _, _ = credentials(connection,REGISTER,account,password)
                        check(ok == 1,"fixture account registration failed")
                        login(connection,account,password)
                        create(connection,character,0)
                        logout(connection)
                server.stop()
                initial = gold_rows(database)
                check(set(initial) == {gm_character,user_character},"bootstrap character set differs")
                check(initial[gm_character] != 4321,"fixture already has target gold")
                with closing(sqlite3.connect(database)) as connection:
                    account_id = connection.execute("SELECT id FROM accounts WHERE username=?",(gm_account,)).fetchone()[0]
                stage = "offline-provision"
                for index, command in enumerate((("provision",),("grant",str(account_id),"1"))):
                    result = subprocess.run([str(gmctl),*command,"--db",str(database),"--offline"],
                                            capture_output=True,timeout=30,check=False)
                    (work / ("gmctl-%d.log" % index)).write_bytes(result.stdout + result.stderr)
                    check(result.returncode == 0,"offline GM provisioning failed")

                stage = "gm-server-start"
                server = OwnedServer(spawn,database,"127.0.0.1",port,15,server_log,
                                     extra_args=base + ("--gm-commands",))
                server.start()
                stage = "qt-gm-ui"
                environment = os.environ.copy()
                environment.update({"MMO_QT_GM_PORT":str(port),"MMO_QT_GM_ACCOUNT":gm_account,
                    "MMO_QT_GM_CHARACTER":gm_character,"MMO_QT_GM_USER_ACCOUNT":user_account,
                    "MMO_QT_GM_USER_CHARACTER":user_character,"MMO_QT_GM_PASSWORD":password})
                if args.render:
                    render = args.render.resolve(); render.parent.mkdir(parents=True,exist_ok=True)
                    environment["MMO_QT_GM_PREVIEW"] = str(render)
                else:
                    environment.pop("MMO_QT_GM_PREVIEW",None)
                junit = args.junit.resolve() if args.junit else work / "qt-gm-process.xml"
                junit.parent.mkdir(parents=True,exist_ok=True)
                if junit.exists():
                    junit.unlink()  # Stale evidence cannot validate the new child.
                result = subprocess.run([str(client),"-platform","offscreen","-o",str(junit)+",junitxml","-o","-,txt"],
                                        env=environment,cwd=work,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,
                                        timeout=90,check=False)
                (work / "qt.log").write_bytes(result.stdout.replace(password.encode(),b"<redacted>"))
                environment.pop("MMO_QT_GM_PASSWORD",None)
                check(junit.is_file(),"Qt did not publish JUnit")
                junit.write_bytes(junit.read_bytes().replace(password.encode(),b"<redacted>"))
                shutil.copy2(junit,work / "evidence.xml")
                cases = list(ET.parse(junit).getroot().iter("testcase"))
                check(result.returncode == 0,"Qt GM UI child failed")
                check(any(case.get("name") == "chineseGmChatAndPersistence" for case in cases),
                      "Qt did not execute GM pairing case")
                check(not any(case.find(tag) is not None for case in cases for tag in ("failure","error","skipped")),
                      "Qt GM pairing had failures or skipped cases")
            finally:
                if server:
                    server.stop()  # Only this fixture's child is ever stopped.
        stage = "persisted-gold"
        final = gold_rows(database)
        check(final.get(gm_character) == 4321,"GM target gold was not persisted")
        check(final.get(user_character) == initial[user_character],"non-GM command changed gold")
        check(set(final) == set(initial),"unexpected character set after relogin")
        with closing(sqlite3.connect(database)) as connection:
            check(connection.execute("SELECT count(*) FROM accounts").fetchone()[0] == 2,
                  "unexpected account count")
        server_text = (work / "server.log").read_text(encoding="utf-8",errors="replace")
        check('cmd="/money 4321" result=ok' in server_text and 'result=refused:not-gm' in server_text,
              "GM audit evidence missing")
        check(password not in server_text,"server log contains fixture secret")
        summary = {"status":"passed","qt_case":"chineseGmChatAndPersistence",
                   "gm_gold":4321,"normal_gold":final[user_character],"normal_gold_initial":initial[user_character],
                   "gold_oracle":"owned SQLite after real Qt logout/relogin; not wire/UI gold",
                   "accounts":2,"characters":2}
        if args.junit:
            args.junit.resolve().with_suffix(".fixture.json").write_text(json.dumps(summary,indent=2)+"\n",encoding="utf-8")
        print(json.dumps(summary),flush=True)
        success = True
        return 0
    except Exception as error:
        print("FAIL stage=%s type=%s" % (stage,type(error).__name__),file=sys.stderr,flush=True)
        if work:
            print("Fixture retained: " + str(work),file=sys.stderr,flush=True)
        return 1
    finally:
        if server:
            server.stop()
        if success and work:
            shutil.rmtree(work)


if __name__ == "__main__":
    sys.exit(main())
