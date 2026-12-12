#!/usr/bin/env python3
"""GM commands end to end: real MMOGameServer process over loopback TCP + gmctl.

Own SQLite file, ephemeral port and child process only. Accounts are registered on a first server run; the server is
stopped, gmctl provisions the GM extension and grants level 1 offline, the server is restarted with --gm-commands,
and a scripted client types "/money 1000" in chat. Checks: the GM gets a System reply, the watcher gets nothing, a
non-GM is refused, the gold is persisted after logout, and the audit line is in the server log.

Network file systems (WSL /mnt/c 9p/drvfs): the deployment lock refuses them by design. A probe (gmctl show on a scratch
file in the work dir) detects exactly that refusal; then the lock-dependent cases print
"NOT TESTED: <case> (network filesystem)" and the non-lock cases (--bind refusals, WARNING) still run and must pass.
Exit 0 only if those ran. Any other failure still fails. Windows / local file systems: every case runs.
"""
import argparse
import hashlib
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


def query1(db, sql, args=()):
    c = sqlite3.connect(db)  # closed at once: a lingering connection keeps -wal/-shm (gmctl show refuses those)
    try:
        return c.execute(sql, args).fetchone()[0]
    finally:
        c.close()


NETFS_TEXT = 'deployment lock Unsupported: database on a network'
NETFS_SERVER_TEXT = 'cannot hold the shared deployment lock (Unsupported): database on a network'


def netfs_probe(gmctl, work):
    """True only when the deploy lock itself reports the network-filesystem Unsupported status for work."""
    probe = work / 'netfs_probe.db'
    probe.write_bytes(b'')
    try:
        r = subprocess.run([gmctl, 'show', '1', '--db', str(probe)], capture_output=True, text=True)
        return NETFS_TEXT in r.stdout + r.stderr
    finally:
        for f in work.glob('netfs_probe.db*'):
            f.unlink()


