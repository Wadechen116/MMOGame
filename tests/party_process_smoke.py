#!/usr/bin/env python3
"""Real same-Map pinned Party v2 wire checks; own SQLite DB, child, and ephemeral port.

This tests membership and routing, not PostgreSQL/HA, cross-Map parties or loot sharing.
"""
import argparse
from contextlib import ExitStack
from pathlib import Path
import struct
import sys
import tempfile
import time
import uuid

from durability_smoke import free_port
from persistence_smoke import OwnedServer, credentials, create, login, logout, peer
from server_smoke import REGISTER, HEARTBEAT, HEARTBEAT_ACK, check, packet

RESULT = struct.Struct('<IBBII')
INVITE = struct.Struct('<II32sII')
SNAPSHOT = struct.Struct('<IIBBI')
MEMBER = struct.Struct('<I32s')
CHAT = struct.Struct('<BI32s256s')
VITALS = struct.Struct('<IBB')
VITAL_MEMBER = struct.Struct('<IiiiiB')
PARTY_VERSION = 2
STAGE = 'arguments'


class Player:
    def __init__(self, connection):
        self.connection = connection
        self.alias = 0
        self.serial = 0
        self.last_command = 0.0
        self.log = []
        self.capable = False
        self.roster = None
        self.last_full = None
        self.vitals_frames = 0

    def record(self, opcode, body):
        check(opcode != 1047, 'production Party v2 received disabled loot v3 state')
        if opcode == 1044:
            check(self.capable and len(body) == 266, 'unexpected party snapshot')
            party, _, count, _, _ = SNAPSHOT.unpack_from(body)
            check(count <= 7, 'snapshot count outside capacity')
            aliases = [MEMBER.unpack_from(body, SNAPSHOT.size + i * MEMBER.size)[0]
                       for i in range(count)]
            self.roster = (party, set(aliases))
            self.last_full = None
        if opcode == 1046:
            check(self.capable and len(body) == 153, 'unexpected Party v2 vitals')
            party, flags, count = VITALS.unpack_from(body)
            check(flags in (0, 1) and count <= 7, 'invalid vitals flags/count')
            check((count > 0 and party != 0) or (count == 0 and party == 0 and flags == 1),
                  'invalid empty/full vitals identity')
            aliases = []
            for i in range(7):
                values = VITAL_MEMBER.unpack_from(body, VITALS.size + i * VITAL_MEMBER.size)
                if i >= count:
                    check(values == (0, 0, 0, 0, 0, 0), 'nonzero unused vitals slot')
                    continue
                alias, hp, maximum, shield, shield_maximum, fields = values
                check(alias != 0 and maximum > 0 and 0 <= hp <= maximum and fields in (0, 1),
                      'invalid HP or member identity')
                check((fields == 0 and shield == shield_maximum == 0) or
                      (fields == 1 and shield_maximum > 0 and 0 <= shield <= shield_maximum),
                      'invalid shield sample')
                aliases.append(alias)
            check(len(set(aliases)) == count, 'duplicate vitals member')
            check(self.roster is not None and party == self.roster[0] and
                  set(aliases) <= self.roster[1], 'vitals outside latest roster')
            if flags == 1:
                check(set(aliases) == self.roster[1], 'full vitals omitted a roster member')
                self.last_full = (party, set(aliases))
            self.vitals_frames += 1
        self.log.append((opcode, body))

    def wait_vitals(self, party, aliases):
        deadline = time.monotonic() + self.connection.timeout
        while self.last_full != (party, set(aliases)):
            opcode, body = self.connection.receive(deadline)
            self.record(opcode, body)

    def drain(self):
        self.connection.send(packet(HEARTBEAT, b'\x01'))
        deadline = time.monotonic() + self.connection.timeout
        while True:
            opcode, body = self.connection.receive(deadline)
            if opcode == HEARTBEAT_ACK:
                check(body == b'\x01', 'heartbeat mismatch')
                return
            self.record(opcode, body)

    def matching(self, opcode):
        return [body for op, body in self.log if op == opcode]

    def command(self, opcode, operation, payload=b'', expected=0):
        # Stay below the production 5/s limiter; this fixture tests membership,
        # while Core regressions exercise the limiter itself.
        remaining = .21 - (time.monotonic() - self.last_command)
        if remaining > 0:
            time.sleep(remaining)
        self.last_command = time.monotonic()
        self.serial += 1
        body = struct.pack('<I', self.serial) + payload
        self.connection.send(packet(opcode, body))
        self.drain()
        results = [RESULT.unpack(b) for b in self.matching(1042) if len(b) == RESULT.size]
        found = [r for r in results if r[0] == self.serial]
        check(len(found) == 1 and found[0][1:3] == (operation, expected),
              'unexpected correlated PartyResult')
        return found[0], body

    def snapshot(self, party, leader, aliases):
        candidates = self.matching(1044)
        check(candidates, 'missing party snapshot')
        body = candidates[-1]
        check(len(body) == 266, 'wrong seven-slot snapshot length')
        pid, lead, count, reason, subject = SNAPSHOT.unpack_from(body)
        check((pid, lead, count) == (party, leader, len(aliases)), 'wrong membership snapshot header')
        members = [MEMBER.unpack_from(body, SNAPSHOT.size + i * MEMBER.size) for i in range(7)]
        check([m[0] for m in members[:count]] == aliases, 'wrong membership join order')
        check(all(m[0] == 0 and m[1] == bytes(32) for m in members[count:]), 'nonzero unused slot')
        check(reason <= 4 and (count == 0 or members[0][0] == lead), 'invalid leader or reason')
        return subject

    def wait_snapshot(self, party, leader, aliases):
        # A close on another socket has no ordering relationship with a local
        # heartbeat. Wait for the actual membership notification instead.
        deadline = time.monotonic() + self.connection.timeout
        while True:
            opcode, body = self.connection.receive(deadline)
            self.record(opcode, body)
            if opcode == 1044:
                return self.snapshot(party, leader, aliases)


