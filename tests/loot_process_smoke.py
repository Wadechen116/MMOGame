#!/usr/bin/env python3
"""Legal TCP kill captures permanent loot owner/party eligibility in owned SQLite.

Uses the existing deterministic --fixture-drop-item entry point, not random drop
rate acceptance. Offline setup only places living characters and a one-HP
monster; every ground-item/eligibility row must come from the real CommitKill.
No loot-window override, PostgreSQL, shared database or fixed port is used.
"""

import argparse
from collections import Counter
from contextlib import ExitStack, closing
import json
import math
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile
import time
import uuid

from durability_smoke import free_port
from party_process_smoke import PARTY_VERSION, Player
from persistence_smoke import OwnedServer, credentials, create, login, logout, peer
from server_smoke import REGISTER, MOVED, PLAYER_MOVE, check, packet

DROP = struct.Struct('<II32sBff')
DIE = struct.Struct('<IIII')
PICKUP = struct.Struct('<II')
INVENTORY = struct.Struct('<II32sBBI')
ERROR = struct.Struct('<I128s')
STAGE = 'arguments'
CHECKS = []
DIAGNOSTIC = {}
DIAGNOSTIC_PLAYERS = []
SPAWN = struct.Struct('<IBffHii')


def failure_diagnostic(database, log_path, report_path):
    summary = {'stage': STAGE, **DIAGNOSTIC,
               'packetCounts': [dict(Counter(str(opcode) for opcode, _ in player.log))
                                for player in DIAGNOSTIC_PLAYERS]}
    try:
        summary['entities'] = [list(row[:3]) + [bytes(row[3]).decode('ascii', 'replace'), *row[4:]]
            for row in rows(database, 'SELECT entity_id,generation,alive,state,hp,hp_generation,cx,cy '
                                     'FROM world_entities')]
        summary['kills'] = rows(database, 'SELECT entity_id,generation,killer_character_id FROM world_kills')
        summary['groundItems'] = ground(database)
        logs = log_path.read_bytes()
        summary['serverLogCounts'] = {label: logs.count(token) for label, token in
            [('attack', b'[ATTACK]'), ('killPending', b'pending DB commit'),
             ('worldRefusal', b'refused:'), ('notEligible', b'NotLootEligible')]}
    except Exception as error:
        summary['diagnosticErrorType'] = type(error).__name__
    if report_path:
        target = report_path.with_suffix('.diagnostic.json')
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(json.dumps(summary, indent=2)+'\n', encoding='utf-8')
    print('DIAGNOSTIC ' + json.dumps(summary, separators=(',', ':')), file=sys.stderr, flush=True)


def verify(label, condition):
    check(condition, label)
    CHECKS.append(label)
    print('PASS ' + label, flush=True)


def rows(database, sql, parameters=()):
    with closing(sqlite3.connect(database, timeout=1)) as connection:
        return connection.execute(sql, parameters).fetchall()


def wait_until(probe, timeout, label):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        found = probe()
        if found:
            return found
        time.sleep(.03)
    raise AssertionError(label)


def inventory(database, identities):
    return tuple(rows(database, 'SELECT coalesce(sum(count),0) FROM inventory '
                     'WHERE character_id=? AND item_id=1', (identity,))[0][0]
                 for identity in identities)


def ground(database):
    return rows(database, 'SELECT world_id,entity_id,generation,taken_by,item_id,count,'
                'loot_owner,loot_created_db_ms,loot_owner_until_db_ms,loot_public_at_db_ms '
                'FROM world_ground_items ORDER BY entity_id,generation')


def eligible(database, item):
    return tuple(row[0] for row in rows(database,
        'SELECT character_id FROM world_ground_item_loot WHERE world_id=? AND entity_id=? '
        'AND generation=? ORDER BY character_id', item[:3]))


def db_now(database):
    # Compatible with the Python SQLite version as well as the newer SQLite
    # used by the server. The test never writes or substitutes either clock.
    return rows(database, "SELECT CAST((julianday('now')-2440587.5)*86400000 AS INTEGER)")[0][0]


