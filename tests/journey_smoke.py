#!/usr/bin/env python3
"""Real direct-Map journey: party, normal-HP combat, pickup and persisted relog.

Own SQLite, ephemeral port and child only. Bootstrap accounts and positions are
offline preconditions; the measured journey uses one uninterrupted server run.
The deterministic item fixture is explicit. Gateway, transfer, load and crash
recovery remain separate acceptance work.
"""
import argparse
from contextlib import ExitStack, closing
import json
import math
from pathlib import Path
import shutil
import sqlite3
import struct
import sys
import tempfile
import time

from durability_smoke import free_port
from loot_process_smoke import (SPAWN, DIE, DROP, PICKUP, INVENTORY, barrier,
                                clear, decoded, ground, inventory, prepare, rows,
                                wait_until)
from party_process_smoke import PARTY_VERSION, Player, CHAT, VITALS, VITAL_MEMBER
from persistence_smoke import OwnedServer, create, login, logout, peer
from server_smoke import ENTER, PLAYER_ENTER, MOVED, PLAYER_MOVE, check, packet

EXP = struct.Struct('<III')
DAMAGE = struct.Struct('<IIiBB')


def exercise(server, timeout, identities, checks):
    def passed(label, condition=True):
        check(condition, label)
        checks.append(label)
        print('PASS ' + label, flush=True)

    ids = [identity['id'] for identity in identities[:2]]
    database = server.db_path
    before = rows(database, 'SELECT exp,gold FROM characters WHERE id=?', (ids[0],))[0]
    baseline_inventory = inventory(database, ids)
    with ExitStack() as stack:
        players = [Player(stack.enter_context(peer(server.host, server.port, timeout)))
                   for _ in ids]
        owner, member = players
        for player, identity in zip(players, identities):
            login(player.connection, identity['account'], identity['password'])
            player.alias = create(player.connection, identity['character'], 0)
            player.drain()
            player.capable = True
            player.connection.send(packet(35, struct.pack('<H', PARTY_VERSION)))
            player.drain()
            ready = player.matching(1041)
            check(len(ready) == 1 and struct.unpack('<HBI', ready[0])[:2] == (PARTY_VERSION, 7),
                  'Party v2 negotiation failed')
        def mutually_visible():
            barrier(players)
            return all(any(PLAYER_ENTER.unpack(body)[0] == other.alias for body in player.matching(ENTER))
                       for player, other in [(owner, member), (member, owner)])
        # AOI publishes at the next simulation tick; a heartbeat is not an AOI
        # completion signal. Wait for the actual ENTER on each socket.
        wait_until(mutually_visible, timeout, 'mutual AOI entries not observed')
        passed('both real clients login, select and see each other')
        spawns = [decoded(player, 1009, SPAWN) for player in players]
        check(all(len(values) == 1 for values in spawns), 'missing isolated monster spawn')
        monster = spawns[0][0]
        # A live monster may patrol between the two entries; correlate its
        # identity/template instead of requiring simultaneous coordinates.
        check(all(values[0][:2] == monster[:2] and values[0][4:] == monster[4:]
                  for values in spawns), 'different monster identity/template')
        passed('normal monster starts at template full HP', monster[-2] == monster[-1] > 1)
        result, _ = owner.command(41, 6, struct.pack('<I', 0))
        party = result[3]
        result, _ = owner.command(36, 1, struct.pack('<II', party, member.alias))
        member.drain()
        member.command(37, 2, struct.pack('<IB', result[4], 1))
        barrier(players)
        for player in players:
            player.snapshot(party, owner.alias, [owner.alias, member.alias])
            player.wait_vitals(party, [owner.alias, member.alias])
        passed('party membership and full HP roster agree on both clients')
        clear(players)
        message = b'journey hello'
        owner.connection.send(packet(9, struct.pack('<B256sI', 0, message, 0)))
        def chat_seen():
            barrier(players)
            return all(any(value[1] == owner.alias and value[3].split(b'\0', 1)[0] == message
                           for value in decoded(player, 1019, CHAT)) for player in players)
        wait_until(chat_seen, timeout, 'normal chat did not reach both clients')
        passed('normal chat reaches both clients in the same party journey')
        clear(players)
        position = [59.0, 50.0]
        def moved():
            owner.connection.send(packet(4, struct.pack('<ffB', min(60.9, position[0]+.1), 50, 0)))
            owner.drain()
            samples = [value for value in decoded(owner, MOVED, PLAYER_MOVE) if value[0] == owner.alias]
            if samples:
                position[:] = samples[-1][1:3]
            time.sleep(.04)  # requested speed stays below the production 3 tiles/s cap
            return math.hypot(position[0]-60.9, position[1]-50) < .01
        wait_until(moved, timeout, 'authoritative move not acknowledged')
        passed('real movement leaves the safe zone before combat')
        def hurt_visible():
            barrier(players)
            for body in member.matching(1046):
                _, _, count = VITALS.unpack_from(body)
                for index in range(count):
                    alias, hp, maximum, _, _, _ = VITAL_MEMBER.unpack_from(body, VITALS.size + index*VITAL_MEMBER.size)
                    if alias == owner.alias and 0 < hp < maximum:
                        return True
            return False
        # Observe a real monster hit before killing it, so a later balance
        # change cannot turn this into a race against the monster attack timer.
        wait_until(hurt_visible, timeout, 'combat damage missing from party vitals')
        deadline = time.monotonic() + 30
        next_attack = 0.0
        while not owner.matching(1010):
            check(time.monotonic() < deadline, 'normal HP fight timed out')
            if time.monotonic() >= next_attack:
                owner.connection.send(packet(5, struct.pack('<I', monster[0])))
                next_attack = time.monotonic() + .55
            barrier(players)
            time.sleep(.03)
        def drop_committed():
            barrier(players)
            return all(player.matching(1010) and player.matching(1015) for player in players) and len(ground(database)) == 1
        wait_until(drop_committed, timeout, 'kill/drop not committed')
        hits = [value for value in decoded(owner, 1012, DAMAGE)
                if value[:2] == (owner.alias, monster[0])]
        passed('normal HP monster requires multiple real attacks', len(hits) >= 2 and
               all(0 < value[2] < monster[-1] for value in hits) and sum(value[2] for value in hits) >= monster[-1])
        deaths = [decoded(player, 1010, DIE) for player in players]
        passed('both clients observe the same committed kill', deaths[0] == deaths[1] and len(deaths[0]) == 1)
        death = deaths[0][0]
        passed('kill credits the attacker with positive XP and gold', death[:2] == (monster[0], owner.alias) and death[2] > 0 and death[3] > 0)
        passed('party observer receives the attacker HP decrease after monster damage')
        drops = decoded(owner, 1015, DROP)
        check(len(drops) == 1 and drops[0][1] == 1, 'unexpected deterministic drop')
        drop_wire = drops[0][0]
        clear(players)
        owner.connection.send(packet(10, struct.pack('<I', drop_wire)))
        def picked():
            barrier(players)
            return ground(database)[0][3] == ids[0] and all(player.matching(1016) for player in players)
        wait_until(picked, timeout, 'owner pickup did not commit')
        after_inventory = inventory(database, ids)
        passed('pickup commits exactly one item to the owner',
               tuple(a-b for a, b in zip(after_inventory, baseline_inventory)) == (1, 0) and
               all(decoded(player, 1016, PICKUP) == [(drop_wire, owner.alias)] for player in players))
        logout(owner.connection)
        expected = (before[0]+death[2], before[1]+death[3])
        wait_until(lambda: rows(database, 'SELECT exp,gold FROM characters WHERE id=?', (ids[0],))[0] == expected and
                   inventory(database, ids) == after_inventory, timeout, 'logout XP/gold/inventory did not persist')
        passed('logout preserves combat XP, gold and picked inventory')
        with peer(server.host, server.port, timeout) as connection:
            relogged = Player(connection)
            login(connection, identities[0]['account'], identities[0]['password'])
            relogged.alias = create(connection, identities[0]['character'], 0)
            relogged.drain()
            xp = decoded(relogged, 1014, EXP)
            items = decoded(relogged, 1017, INVENTORY)
            passed('new TCP login restores combat XP on the wire', bool(xp) and xp[-1][0] == expected[0])
            passed('new TCP login restores picked inventory on the wire',
                   sum(value[-1] for value in items if value[1] == 1) == after_inventory[0])
            passed('relog does not duplicate the kill or pickup', len(rows(database, 'SELECT * FROM world_kills')) == 1 and
                   len(ground(database)) == 1 and ground(database)[0][3] == ids[0] and inventory(database, ids) == after_inventory)
            logout(connection)
        logout(member.connection)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--spawn', type=Path, required=True)
    parser.add_argument('--timeout', type=float, default=10)
    parser.add_argument('--work', type=Path)
    parser.add_argument('--report', type=Path)
    args = parser.parse_args()
    check(1 <= args.timeout <= 15, 'timeout must be 1..15')
    executable = args.spawn.resolve(strict=True)
    if args.work:
        args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='mmogame_journey_', dir=args.work))
    checks, server = [], None
    report = {'status': 'failed', 'checks': checks, 'scope': 'direct Map, owned SQLite; normal-HP template; deterministic item-1 drop; no Gateway, transfer, load or recovery acceptance'}
    try:
        with (work/'server.log').open('wb') as log:
            try:
                server = OwnedServer(executable, work/'journey.db', '127.0.0.1', free_port(), args.timeout, log,
                                     extra_args=('--monsters', '1', '--seed', '43', '--fixture-drop-item', '1', '--kdf-iterations', '1000'))
                server.start()
                identities = prepare(server, args.timeout)
                # prepare() stops the child and writes the loot helper's one-HP
                # checkpoint. Invalidate that checkpoint here; the journey
                # requires full template HP on the wire before any attack.
                # Place participants in safety; no kill/reward rows invented.
                with closing(sqlite3.connect(server.db_path)) as database:
                    database.execute('UPDATE world_entities SET hp=0,hp_generation=0')
                    database.execute('UPDATE characters SET x=59,y=50')
                    database.commit()
                server.start()
                exercise(server, args.timeout, identities, checks)
                report['status'] = 'passed'
            finally:
                if server:
                    server.stop()
        shutil.rmtree(work)
        report['ownedChildExited'] = report['scratchRemoved'] = True
        print('PASS direct-Map player journey', flush=True)
        return 0
    except Exception as error:
        report['errorType'] = type(error).__name__
        if isinstance(error, AssertionError):
            report['checkFailure'] = str(error)
        report['retainedFixture'] = str(work)
        print('FAIL journey type=' + type(error).__name__, file=sys.stderr)
        return 1
    finally:
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(report, indent=2)+'\n', encoding='utf-8')


if __name__ == '__main__':
    sys.exit(main())