def exercise(server, timeout):
    global STAGE
    with ExitStack() as stack:
        players = [Player(stack.enter_context(peer(server.host, server.port, timeout))) for _ in range(9)]
        online = list(players)
        suffix = uuid.uuid4().hex[:8]
        for index, player in enumerate(players):
            username = 'pt%d%s' % (index, suffix)
            password = 'fixture_' + uuid.uuid4().hex[:12]
            check(credentials(player.connection, REGISTER, username, password)[0] == 1, 'registration failed')
            login(player.connection, username, password)
            player.account = (username, password, 'Pc%d%s' % (index, suffix))
            player.alias = create(player.connection, player.account[2], 0)
            player.drain()
        STAGE = 'capabilities'
        # Both non-pinned versions return one Error 400 without enabling Party.
        legacy = players[8]
        for version in (1, 3):
            legacy.log.clear()
            legacy.connection.send(packet(35, struct.pack('<H', version)))
            legacy.drain()
            errors = legacy.matching(1026)
            check(len(errors) == 1 and len(errors[0]) == 132 and
                  struct.unpack_from('<I', errors[0])[0] == 400,
                  'non-pinned version did not return one Error 400')
            check(not any(1041 <= op <= 1047 for op, _ in legacy.log),
                  'non-pinned version enabled party capability')
        for player in players[:8]:
            player.capable = True
            player.connection.send(packet(35, struct.pack('<H', PARTY_VERSION)))
            player.drain()
            ready = player.matching(1041)
            check(len(ready) == 1 and len(ready[0]) == 7, 'missing PartyReady')
            version, capacity, ttl = struct.unpack('<HBI', ready[0])
            check(version == PARTY_VERSION and capacity == 7 and 1 <= ttl <= 600000, 'invalid PartyReady')
            player.snapshot(0, 0, [])
            player.wait_vitals(0, [])

        def barrier():
            for p in online:
                p.drain()

        def clear():
            barrier()
            for p in players:
                p.log.clear()

        a, b = players[:2]
        STAGE = 'solo-and-legacy'
        clear()
        reply, _ = a.command(41, 6, struct.pack('<I', 0))
        party = reply[3]
        check(party != 0, 'solo creation returned zero party')
        a.snapshot(party, a.alias, [a.alias])
        a.wait_vitals(party, [a.alias])
        a.command(41, 6, struct.pack('<I', 0), expected=19)
        a.command(36, 1, struct.pack('<II', party, players[8].alias), expected=1)
        barrier()
        check(not any(1041 <= op <= 1046 for op, _ in players[8].log), 'legacy player received party wire')
        print('PASS solo creation and capability isolation', flush=True)

        STAGE = 'invitations'
        clear()
        reply, original = a.command(36, 1, struct.pack('<II', party, b.alias))
        first_invite = reply[4]
        b.drain()
        check(len(b.matching(1043)) == 1, 'invite missing or duplicated')
        check(INVITE.unpack(b.matching(1043)[0])[0] == first_invite, 'invite ID mismatch')
        # Neither a rejected version nor another successful handshake may
        # erase the cache or high-water mark of a live capable session.
        a.connection.send(packet(35, struct.pack('<H', 3)))
        a.drain()
        errors = a.matching(1026)
        check(len(errors) == 1 and len(errors[0]) == 132 and
              struct.unpack_from('<I', errors[0])[0] == 400,
              'capable session did not reject unsupported version')
        a.connection.send(packet(35, struct.pack('<H', PARTY_VERSION)))
        a.drain()
        a.snapshot(party, a.alias, [a.alias])
        a.connection.send(packet(36, original))
        a.drain()
        replay_results = a.matching(1042)
        check(len(replay_results) == 2 and
              replay_results == [RESULT.pack(*reply), RESULT.pack(*reply)],
              'request replay did not return the exact cached result')
        b.drain()
        check(len(b.matching(1043)) == 1, 'request replay created another invitation')
        b.command(37, 2, struct.pack('<IB', first_invite, 0))
        a.drain()
        check(any(struct.unpack('<IB', v) == (first_invite, 1) for v in a.matching(1045)),
              'decline was not closed to inviter')
        clear()
        a.command(40, 5)
        a.snapshot(party, a.alias, [a.alias])
        reply, _ = a.command(36, 1, struct.pack('<II', party, b.alias))
        second_invite = reply[4]
        check(second_invite != first_invite, 'invitation ID reused')
        b.drain()
        b.command(37, 2, struct.pack('<IB', first_invite, 1), expected=13)
        b.command(37, 2, struct.pack('<IB', second_invite, 1))
        barrier()
        for p in (a, b):
            p.snapshot(party, a.alias, [a.alias, b.alias])
        print('PASS declined invite keeps solo party; stale/replayed invites cannot mutate replacement', flush=True)

        STAGE = 'seven-members'
        for target in players[2:7]:
            reply, _ = a.command(36, 1, struct.pack('<II', party, target.alias))
            target.drain()
            target.command(37, 2, struct.pack('<IB', reply[4], 1))
        barrier()
        aliases = [p.alias for p in players[:7]]
        for p in players[:7]:
            p.snapshot(party, a.alias, aliases)
        for p in players[:7]:
            p.wait_vitals(party, aliases)
        a.command(36, 1, struct.pack('<II', party, players[7].alias), expected=6)
        b.command(39, 4, struct.pack('<II', party, players[2].alias), expected=3)
        b.command(38, 3, struct.pack('<I', party + 1), expected=14)
        print('PASS seven members accepted; eighth, nonleader and stale-party operations refused', flush=True)

        STAGE = 'delegate-kick-and-chat'
        a.command(42, 7, struct.pack('<II', party, b.alias))
        b.command(39, 4, struct.pack('<II', party, players[6].alias))
        barrier()
        current = [b.alias, a.alias] + [p.alias for p in players[2:6]]
        for p in players[:6]:
            p.snapshot(party, b.alias, current)
        players[6].snapshot(0, 0, [])
        clear()
        marker = ('party_' + uuid.uuid4().hex).encode('ascii')
        b.connection.send(packet(9, struct.pack('<B256sI', 2, marker, 0)))
        # Establish that the sender's chat was processed before placing
        # heartbeat barriers on any other connection.
        b.drain()
        barrier()
        for index, player in enumerate(players):
            chats = [CHAT.unpack(v) for v in player.matching(1019) if len(v) == CHAT.size]
            delivered = [v for v in chats if v[3].split(b'\0', 1)[0] == marker]
            check(len(delivered) == (1 if index < 6 else 0), 'party chat leaked or was duplicated/missing')
        print('PASS delegation, kick and member-only chat echo', flush=True)

        STAGE = 'remaining-solo'
        # Everyone except the leader leaves; a sole member must retain the party.
        for player in [a] + players[2:6]:
            player.command(38, 3, struct.pack('<I', party))
        b.drain()
        b.snapshot(party, b.alias, [b.alias])
        b.command(38, 3, struct.pack('<I', party))
        b.snapshot(0, 0, [])
        print('PASS solo party persists; last leave deletes it', flush=True)

        STAGE = 'auto-create-and-delegate-invalidation'
        clear()
        reply, _ = a.command(36, 1, struct.pack('<II', 0, b.alias))
        auto_party, join_invite = reply[3:5]
        check(auto_party != 0 and auto_party != party and join_invite != 0,
              'partyless invitation did not create a fresh party')
        a.snapshot(auto_party, a.alias, [a.alias])
        b.drain()
        check(len(b.matching(1043)) == 1 and
              INVITE.unpack(b.matching(1043)[0])[0] == join_invite,
              'auto-created party invitation was not delivered once')
        b.command(37, 2, struct.pack('<IB', join_invite, 1))
        c, d = players[2:4]
        reply, _ = a.command(36, 1, struct.pack('<II', auto_party, c.alias))
        c.drain()
        c.command(37, 2, struct.pack('<IB', reply[4], 1))
        clear()
        reply, _ = a.command(36, 1, struct.pack('<II', auto_party, d.alias))
        pending_invite = reply[4]
        d.drain()
        check(len(d.matching(1043)) == 1 and
              INVITE.unpack(d.matching(1043)[0])[0] == pending_invite,
              'pre-delegation invitation was not delivered once')
        a.command(42, 7, struct.pack('<II', auto_party, b.alias))
        barrier()
        for member in (a, b, c):
            member.snapshot(auto_party, b.alias, [b.alias, a.alias, c.alias])
        for endpoint in (a, d):
            closed = [struct.unpack('<IB', body) for body in endpoint.matching(1045)]
            check(closed.count((pending_invite, 3)) == 1,
                  'delegation did not close the old leader invitation once')
        d.command(37, 2, struct.pack('<IB', pending_invite, 1), expected=8)
        d.command(40, 5)
        d.snapshot(0, 0, [])
        print('PASS partyless invite auto-creates; delegation invalidates pending invitation', flush=True)

        STAGE = 'leader-logout-handover'
        clear()
        logout(b.connection)
        online.remove(b)
        for member in (a, c):
            check(member.wait_snapshot(auto_party, a.alias, [a.alias, c.alias]) == b.alias,
                  'leader logout snapshot has wrong subject')
        # R-39 Phase 0: the logged-out leader keeps membership AND leadership for the
        # offline grace (the v1 wire only lists online members, so the others see
        # [a, c] exactly as before); a, who looks first, cannot invite.
        a.command(36, 1, struct.pack('<II', auto_party, d.alias), expected=3)
        print('PASS leader logout keeps the party; offline leader still leads (NotLeader for others)', flush=True)

        STAGE = 'leader-reconnect-within-grace'
        clear()
        b2 = Player(stack.enter_context(peer(server.host, server.port, timeout)))
        login(b2.connection, b.account[0], b.account[1])
        b2.alias = create(b2.connection, b.account[2], 0)
        b2.drain()
        b2.capable = True
        b2.connection.send(packet(35, struct.pack('<H', PARTY_VERSION)))
        b2.drain()
        check(b2.snapshot(auto_party, b2.alias, [b2.alias, a.alias, c.alias]) == 0,
              'reconnected leader did not get its party back by Sync')
        for member in (a, c):
            check(member.wait_snapshot(auto_party, b2.alias, [b2.alias, a.alias, c.alias]) == b2.alias,
                  'reconnect snapshot has wrong subject')
        players.append(b2)
        online.append(b2)
        clear()
        logout(b2.connection)
        online.remove(b2)
        for member in (a, c):
            member.wait_snapshot(auto_party, a.alias, [a.alias, c.alias])
        print('PASS leader reconnect within grace: same party, same leader, roster restored', flush=True)

        STAGE = 'leader-disconnect-handover'
        clear()
        a.connection.close()
        online.remove(a)
        check(c.wait_snapshot(auto_party, c.alias, [c.alias]) == a.alias,
              'leader disconnect snapshot has wrong subject')
        # A new Sync proves that the remaining singleton is still usable;
        # the final leave must then delete this party too.
        c.command(40, 5)
        c.snapshot(auto_party, c.alias, [c.alias])
        c.command(38, 3, struct.pack('<I', auto_party))
        c.snapshot(0, 0, [])
        barrier()
        print('PASS leader disconnect preserves singleton; final leave deletes the party', flush=True)
        check(all(p.vitals_frames > 0 for p in players[:8]) and legacy.vitals_frames == 0,
              'vitals capability isolation not exercised')
        print('PASS pinned v2 full vitals, HP/shield bounds, roster correlation and v1/v3 refusal', flush=True)