def decoded(player, opcode, layout):
    bodies = player.matching(opcode)
    check(all(len(body) == layout.size for body in bodies), 'unexpected response length')
    return [layout.unpack(body) for body in bodies]


def barrier(players):
    for player in players:
        player.drain()


def clear(players):
    barrier(players)
    for player in players:
        player.log.clear()


def prepare(server, timeout):
    global STAGE
    STAGE = 'bootstrap-accounts'
    suffix = uuid.uuid4().hex[:8]
    identities = []
    for index in range(3):
        identity = {'account': 'loot%d%s' % (index, suffix),
                    'character': 'Lc%d%s' % (index, suffix),
                    'password': 'fixture_' + uuid.uuid4().hex[:12]}
        with peer(server.host, server.port, timeout) as client:
            check(credentials(client, REGISTER, identity['account'], identity['password'])[0] == 1,
                  'registration failed')
            login(client, identity['account'], identity['password'])
            create(client, identity['character'], 0)
            logout(client)
        identities.append(identity)
    server.stop()
    STAGE = 'offline-preconditions'
    database = server.db_path
    with closing(sqlite3.connect(database, timeout=1)) as connection:
        check(connection.execute('SELECT count(*) FROM world_entities').fetchone()[0] == 1,
              'expected one isolated monster')
        check(connection.execute('SELECT count(*) FROM world_kills').fetchone()[0] == 0 and
              connection.execute('SELECT count(*) FROM world_ground_items').fetchone()[0] == 0 and
              connection.execute('SELECT count(*) FROM world_ground_item_loot').fetchone()[0] == 0,
              'fixture already contains kills or drops')
        for identity in identities:
            result = connection.execute('SELECT id FROM characters WHERE name=?',
                                        (identity['character'],)).fetchall()
            check(len(result) == 1, 'registered character not persisted')
            identity['id'] = result[0][0]
            connection.execute('UPDATE characters SET x=61,y=50,hp=100,mp=50,'
                               'data_version=data_version+1 WHERE id=?', (identity['id'],))
        # Restore reads current HP from the generation-matched checkpoint;
        # clearing it restores spawn-template max HP. Preserve the other state
        # fields, changing only the controlled offline position.
        state = bytes(connection.execute('SELECT state FROM world_entities').fetchone()[0]).split()
        check(len(state) == 5 and state[0] == b'm1', 'unexpected monster state')
        state[2:4] = [b'60.5', b'50']
        connection.execute('UPDATE world_entities SET state=?,hp=1,hp_generation=generation,cx=NULL,cy=NULL',
                           (b' '.join(state),))
        connection.commit()
    verify('offline setup contains no preinserted kill, drop or eligibility row',
           not ground(database) and len({identity['id'] for identity in identities}) == 3)
    return identities


