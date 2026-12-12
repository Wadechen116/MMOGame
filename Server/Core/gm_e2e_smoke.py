#!/usr/bin/env python3
"""GM commands end to end: real MMOGameServer process over loopback TCP + gmctl.

Own SQLite file, ephemeral port and child process only. Accounts are registered on a first server run; the server is
stopped, gmctl provisions the GM extension and grants level 1 offline, the server is restarted with --gm-commands,
and a scripted client types "/money 1000" in chat. Checks: the GM gets a System reply, the watcher gets nothing, a
non-GM is refused, the gold is persisted after logout, and the audit line is in the server log.
"""
import argparse
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tests'))
from durability_smoke import free_port  # noqa: E402
from persistence_smoke import OwnedServer, create, credentials, login, logout, peer  # noqa: E402
from server_smoke import REGISTER, check, packet  # noqa: E402

CHAT_OUT = struct.Struct('<BI32s256s')
CHAT_MSG, CHAT_IN, SYSTEM = 1019, 9, 4
PASSWORD = 'gm-smoke-pass'


def say(client, text):
    client.send(packet(CHAT_IN, struct.pack('<B256sI', 0, text.encode('utf-8'), 0)))


def chats(client, seconds):
    out, deadline = [], time.monotonic() + seconds
    while True:
        try:
            op, body = client.receive(deadline)
        except TimeoutError:
            return out
        if op == CHAT_MSG and len(body) == CHAT_OUT.size:
            ch, sender, name, msg = CHAT_OUT.unpack(body)
            out.append((ch, sender, name.split(b'\0')[0].decode(), msg.split(b'\0')[0].decode()))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--spawn', required=True)
    ap.add_argument('--gmctl', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('--timeout', type=float, default=15)
    a = ap.parse_args()
    work = Path(a.work) / 'gm_e2e'
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    db = work / 'gm.db'
    port = free_port()
    log = open(work / 'server.log', 'w+')
    base = ('--kdf-iterations', '1000', '--monsters', '0', '--seed', '3')

    server = OwnedServer(a.spawn, db, '127.0.0.1', port, a.timeout, log, extra_args=base)
    server.start()
    try:
        for name in ('gmadmin', 'gmwatch'):
            with peer('127.0.0.1', port, a.timeout) as c:
                ok, _, _ = credentials(c, REGISTER, name, PASSWORD)
                check(ok == 1, 'register ' + name)
    finally:
        server.stop()
    account = sqlite3.connect(db).execute('SELECT id FROM accounts WHERE username = ?', ('gmadmin',)).fetchone()[0]
    for args in (['provision'], ['grant', str(account), '1']):
        r = subprocess.run([a.gmctl, *args, '--db', str(db), '--offline'], capture_output=True, text=True)
        check(r.returncode == 0, 'gmctl %s: %s%s' % (args, r.stdout, r.stderr))
    print('PASS gmctl provision + grant (offline)', flush=True)

    bad = subprocess.run([a.spawn, '--db', str(db), '--port', str(port), '--bind', 'localhost', '--gm-commands'],
                         capture_output=True, text=True, timeout=a.timeout)
    check(bad.returncode == 2 and 'invalid IPv4' in bad.stdout, '--bind localhost accepted: %r' % (bad,))
    print('PASS --bind refuses a non-numeric address at startup', flush=True)
    server = OwnedServer(a.spawn, db, '127.0.0.1', port, a.timeout, log,
                         extra_args=base + ('--gm-commands', '--bind', '127.0.0.1'))
    server.start()
    try:
        r = subprocess.run([a.gmctl, 'revoke', str(account), '--db', str(db), '--offline'], capture_output=True, text=True)
        check(r.returncode == 1 and 'Busy' in r.stderr, 'gmctl wrote while a GM server runs: %r' % (r,))
        print('PASS gmctl write refused while the GM server holds the deployment lock', flush=True)
        with peer('127.0.0.1', port, a.timeout) as gm, peer('127.0.0.1', port, a.timeout) as watch:
            login(gm, 'gmadmin', PASSWORD)
            create(gm, 'GmAdmin', 0)
            login(watch, 'gmwatch', PASSWORD)
            create(watch, 'GmWatch', 0)
            chats(gm, 0.3)
            chats(watch, 0.3)
            say(gm, '/money 1000')
            got = chats(gm, 1.5)
            check(any(c == SYSTEM and s == 0 and n == '[GM]' and 'Gold set to 1000' in m for c, s, n, m in got),
                  'GM reply missing: %r' % got)
            seen = chats(watch, 0.5)
            check(not seen, 'command text leaked to another player: %r' % seen)
            print('PASS GM /money 1000 over TCP: System reply to the GM only', flush=True)
            say(watch, '/money 5')
            got = chats(watch, 1.5)
            check(any(c == SYSTEM and m == 'Unknown command' for c, _, _, m in got), 'non-GM reply: %r' % got)
            check(not chats(gm, 0.3), 'non-GM command leaked')
            print('PASS non-GM refused with Unknown command, nothing relayed', flush=True)
            logout(gm)
            logout(watch)
    finally:
        server.stop()
    gold = sqlite3.connect(db).execute("SELECT gold FROM characters WHERE name = 'GmAdmin'").fetchone()[0]
    check(gold == 1000, 'persisted gold %r' % gold)
    log.seek(0)
    text = log.read()
    check('[GM-AUDIT]' in text and 'cmd="/money 1000" result=ok' in text and 'result=refused:not-gm' in text,
          'audit lines missing')
    check(PASSWORD not in text, 'password in server log')
    check(text.count('--gm-commands is ON and the player listener is NOT loopback') == 0, 'loopback GM server warned')
    print('PASS gold persisted after logout; audit lines present; no password logged', flush=True)
    log.close()
    shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
