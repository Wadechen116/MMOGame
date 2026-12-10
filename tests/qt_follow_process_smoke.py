#!/usr/bin/env python3
"""Verify real Qt party following with an owned SQLite server and dynamic port."""
import argparse
from contextlib import closing
import math
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

from durability_smoke import free_port
from persistence_smoke import OwnedServer
from server_smoke import check


class PrivateParser(argparse.ArgumentParser):
    def error(self, message):
        self.exit(2, 'ERROR stage=arguments\n')


def main():
    parser = PrivateParser(description=__doc__)
    parser.add_argument('--spawn', default=os.environ.get('MMO_QT_FOLLOW_SERVER_EXE') or
                        os.environ.get('MMO_QT_PARTY_SERVER_EXE'))
    parser.add_argument('--client', type=Path, required=True)
    parser.add_argument('--work', type=Path)
    parser.add_argument('--junit', type=Path)
    args = parser.parse_args()
    if not args.spawn:
        print('SKIP real Qt Follow process: server executable is not configured', flush=True)
        return 77
    stage = 'arguments'
    server = None
    try:
        executable = Path(args.spawn).resolve(strict=True)
        client = args.client.resolve(strict=True)
        check(executable.is_file() and client.is_file(), 'fixture executables must be files')
        if args.work:
            args.work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='mmogame_qt_follow_', dir=args.work) as temporary:
            work = Path(temporary)
            with (work / 'server.log').open('wb') as log:
                try:
                    stage = 'server-start'
                    port = free_port()
                    check(port != 19001, 'reserved port selected')
                    server = OwnedServer(executable, work / 'follow.db', '127.0.0.1', port, 15, log,
                                         extra_args=('--monsters', '0', '--kdf-iterations', '1000'))
                    server.start()
                    stage = 'qt-follow'
                    environment = os.environ.copy()
                    environment['MMO_QT_FOLLOW_PORT'] = str(port)
                    junit = args.junit.resolve() if args.junit else work / 'qt-follow-process.xml'
                    if args.junit:
                        junit.parent.mkdir(parents=True, exist_ok=True)
                    if junit.exists():
                        junit.unlink()
                    result = subprocess.run([str(client), '-platform', 'offscreen',
                                             '-o', str(junit) + ',junitxml', '-o', '-,txt'],
                                            env=environment, cwd=str(work), timeout=90, check=False)
                    if result.returncode:
                        print('Qt client exit=%d status=0x%08X' %
                              (result.returncode, result.returncode & 0xffffffff), file=sys.stderr, flush=True)
                    check(junit.is_file(), 'Qt did not publish its JUnit result')
                    cases = list(ET.parse(junit).getroot().iter('testcase'))
                    for case in cases:
                        for failure in case.findall('failure') + case.findall('error'):
                            print('Qt assertion: ' + failure.get('message', '')[:500], file=sys.stderr, flush=True)
                    check(result.returncode == 0, 'real Qt follow lifecycle failed')
                    check(any(case.get('name') == 'sameMapFollowLifecycle' for case in cases),
                          'Qt did not run the real follow lifecycle case')
                    check(not any(case.find(tag) is not None for case in cases
                                  for tag in ('failure', 'error', 'skipped')),
                          'Qt follow lifecycle has failures or skipped cases')
                finally:
                    if server:
                        server.stop()
            stage = 'persisted-characters'
            with closing(sqlite3.connect(work / 'follow.db')) as database:
                check(database.execute('SELECT count(*) FROM accounts').fetchone()[0] == 2,
                      'expected exactly two persisted accounts')
                rows = database.execute('SELECT x,y FROM characters').fetchall()
                check(len(rows) == 2, 'expected exactly two persisted characters')
                check(all(math.isfinite(x) and math.isfinite(y) and 0.5 <= x <= 99.5 and
                          0.5 <= y <= 99.5 for x, y in rows), 'persisted positions invalid')
                check(all(x > 50.1 for x, _ in rows), 'both characters must retain their accepted movement')
        print('PASS real Qt Follow: member movement/stop/manual cancel, independent choices, '
              'party leave cleanup and two durable moved characters', flush=True)
        return 0
    except Exception as error:
        print('FAIL stage=%s type=%s' % (stage, type(error).__name__), file=sys.stderr)
        if isinstance(error, AssertionError):
            print('CHECK ' + str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