def not_tested(case):
    print('NOT TESTED: %s (network filesystem)' % case, flush=True)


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
    ap.add_argument('--locker', help='deploy_lock_tests binary (child mode --hold <db> E|S) for the EX/SHARED-held show cases')
    a = ap.parse_args()
    work = Path(a.work) / 'gm_e2e'
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    db = work / 'gm.db'
    netfs = netfs_probe(a.gmctl, work)
    if netfs:
        print('network filesystem detected by the deploy lock (%s): lock-dependent cases are NOT TESTED here' % work,
              flush=True)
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
    account = query1(db, 'SELECT id FROM accounts WHERE username = ?', ('gmadmin',))
    skipped = False
    for args in (['provision'], ['grant', str(account), '1']):
        r = subprocess.run([a.gmctl, *args, '--db', str(db), '--offline'], capture_output=True, text=True)
        if netfs and r.returncode == 1 and NETFS_TEXT in r.stderr:
            skipped = True
            continue
        check(r.returncode == 0, 'gmctl %s: %s%s' % (args, r.stdout, r.stderr))
    if skipped:
        not_tested('gmctl provision + grant (offline)')
    else:
        print('PASS gmctl provision + grant (offline)', flush=True)

    for addr in ('localhost', '::1', '999.1.1.1'):
        bad = subprocess.run([a.spawn, '--db', str(db), '--port', str(port), '--bind', addr, '--gm-commands'],
                             capture_output=True, text=True, timeout=a.timeout)
        check(bad.returncode == 2 and 'invalid IPv4' in bad.stdout, '--bind %s accepted: %r' % (addr, bad))
    print('PASS --bind refuses localhost, ::1 and 999.1.1.1 at startup (exit 2)', flush=True)

    # --gm-commands on a non-loopback bind prints the WARNING (stdout). Initialize is made to fail AFTER persistence
    # opened (unknown --fixture-drop-item), so no 0.0.0.0 socket is ever opened, and the process-level order is
    # checked: DB ready, then the shared deployment lock released, then exit 2; gmctl gets EX right after.
    r = subprocess.run([a.spawn, '--db', str(db), '--port', str(port), '--bind', '0.0.0.0', '--gm-commands',
                        '--fixture-drop-item', '4000000000', *base], capture_output=True, text=True, timeout=a.timeout)
    out = r.stdout
    check(r.returncode == 2, 'bad fixture start: %r' % (r,))
    check('--gm-commands is ON and the player listener is NOT loopback-only (0.0.0.0)' in out, 'WARNING missing: %r' % out)
    if netfs and NETFS_SERVER_TEXT in out:
        # The WARNING is printed before the lock; the server then refuses to start (exit 2) on this file system.
        print('PASS --gm-commands --bind 0.0.0.0 WARNING (exit 2)', flush=True)
        for case in ('failed start closes the DB before releasing the lock; gmctl EX right after',
                     'gmctl write / show refused (Busy) while a real --gm-commands server runs',
                     'GM /money 1000 over TCP; non-GM refused; gold persisted; audit lines',
                     'gmctl show reads gm_level 1 with every file unchanged',
                     'gmctl show refused while another process holds EX / SHARED'):
            not_tested(case)
        print('SUMMARY: non-lock cases passed (register, --bind refusals, WARNING); lock-dependent cases NOT TESTED '
              '(network filesystem: the deploy lock refuses it by design; Windows is the authority)', flush=True)
        log.close()
        shutil.rmtree(work, ignore_errors=True)
        return 0
    ready, released = out.find('[PERSIST] ready'), out.find('[GM] deployment lock released')
    check(0 <= ready < released, 'lock released before the DB was open/closed: %r' % out)
    r = subprocess.run([a.gmctl, 'provision', '--db', str(db), '--offline'], capture_output=True, text=True)
    check(r.returncode == 0, 'EX not available after the failed start: %r' % (r,))
    print('PASS --gm-commands --bind 0.0.0.0 WARNING; failed start closes the DB before releasing the lock', flush=True)
    server = OwnedServer(a.spawn, db, '127.0.0.1', port, a.timeout, log,
                         extra_args=base + ('--gm-commands', '--bind', '127.0.0.1'))
    server.start()
    try:
        r = subprocess.run([a.gmctl, 'revoke', str(account), '--db', str(db), '--offline'], capture_output=True, text=True)
        check(r.returncode == 1 and 'Busy' in r.stderr, 'gmctl wrote while a GM server runs: %r' % (r,))
        print('PASS gmctl write refused while the GM server holds the deployment lock', flush=True)
        r = subprocess.run([a.gmctl, 'show', str(account), '--db', str(db)], capture_output=True, text=True,
                           timeout=a.timeout)
        check(r.returncode == 1 and 'Busy: a server is using this database; stop it first' in r.stderr,
              'gmctl show while a GM server runs: %r' % (r,))
        print('PASS gmctl show refused (Busy) while a real --gm-commands server runs', flush=True)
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
    gold = query1(db, "SELECT gold FROM characters WHERE name = 'GmAdmin'")
    check(gold == 1000, 'persisted gold %r' % gold)
    log.seek(0)
    text = log.read()
    check('[GM-AUDIT]' in text and 'cmd="/money 1000" result=ok' in text and 'result=refused:not-gm' in text,
          'audit lines missing')
    check(PASSWORD not in text, 'password in server log')
    check(text.count('--gm-commands is ON and the player listener is NOT loopback') == 0, 'loopback GM server warned')
    print('PASS gold persisted after logout; audit lines present; no password logged', flush=True)

    def snap():
        s = []
        for sfx in ('', '-wal', '-shm', '-journal'):
            f = Path(str(db) + sfx)
            s.append((sfx, hashlib.sha256(f.read_bytes()).hexdigest() if f.exists() else None))
        return s
    before = snap()
    r = subprocess.run([a.gmctl, 'show', str(account), '--db', str(db)], capture_output=True, text=True)
    check(r.returncode == 0 and 'gm_level 1' in r.stdout and snap() == before, 'show (provisioned): %r' % (r,))
    print('PASS gmctl show reads gm_level 1 with every file unchanged', flush=True)
    if a.locker:
        # E: another offline tool holds EX. S: a SHARED holder, i.e. what a running --gm-commands server holds.
        for mode, what in (('E', 'EX'), ('S', 'SHARED (as a running GM server)')):
            holder = subprocess.Popen([a.locker, '--hold', str(db), mode], stdout=subprocess.PIPE, text=True)
            try:
                check(holder.stdout.readline().startswith('HELD'), '%s holder did not start' % mode)
                before = snap()
                r = subprocess.run([a.gmctl, 'show', str(account), '--db', str(db)], capture_output=True, text=True,
                                   timeout=a.timeout)
                check(r.returncode == 1 and 'Busy: a server is using this database; stop it first' in r.stderr
                      and snap() == before, 'show under %s: %r' % (mode, r))
            finally:
                holder.kill()
                holder.wait()
            print('PASS gmctl show refused (not blocked) while another process holds %s; files unchanged' % what,
                  flush=True)
    log.close()
    shutil.rmtree(work, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