def exercise(server, timeout, identities):
    global STAGE
    database = server.db_path
    ids = [identity['id'] for identity in identities]
    STAGE = 'real-enter'
    # The permanent ids are 1..3 in this new database. Consume more than that
    # many session aliases so the test can detect accidentally storing a session.
    for _ in range(7):
        with peer(server.host, server.port, timeout) as client:
            Player(client).drain()
    with ExitStack() as stack:
        players = [Player(stack.enter_context(peer(server.host, server.port, timeout)))
                   for _ in identities]
        owner, member, later = players
        DIAGNOSTIC_PLAYERS[:] = players
        for player, identity in zip(players, identities):
            login(player.connection, identity['account'], identity['password'])
            player.alias = create(player.connection, identity['character'], 0)
            player.drain()
            player.capable = True
            player.connection.send(packet(35, struct.pack('<H', PARTY_VERSION)))
            player.drain()
            ready = player.matching(1041)
            check(len(ready) == 1 and struct.unpack('<HBI', ready[0])[:2] == (PARTY_VERSION, 7),
                  'pinned Party v2 negotiation failed')
        DIAGNOSTIC['initialSpawns'] = [decoded(player, 1009, SPAWN) for player in players]
        spawns = DIAGNOSTIC['initialSpawns']
        verify('all observers see the same live one-HP monster checkpoint',
               all(len(values) == 1 and values == spawns[0] and values[0][-2] == 1
                   for values in spawns))
        monster_wire = spawns[0][0][0]
        verify('real sessions have different aliases from permanent character identities',
               all(player.alias != identity for player, identity in zip(players, ids)))
        result, _ = owner.command(41, 6, struct.pack('<I', 0))
        party = result[3]
        result, _ = owner.command(36, 1, struct.pack('<II', party, member.alias))
        member.drain()
        member.command(37, 2, struct.pack('<IB', result[4], 1))
        barrier(players)
        for player in (owner, member):
            player.snapshot(party, owner.alias, [owner.alias, member.alias])
        clear(players)
        owner.connection.send(packet(4, struct.pack('<ffB', 60.9, 50, 0)))
        def moved():
            owner.drain()
            return [value for value in decoded(owner, MOVED, PLAYER_MOVE)
                    if value[0] == owner.alias and math.hypot(value[1]-60.9, value[2]-50) < .01]
        wait_until(moved, timeout, 'real authoritative movement was not observed')
        verify('real owner movement is acknowledged before attacking', True)
        clear(players)
        baseline = inventory(database, ids)
        STAGE = 'legal-kill'
        owner.connection.send(packet(5, struct.pack('<I', monster_wire)))
        def committed_drop():
            barrier(players)
            return (all(decoded(player, 1010, DIE) and decoded(player, 1015, DROP) for player in players)
                    and len(ground(database)) == 1)
        wait_until(committed_drop, timeout, 'real kill did not produce committed drop for all observers')
        deaths = [decoded(player, 1010, DIE) for player in players]
        drops = [decoded(player, 1015, DROP) for player in players]
        verify('all observers receive one identical committed death and deterministic item-1 drop',
               all(death == deaths[0] and len(death) == 1 and death[0][:2] == (monster_wire, owner.alias)
                   for death in deaths) and all(drop == drops[0] and len(drop) == 1 and drop[0][1] == 1
                                              for drop in drops))
        drop_wire = drops[0][0][0]
        item = ground(database)[0]
        original_eligible = tuple(sorted(ids[:2]))
        verify('CommitKill stores permanent owner, captured party and unmodified 30s/60s DB windows',
               item[3:7] == (0, 1, 1, ids[0]) and item[7] > 0 and
               item[8]-item[7] == 30000 and item[9]-item[7] == 60000 and
               eligible(database, item) == original_eligible and
               rows(database, 'SELECT killer_character_id FROM world_kills') == [(ids[0],)] and
               inventory(database, ids) == baseline)
        STAGE = 'immutable-eligibility'
        result, _ = owner.command(36, 1, struct.pack('<II', party, later.alias))
        later.drain()
        later.command(37, 2, struct.pack('<IB', result[4], 1))
        barrier(players)
        for player in players:
            player.snapshot(party, owner.alias, [owner.alias, member.alias, later.alias])
        verify('a later real party join cannot mutate the kill-time eligibility snapshot',
               eligible(database, item) == original_eligible and ground(database)[0] == item)
        STAGE = 'owner-window-denial'
        for contender in (member, later):
            clear(players)
            check(db_now(database) + 1000 < item[8], 'owner window expired before denial test')
            contender.connection.send(packet(10, struct.pack('<I', drop_wire)))
            def refused():
                contender.drain()
                return decoded(contender, 1026, ERROR)
            errors = wait_until(refused, timeout, 'contender pickup did not return a refusal')
            barrier(players)
            verify(('captured party member' if contender is member else 'later party joiner') +
                   ' receives store-path 409 without consuming the owned item',
                   errors == [(409, b'Pickup failed'.ljust(128, b'\0'))] and
                   db_now(database) < item[8] and ground(database)[0] == item and
                   eligible(database, item) == original_eligible and inventory(database, ids) == baseline and
                   not any(player.matching(1016) or player.matching(1017) for player in players))
        STAGE = 'owner-pickup'
        clear(players)
        check(db_now(database) + 1000 < item[8], 'owner window expired before owner pickup')
        owner.connection.send(packet(10, struct.pack('<I', drop_wire)))
        def granted():
            barrier(players)
            return all(decoded(player, 1016, PICKUP) for player in players) and ground(database)[0][3] == ids[0]
        wait_until(granted, timeout, 'owner pickup did not commit')
        after = inventory(database, ids)
        verify('only owner gains one item and every observer sees one owner pickup',
               all(decoded(player, 1016, PICKUP) == [(drop_wire, owner.alias)] for player in players) and
               tuple(a-b for a, b in zip(after, baseline)) == (1, 0, 0) and
               len(decoded(owner, 1017, INVENTORY)) == 1 and
               not member.matching(1017) and not later.matching(1017) and
               ground(database)[0][6:] == item[6:] and eligible(database, item) == original_eligible)
        STAGE = 'pickup-replay'
        clear(players)
        for player in players:
            player.connection.send(packet(10, struct.pack('<I', drop_wire)))
        barrier(players)
        verify('replayed pickup cannot grant again or alter the permanent tombstone',
               inventory(database, ids) == after and ground(database)[0][3] == ids[0] and
               ground(database)[0][6:] == item[6:] and eligible(database, item) == original_eligible and
               not any(player.matching(1016) or player.matching(1017) for player in players))
        for player in players:
            logout(player.connection)