class PrivateParser(argparse.ArgumentParser):
    def error(self, message):
        self.exit(2, 'ERROR stage=arguments\n')


def main():
    global STAGE
    parser = PrivateParser(description=__doc__)
    parser.add_argument('--spawn', type=Path, required=True)
    parser.add_argument('--timeout', type=float, default=15)
    parser.add_argument('--work', type=Path)
    args = parser.parse_args()
    server = None
    try:
        check(1 <= args.timeout <= 30, 'timeout out of range')
        executable = args.spawn.resolve(strict=True)
        if args.work:
            args.work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='mmogame_party_', dir=args.work) as temporary:
            work = Path(temporary)
            with (work / 'server.log').open('wb') as log:
                try:
                    STAGE = 'server-start'
                    port = free_port()
                    check(port != 19001, 'reserved port selected')
                    server = OwnedServer(executable, work / 'party.db', '127.0.0.1', port,
                                         args.timeout, log, extra_args=('--monsters', '0', '--kdf-iterations', '1000'))
                    server.start()
                    exercise(server, args.timeout)
                finally:
                    if server:
                        server.stop()
        print('PASS pinned Party v2 real TCP/SQLite process acceptance', flush=True)
        return 0
    except Exception as error:
        print('FAIL stage=%s type=%s' % (STAGE, type(error).__name__), file=sys.stderr)
        # Assertions are fixed test labels; raw exception strings may contain private paths.
        if isinstance(error, AssertionError):
            print('CHECK ' + str(error), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