class PrivateParser(argparse.ArgumentParser):
    def error(self, message):
        self.exit(2, 'ERROR stage=arguments\n')


def main():
    global STAGE
    parser = PrivateParser(description=__doc__)
    parser.add_argument('--spawn', type=Path, required=True)
    parser.add_argument('--timeout', type=float, default=10)
    parser.add_argument('--work', type=Path)
    parser.add_argument('--report', type=Path)
    args = parser.parse_args()
    started = time.monotonic()
    server = None
    try:
        check(1 <= args.timeout <= 20, 'timeout out of range')
        executable = args.spawn.resolve(strict=True)
        if args.work:
            args.work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='mmogame_loot_', dir=args.work) as temporary:
            work = Path(temporary)
            log_path = work / 'server.log'
            with log_path.open('wb') as log:
                try:
                    STAGE = 'server-start'
                    port = free_port()
                    check(port != 19001, 'reserved port selected')
                    server = OwnedServer(executable, work / 'loot.db', '127.0.0.1', port, args.timeout, log,
                        extra_args=('--monsters', '1', '--seed', '43', '--fixture-drop-item', '1', '--verbose',
                                    '--kdf-iterations', '1000'))
                    server.start()
                    identities = prepare(server, args.timeout)
                    server.start()
                    exercise(server, args.timeout, identities)
                except Exception:
                    if server:
                        server.stop()
                    failure_diagnostic(work / 'loot.db', log_path, args.report)
                    raise
                finally:
                    if server:
                        server.stop()
            STAGE = 'store-refusal-evidence'
            # Own child log is inspected privately, never printed. This excludes
            # a generic Busy/full-inventory 409 from passing the ownership test.
            refused = log_path.read_bytes().count(b'refused: NotLootEligible')
            verify('both denials are explicitly NotLootEligible in the owned store reply path', refused == 2)
        report = {'status': 'passed', 'checks': CHECKS,
                  'elapsedSeconds': round(time.monotonic()-started, 3),
                  'dropFixture': 'existing deterministic item-1 CommitKill fixture',
                  'windowMs': {'owner': 30000, 'public': 60000},
                  'scope': 'owned SQLite real TCP; no PostgreSQL or random drop-rate acceptance'}
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(report, indent=2)+'\n', encoding='utf-8')
        print('PASS real TCP permanent loot ownership and immutable party snapshot', flush=True)
        return 0
    except Exception as error:
        print('FAIL stage=%s type=%s' % (STAGE, type(error).__name__), file=sys.stderr)
        if isinstance(error, AssertionError):
            print('CHECK ' + str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
