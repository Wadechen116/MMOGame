#!/usr/bin/env python3
"""Blueprint 14.4 #20 (subset) acceptance: two Gateway entries, ONE authoritative Map.

Windows loopback only. Topology owned by this harness: one Registry (node1),
one PG-backed Map (node2, map 701, region 1:701:1), two independently admitted
Gateways (node3, node4), each with a TLS player frontend and route preface,
both upstreaming over mTLS/RouteOpen to the same Map listener. Two real
wire-protocol players enter through different Gateways.

Checks:
  (a) shared monster: identical HP after each hit (Motion v1 CombatEvent.targetHp),
      identical committed death, identical respawn (Motion v1 MonsterSpawn) on both
      entries, backed by the durable world_entities generation/alive rows.
  (b) simultaneous pickup of one ground item: exactly one ItemPickup winner, the
      DB shows the item in exactly one inventory and one taken_by tombstone.
  (c) replay: the killer resends Attack/Pickup on its live stream, then
      reconnects through the OTHER Gateway and resends them again (while the
      killed life is still dead); the loser resends Pickup. Exp, gold, items
      must not be granted again on the wire or in the DB.

Credentials come only from the inherited libpq environment (see the runner
.bat); never print conninfo, commands or raw logs. Run with tests/ on PYTHONPATH.
"""
import argparse
from contextlib import ExitStack
import json
import math
import os
from pathlib import Path
import socket
import ssl
import struct
import sys
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))

from pace_motion_pickup import approach as approach_pickup
from same_tick_pose import carried_monster_ticks  # noqa: E402
from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments  # noqa: E402
from pg_multi_process_smoke import free_port, wait_for, character, entities, drops, kills  # noqa: E402
from registry_bootstrap_smoke import Child, run_checked  # noqa: E402
from server_smoke import Peer, check, listening, packet, text32, MOVED, PLAYER_MOVE  # noqa: E402
from persistence_smoke import credentials, login, create  # noqa: E402
from server_smoke import REGISTER  # noqa: E402

MAP_ID = 701
FIXTURE_RESPAWN_MS = 15000  # R-30 fixture-only monster respawn window (Server --fixture-monster-respawn-ms)
MONSTER_WIRE = 1
DB_NOW = "(extract(epoch FROM clock_timestamp())*1000)::bigint"

ATTACK, PICKUP, HEARTBEAT, LOGOUT, MOTION_CAPS = 5, 10, 19, 20, 26
MONSTER_SPAWN, MONSTER_DIE, DAMAGE, EXP_UPDATE = 1009, 1010, 1012, 1014
ITEM_DROP, ITEM_PICKUP, INVENTORY, ERROR, HEARTBEAT_ACK = 1015, 1016, 1017, 1026, 1027
MOTION_READY, COMBAT_EVENT = 1030, 1034

SPAWN = struct.Struct("<IBffHii")
DIE = struct.Struct("<IIII")
DROP = struct.Struct("<II32sBff")
COMBAT = struct.Struct("<IIIiBi")
SELECTION = struct.Struct("<4sHHQIQI")
ROUTE_RESULT = struct.Struct("<4sHHI")

RESULTS = []
STAGE = "init"


def stage(name):
    global STAGE
    STAGE = name
    print("STAGE %s t=%.2f" % (name, time.monotonic()), flush=True)


def verify(label, condition, detail=""):
    RESULTS.append((label, bool(condition)))
    print(("PASS " if condition else "FAIL ") + label + ((" :: " + detail) if detail else ""), flush=True)
    check(condition, label)


def _exact(sock, size, deadline):
    out = bytearray()
    while len(out) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("Gateway route result deadline")
        sock.settimeout(remaining)
        chunk = sock.recv(size - len(out))
        if not chunk:
            raise EOFError("Gateway closed during route selection")
        out.extend(chunk)
    return bytes(out)


class EntryPeer(Peer):
    """A real player connection: TLS to one Gateway frontend + route preface to 1:701:1."""

    def __init__(self, port, ca, frontend_name, timeout):
        self.timeout = timeout
        self.buffer = bytearray()
        context = ssl.create_default_context(cafile=str(ca))
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("Gateway route unavailable")
            raw = socket.create_connection(("127.0.0.1", port), timeout=remaining)
            try:
                self.socket = context.wrap_socket(raw, server_hostname=frontend_name)
                self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.socket.sendall(SELECTION.pack(b"MMRG", 1, 0, 1, MAP_ID, 1, 0))
                magic, version, status, delay = ROUTE_RESULT.unpack(_exact(self.socket, 12, deadline))
                check(magic == b"MMRR" and version == 1, "invalid Gateway route result")
                if status == 0:
                    self.release_hello()
                    return
                check(status in (1, 2, 4) and delay <= 60000, "Gateway refused the Map701 destination")
            except BaseException:
                raw.close()
                if hasattr(self, "socket"):
                    self.socket.close()
                raise
            self.socket.close()
            time.sleep(min(max(delay / 1000, .05), max(0, deadline - time.monotonic())))


class Player:
    def __init__(self, label, port, ca, frontend_name, timeout):
        self.label = label
        self.client = EntryPeer(port, ca, frontend_name, timeout)
        self.timeout = timeout
        self.log = []          # every (opcode, body) observed since the last mark
        self.session = None
        self.position = None

    def drain(self):
        """Heartbeat barrier: everything the server queued before it is in self.log."""
        self.client.send(packet(HEARTBEAT, b"\1"))
        deadline = time.monotonic() + self.timeout
        while True:
            opcode, body = self.client.receive(deadline)
            if opcode == HEARTBEAT_ACK and body == b"\1":
                return
            self.log.append((opcode, body))

    def take(self):
        seen, self.log = self.log, []
        return seen

    def enter(self, identity):
        login(self.client, identity["account"], identity["password"])
        self.session = create(self.client, identity["character"], 0)
        deadline = time.monotonic() + self.timeout
        while True:
            opcode, body = self.client.receive(deadline)
            self.log.append((opcode, body))
            if opcode == MOVED and len(body) == PLAYER_MOVE.size and PLAYER_MOVE.unpack(body)[0] == self.session:
                self.position = PLAYER_MOVE.unpack(body)[1:3]
                break
        self.client.send(packet(MOTION_CAPS, struct.pack("<H", 1)))
        while True:
            opcode, body = self.client.receive(deadline)
            self.log.append((opcode, body))
            if opcode == MOTION_READY:
                check(len(body) == 12 and struct.unpack_from("<H", body)[0] == 1, "Motion v1 was not accepted")
                break
        self.drain()
        return self.session

    def logout(self):
        self.client.send(packet(LOGOUT))
        self.client.expect_closed()
        self.client.close()

    def close(self):
        try:
            self.client.close()
        except OSError:
            pass


def of(log, opcode, layout=None):
    return [layout.unpack(b) if layout else b for o, b in log if o == opcode and (layout is None or len(b) == layout.size)]


def names(prefix):
    suffix = uuid.uuid4().hex[:8]
    return {"account": prefix + "a" + suffix, "password": "pw_" + uuid.uuid4().hex[:16],
            "character": prefix + "c" + suffix}


def exercise(args, db, work):
    started = time.monotonic()
    stage("fixture-certificates")
    tls = work / "tls"
    tls.mkdir()
    run_checked([str(args.fixture), str(tls), "--nodes", "4"], args.timeout)

    def mmoctl(*parts):
        run_checked([str(args.mmoctl)] + [str(p) for p in parts], args.timeout)

    stage("operator-admission")
    for node, role, boot in ((2, "map", 200), (3, "gateway", 300), (4, "gateway", 400)):
        mmoctl("policy", "--db", db.db_url, "--node", node, "--role", role, "--enabled", "true")
        mmoctl("admit", "--db", db.db_url, "--node", node, "--role", role, "--boot", boot,
               "--grant-id", node, "--expected-epoch", 0, "--ttl-ms", 60000)

    ports = set()
    while len(ports) < 4:
        chosen = free_port()
        if chosen != 19001:
            ports.add(chosen)
    registry_port, map_port, gate_a, gate_b = sorted(ports)

    def node_tls(node, prefix):
        return [prefix + "ca", str(tls / "ca.crt"), prefix + "cert", str(tls / ("node%d.crt" % node)),
                prefix + "key", str(tls / ("node%d.key" % node))]

    registry_cmd = [str(args.registry), "--db", db.db_url, "--listen", "127.0.0.1", "--port", str(registry_port),
                    "--node-id", "1", "--boot-id", "100", "--peer", "2:Map", "--peer", "3:Gateway", "--peer", "4:Gateway",
                    "--max-workers", "8", "--max-requests", "4096", "--timeout-ms", "1000"] + node_tls(1, "--")

    def map_cmd(boot):
        return [str(args.spawn), "--db", db.db_url, "--port", str(map_port), "--node-id", "2", "--boot-id", str(boot),
                "--map-id", str(MAP_ID), "--monsters", "1", "--seed", "43", "--fixture-drop-item", "1",
                # R-30 fixture-only: hold the killed life for 15 s (product default RESPAWN_TIME_MS 5 s) so that the
                # dead-life checks c1..c3 never race the respawn on a slow host. a-respawn still waits within --timeout.
                "--fixture-monster-respawn-ms", str(FIXTURE_RESPAWN_MS),
                "--kdf-iterations", "1000", "--advertise-ip", "127.0.0.1", "--registry-wait-ms", "5000",
                "--registry", "127.0.0.1:%d" % registry_port, "--registry-node-id", "1",
                "--gateway-peer", "3@300", "--gateway-peer", "4@400"] + node_tls(2, "--registry-") + node_tls(2, "--gateway-") + \
            (["--verbose"] if os.environ.get("ACCEPT_MAP_VERBOSE") else [])

    def gateway_cmd(node, boot, port):
        return [str(args.gateway), "--listen", "127.0.0.1", "--port", str(port), "--advertise-ip", "127.0.0.1",
                "--node-id", str(node), "--boot-id", str(boot), "--registry", "127.0.0.1:%d" % registry_port,
                "--registry-node-id", "1", "--world-id", "1", "--map-id", str(MAP_ID), "--region-id", "1",
                "--allow-upstream", "2@127.0.0.1:%d" % map_port, "--route-preface", "--allow-region", "1:%d:1" % MAP_ID,
                "--frontend-cert", str(tls / ("node%d.crt" % node)), "--frontend-key", str(tls / ("node%d.key" % node)),
                "--connect-timeout-ms", "5000"] + node_tls(node, "--registry-") + node_tls(node, "--upstream-")

    def proof_ready(boot, epoch):
        return db.scalar("SELECT count(*) FROM region_ready_proof p JOIN world_regions r USING(world_id,map_id,region_id) "
                         "JOIN registry_nodes n ON n.node_id=p.owner_node WHERE p.world_id=1 AND p.map_id=%d AND p.region_id=1 "
                         "AND p.owner_node=2 AND p.owner_boot=%d AND r.owner_boot=%d AND p.owner_epoch=r.epoch "
                         "AND n.active_boot=%d AND n.registration_epoch=%d AND p.expires_db_ms>" % (MAP_ID, boot, boot, boot, epoch)
                         + DB_NOW + " AND r.lease_expires_ms>" + DB_NOW) == "1"

    entries = {"A": (gate_a, "node3.mmo.internal"), "B": (gate_b, "node4.mmo.internal")}

    def connect(which):
        port, name = entries[which]
        return Player(which, port, tls / "ca.crt", name, args.timeout)

    def entry_forwards(which):
        try:
            p = connect(which)
        except (OSError, EOFError, TimeoutError, AssertionError, ssl.SSLError):
            return False
        try:
            p.client.send(packet(HEARTBEAT, b"\1"))
            return p.client.wait(HEARTBEAT_ACK) == b"\1"
        except (OSError, EOFError, TimeoutError, AssertionError):
            return False
        finally:
            p.close()

    with ExitStack() as stack:
        players = []

        def start(cmd, label, port):
            stage(label)
            check(not listening("127.0.0.1", port), "chosen port became occupied")
            child = stack.enter_context(Child(cmd, work, label, args.timeout))
            wait_for(lambda: child.live() and listening("127.0.0.1", port), args.timeout, label + " listener")
            return child

        registry = start(registry_cmd, "registry", registry_port)
        owner = start(map_cmd(200), "map200", map_port)
        wait_for(lambda: owner.live() and proof_ready(200, 1), args.timeout, "Map200 ready proof")
        gw3 = start(gateway_cmd(3, 300, gate_a), "gateway3", gate_a)
        gw4 = start(gateway_cmd(4, 400, gate_b), "gateway4", gate_b)
        stage("gateways-forward")
        wait_for(lambda: gw3.live() and entry_forwards("A"), args.timeout, "entry A forwards to Map")
        wait_for(lambda: gw4.live() and entry_forwards("B"), args.timeout, "entry B forwards to Map")
        verify("topology: two admitted Gateways (node3/300, node4/400) forward TLS+preface players to one Map",
               db.scalar("SELECT count(*) FROM registry_nodes WHERE (node_id=3 AND active_boot=300) OR "
                         "(node_id=4 AND active_boot=400)") == "2")

        stage("register-through-both-entries")
        ident = [names("x"), names("y")]
        for which, identity in zip("AB", ident):
            p = connect(which)
            try:
                check(credentials(p.client, REGISTER, identity["account"], identity["password"])[0] == 1, "registration failed")
                login(p.client, identity["account"], identity["password"])
                create(p.client, identity["character"], 0)
                p.logout()
            finally:
                p.close()

        stage("offline-fixture-prep")
        owner.stop()
        ids = [int(character(db, i["character"])[0]) for i in ident]
        check(len(set(ids)) == 2, "two entries mapped to one character")
        # Attacker (P0): level 1, no weapon so the slime needs several hits (observable HP).
        # Contender (P1): same spot. Monster placed next to both. Real wire combat decides everything else.
        for cid, level in zip(ids, (1, 10)):
            db.execute(("UPDATE characters SET level=%d," % level) + "exp=0,gold=0,hp=100,mp=50,x=61,y=50,data_version=data_version+1 "
                       "WHERE id=%d" % cid)
        # Also clear the v11 position checkpoint, which otherwise overrides the state position on restore.
        db.execute("UPDATE world_entities SET state=convert_to('m1 0 60.5 50 50','UTF8'),cx=NULL,cy=NULL WHERE world_id=1 AND map_id=%d "
                   "AND region_id=1 AND entity_id=%d" % (MAP_ID, (MAP_ID << 32) | MONSTER_WIRE))
        mmoctl("admit", "--db", db.db_url, "--node", 2, "--role", "map", "--boot", 201, "--grant-id", 20,
               "--expected-epoch", 1, "--ttl-ms", 60000)
        owner = start(map_cmd(201), "map201", map_port)
        wait_for(lambda: owner.live() and proof_ready(201, 2), args.timeout, "Map201 ready proof")
        stage("gateways-reroute")
        wait_for(lambda: entry_forwards("A"), args.timeout, "entry A forwards to Map201")
        wait_for(lambda: entry_forwards("B"), args.timeout, "entry B forwards to Map201")

        def econ(i):
            row = character(db, ident[i]["character"])
            return int(row[3]), int(row[4])

        def inv(cid):
            return int(db.scalar("SELECT coalesce(sum(count),0) FROM inventory WHERE character_id=%d AND item_id=1" % cid))

        base_econ = [econ(0), econ(1)]
        base_inv = [inv(c) for c in ids]

        # ------------------------------------------------------------- (a)
        stage("a-enter")
        # Registered after every child context, so on unwind players close first, then Gateways, Map, Registry.
        stack.callback(lambda: [p.close() for p in players])
        p0 = connect("A")
        players.append(p0)
        p1 = connect("B")
        players.append(p1)
        s0, s1 = p0.enter(ident[0]), p1.enter(ident[1])
        entry_logs = [p.take() for p in (p0, p1)]
        print("DIAG entry opcodes " + str([sorted(set(o for o, _ in l)) for l in entry_logs]) +
              " entities=" + str([(r[1], r[3], r[4]) for r in entities(db, MAP_ID)]), flush=True)
        spawns = [of(l, MONSTER_SPAWN, SPAWN) for l in entry_logs]
        spawns = [[s for s in sp if s[0] == MONSTER_WIRE] for sp in spawns]
        # R-30: the two entries enter one after the other while the monster AI moves, so the entry-time Spawn poses
        # are taken at different server ticks. Identity fields stay exact; the pose is compared only at common
        # server ticks of both entries' WorldSnapshot (1032) streams, and at least one common tick is required.
        verify("a1 both entries see monster 1 with identical id/type/level/hp/maxHp at entry, finite position",
               spawns[0] and spawns[1] and all(math.isfinite(sp[-1][2]) and math.isfinite(sp[-1][3]) for sp in spawns)
               and len({(s[0], s[1], s[4], s[5], s[6]) for s in (spawns[0][-1], spawns[1][-1])}) == 1,
               "spawn=%s" % ([sp[-1:] for sp in spawns],))
        motion = [list(l) for l in entry_logs]
        pose_deadline = time.monotonic() + args.timeout
        common = []
        while time.monotonic() < pose_deadline:
            for k, p in enumerate((p0, p1)):
                p.drain()
                motion[k] += p.take()
            common = carried_monster_ticks(motion[0], motion[1], MONSTER_WIRE)  # raises on a pose mismatch
            if common:
                break
            time.sleep(0.05)
        verify("a1p monster pose (qx, qy, dir, state) is identical on both entries at every compared server tick (carried delta state)",
               bool(common), "common_ticks=%d first=%s" % (len(common), common[:1]))
        start_hp, max_hp = spawns[0][-1][5], spawns[0][-1][6]
        verify("a1b the shared world has exactly one monster entity and one character lease each on Map node2/boot201",
               len(entities(db, MAP_ID)) == 1 and db.scalar(
                   "SELECT count(*) FROM character_leases WHERE character_id IN (%d,%d) AND owner_node=2 AND owner_boot=201 "
                   "AND expires_db_ms>%s" % (ids[0], ids[1], DB_NOW)) == "2")

        stage("a-combat")
        events = [[], []]
        died = [None, None]
        deadline = time.monotonic() + args.timeout
        next_attack = 0.0
        attacks = 0
        committed_at = None
        while time.monotonic() < deadline and not all(died):
            # Stop attacking once the DB holds the kill (never hit the next life); then give the
            # committed MonsterDie a bounded window to reach both entries.
            if committed_at is None and len(kills(db, MAP_ID)) >= 1:
                committed_at = time.monotonic()
            if committed_at is not None and time.monotonic() - committed_at > 3.0:
                break
            if committed_at is None and died[0] is None and time.monotonic() >= next_attack:
                p0.client.send(packet(ATTACK, struct.pack("<I", MONSTER_WIRE)))
                attacks += 1
                next_attack = time.monotonic() + 0.55
            for k, p in enumerate((p0, p1)):
                p.drain()
                for o, b in p.take():
                    if o == COMBAT_EVENT and len(b) == COMBAT.size and COMBAT.unpack(b)[2] == MONSTER_WIRE and COMBAT.unpack(b)[1] == s0:
                        events[k].append(COMBAT.unpack(b))
                    elif o == MONSTER_DIE and len(b) == DIE.size and DIE.unpack(b)[0] == MONSTER_WIRE:
                        died[k] = DIE.unpack(b)
                    elif o == ITEM_DROP and len(b) == DROP.size:
                        events[k].append(("drop",) + DROP.unpack(b))
            time.sleep(0.05)
        hits = [[e for e in ev if e[0] != "drop"] for ev in events]
        verify("a2 at least two hits were needed (HP observable between hits)", len(hits[0]) >= 2,
               "hits=%d attacks_sent=%d" % (len(hits[0]), attacks))
        first = hits[0][0]
        # CombatEvent.damage is the RAW (pre-mitigation) value: GameServer.h ExecuteAttack emits `damage`, while
        # GameData.h DamageMonster subtracts max(1, raw - defense/2). Slime: spawn table hp 50, defense 2.
        # Fixture guarantee: level-1 attacker, attack 10, max raw = 10 * crit 2.0 * 1.1 = 22 -> net <= 21 < 50.
        SLIME_DEFENSE = 2
        check(int(10 * 2.0 * 1.1) - SLIME_DEFENSE // 2 < start_hp, "fixture would allow a one-hit kill")
        expected, hp = [], start_hp
        for h in hits[0]:
            hp = max(0, hp - max(1, h[3] - SLIME_DEFENSE // 2))
            expected.append(hp)
        verify("a3 HP after the first hit is identical on both entries and equals spawnHp - max(1, raw - def/2)",
               hits[1] and hits[1][0] == first and first[1] == s0 and first[5] == expected[0],
               "spawnHp=%d rawDamage=%d hpAfter=%d" % (start_hp, first[3], first[5]))
        verify("a3b every targetHp matches the net-damage model (spawnHp, def 2)",
               [h[5] for h in hits[0]] == expected, "expected=%s actual=%s raw=%s ticks=%s" % (expected, [h[5] for h in hits[0]], [h[3] for h in hits[0]], [h[0] for h in hits[0]]))
        verify("a4 every hit (attacker, damage, targetHp, tick) is identical on both entries",
               hits[0] == hits[1] and [h[5] for h in hits[0]] == sorted([h[5] for h in hits[0]], reverse=True),
               "hp sequence=%s" % [h[5] for h in hits[0]])
        verify("a5 both entries see the same committed death (monster, killer, exp, gold)",
               died[0] is not None and died[0] == died[1] and died[0][1] == s0,
               "die=%s db_kills=%d (MonsterDie missing on a Motion v1 entry although the kill is committed)"
               % (died, len(kills(db, MAP_ID))))
        ent = entities(db, MAP_ID)
        verify("a6 DB: life generation 1 is dead with final HP 0 and exactly one world_kills row",
               len(ent) == 1 and ent[0][1] == "1" and ent[0][3] == "f" and ent[0][4].split()[-1] == "0"
               and len(kills(db, MAP_ID)) == 1)
        exp_reward, gold_reward = died[0][2], died[0][3]
        wait_for(lambda: econ(0) == (base_econ[0][0] + exp_reward, base_econ[0][1] + gold_reward), args.timeout,
                 "durable kill reward")
        verify("a7 DB: killer got exactly one reward (exp+%d gold+%d), contender none" % (exp_reward, gold_reward),
               econ(0) == (base_econ[0][0] + exp_reward, base_econ[0][1] + gold_reward) and econ(1) == base_econ[1])
        # R-30: the respawn timer starts at the server's kill (first DB sight of it), not after the reward checks.
        death_time = committed_at if committed_at is not None else time.monotonic()
        print("DIAG death_time=%.2f" % death_time, flush=True)

        # ------------------------------------------------------------- (b)
        stage("b-drop")
        dropped = [[e[1:] for e in ev if e[0] == "drop"] for ev in events]

        def both_saw_drop():
            for k, p in enumerate((p0, p1)):
                p.drain()
                dropped[k] += [DROP.unpack(b) for o, b in p.take() if o == ITEM_DROP and len(b) == DROP.size]
            return dropped[0] and dropped[1]
        wait_for(both_saw_drop, args.timeout, "drop on both entries")
        verify("b1 both entries see the same ground item (entity id, item 1, position)",
               dropped[0][0] == dropped[1][0] and dropped[0][0][1] == 1 and len(drops(db, MAP_ID)) == 1)
        drop_wire = dropped[0][0][0]
        stage("b-approach-actual-drop")
        drop_position = dropped[0][0][-2:]
        if args.pickup_retreat > 0:
            # R-30 far-drop control (opt-in): each peer first walks AWAY from the actual drop with acknowledged
            # Motion27 steps, so the approach below must start outside product pickup reach (ATTACK_RANGE 2.0) and
            # really run. The drop, the reach and every oracle are unchanged.
            for player in (p0,p1):
                px,py = player.position
                dx,dy = px-drop_position[0],py-drop_position[1]
                norm = math.hypot(dx,dy) or 1.0
                if norm < 1e-3:
                    dx,dy = 1.0,0.0
                far = (drop_position[0]+dx/norm*(args.pickup_retreat+1.0),drop_position[1]+dy/norm*(args.pickup_retreat+1.0))
                seq0 = getattr(player,'fixtureMoveSeq',0)
                player.position = approach_pickup(player,player.position,far,args.timeout)
                print("DIAG retreat player=%s steps=%d" % (player.label,getattr(player,'fixtureMoveSeq',0)-seq0),flush=True)
        approach_stats = []
        for player in (p0,p1):
            px,py = player.position
            d2 = (px-drop_position[0])**2+(py-drop_position[1])**2
            seq0 = getattr(player,'fixtureMoveSeq',0)
            player.position = approach_pickup(player,player.position,drop_position,args.timeout)
            steps = getattr(player,'fixtureMoveSeq',0)-seq0
            qx,qy = player.position
            approach_stats.append((d2,steps))
            print("DIAG pickup player=%s squared=%.6f approach_steps=%d final_squared=%.6f" %
                  (player.label,d2,steps,(qx-drop_position[0])**2+(qy-drop_position[1])**2),flush=True)
        if args.pickup_retreat > 0:
            verify("b0 far-drop control: both peers started outside pickup reach (2.0) and walked in with acked Motion27",
                   all(d2 > 4.0 and steps > 0 for d2,steps in approach_stats), "stats=%s" % approach_stats)
        prior_pickup_logs = []
        for player in (p0,p1):
            player.drain()
            prior_pickup_logs.append(player.take())
        stage("b-race")
        # Both pickups are written before either reply is read.
        p0.client.send(packet(PICKUP, struct.pack("<I", drop_wire)))
        p1.client.send(packet(PICKUP, struct.pack("<I", drop_wire)))
        race = [list(prior_pickup_logs[0]), list(prior_pickup_logs[1])]
        def pickup_committed():
            return db.scalar("SELECT count(*) FROM world_ground_items WHERE world_id=1 AND map_id=%d AND taken_by>0"
                             % MAP_ID) == "1"
        def committed_or_safe_retry():
            if pickup_committed():
                return True
            for k,player in enumerate((p0,p1)):
                player.drain()
                fresh = player.take()
                race[k] += fresh
                safe = any(o == ERROR and len(b)>=5 and struct.unpack_from("<I",b)[0]==409 and
                           b[4:].split(b"\0",1)[0] in (b"Busy: try again",b"Busy: a reward is being committed, try again")
                           for o,b in fresh)
                if safe:
                    busy_seen[k] += 1
                if safe and not pickup_committed():
                    retries[k] += 1
                    player.client.send(packet(PICKUP,struct.pack("<I",drop_wire)))
            return pickup_committed()
        busy_seen, retries = [0,0], [0,0]
        wait_for(committed_or_safe_retry,args.timeout,"one committed pickup")
        print("DIAG b-race busy_refusals=%s retries=%s" % (busy_seen,retries),flush=True)

        def replies():
            for k, p in enumerate((p0, p1)):
                p.drain()
                race[k] += p.take()
            return all(any(o == ITEM_PICKUP for o, _ in r) for r in race)
        wait_for(replies, args.timeout, "ItemPickup broadcast on both entries")
        after_inv = [inv(c) for c in ids]
        incr = [a - b for a, b in zip(after_inv, base_inv)]
        verify("b2 DB: exactly one inventory gained the item", sorted(incr) == [0, 1], "increments=%s" % incr)
        winner = incr.index(1)
        taken_by = int(drops(db, MAP_ID)[0][4])
        verify("b3 DB: the ground-item tombstone names the winner", taken_by == ids[winner])
        sessions = [s0, s1]
        verify("b4 both entries receive the same single ItemPickup(drop, winner)",
               all([struct.unpack("<II", b) for o, b in r if o == ITEM_PICKUP] == [(drop_wire, sessions[winner])] for r in race))
        inv_wire = [[b for o, b in r if o == INVENTORY and len(b) == 46 and struct.unpack_from("<I", b, 4)[0] == 1] for r in race]
        loser = 1 - winner
        loser_errors = [struct.unpack_from("<I", b)[0] for o, b in race[loser] if o == ERROR and len(b) >= 4]
        verify("b5 only the winner got an InventoryUpdate for item 1; loser got none",
               inv_wire[winner] and not inv_wire[loser],
               "winner=P%d loser_error_codes=%s" % (winner, loser_errors))

        # ------------------------------------------------------------- (c)
        stage("c-replay-live")
        # One psql round trip for the replay baseline (R-30; the respawn window itself is FIXTURE_RESPAWN_MS).
        def ledger():
            return db.query(
                "SELECT 'c', id||':'||exp||':'||gold FROM characters WHERE id IN (%d,%d) "
                "UNION ALL SELECT 'i', character_id||':'||sum(count) FROM inventory WHERE character_id IN (%d,%d) "
                "AND item_id=1 GROUP BY character_id "
                "UNION ALL SELECT 'k', generation||':'||killer_character_id||':'||request_hi||':'||request_lo||':'||seq "
                "FROM world_kills WHERE world_id=1 AND entity_id=%d "
                "UNION ALL SELECT 'd', entity_id||':'||generation||':'||item_id||':'||count||':'||taken_by FROM world_ground_items "
                "WHERE world_id=1 AND map_id=%d AND region_id=1 ORDER BY 1,2"
                % (ids[0], ids[1], ids[0], ids[1], (MAP_ID << 32) | 1, MAP_ID))
        ledger_after = ledger()
        replay_seen = [[], []]
        attackers = {s0, s1}
        respawn = [[], []]

        def note(k, log):
            respawn[k] += [SPAWN.unpack(b) for o, b in log
                           if o == MONSTER_SPAWN and len(b) == SPAWN.size and SPAWN.unpack(b)[0] == MONSTER_WIRE]
            return log

        def replay_clean(log):
            # One monster, its only drop already taken: ANY ItemDrop here is a duplicate/phantom item.
            return not any((o == MONSTER_DIE) or (o == ITEM_DROP) or (o == EXP_UPDATE) or (o == ITEM_PICKUP) or
                           (o == INVENTORY and len(b) == 46 and struct.unpack_from("<I", b, 4)[0] == 1)
                           or (o == COMBAT_EVENT and len(b) == COMBAT.size and COMBAT.unpack(b)[2] == MONSTER_WIRE
                               and COMBAT.unpack(b)[1] in attackers)
                           for o, b in log)
        for _ in range(2):
            p0.client.send(packet(ATTACK, struct.pack("<I", MONSTER_WIRE)))
            p0.client.send(packet(PICKUP, struct.pack("<I", drop_wire)))
            p1.client.send(packet(PICKUP, struct.pack("<I", drop_wire)))
            time.sleep(0.6)
        for k, p in enumerate((p0, p1)):
            p.drain()
            replay_seen[k] += note(k, p.take())
        still_dead = entities(db, MAP_ID)
        verify("c1 live-stream replay of Attack+Pickup (killed life still dead) yields no kill/reward/pickup packets",
               still_dead[0][1] == "1" and still_dead[0][3] == "f" and replay_clean(replay_seen[0]) and replay_clean(replay_seen[1]))

        stage("c-reconnect")
        p0.logout()
        players.remove(p0)
        p0 = connect("B")          # killer comes back through the OTHER entry
        players.append(p0)
        s0b = p0.enter(ident[0])
        attackers.add(s0b)
        reconnect_log = p0.take()
        p1.drain()
        note(1, p1.take())
        ent = entities(db, MAP_ID)
        dead_at_enter = ent[0][1] == "1" and ent[0][3] == "f"
        verify("c2 killer reconnected through entry B while the killed life was still dead (%.2fs after death)"
               % (time.monotonic() - death_time), dead_at_enter and not any(
                   o == MONSTER_SPAWN and len(b) == SPAWN.size and SPAWN.unpack(b)[0] == MONSTER_WIRE for o, b in reconnect_log))
        replay2 = []
        for _ in range(2):
            p0.client.send(packet(ATTACK, struct.pack("<I", MONSTER_WIRE)))
            p0.client.send(packet(PICKUP, struct.pack("<I", drop_wire)))
            time.sleep(0.4)
        p0.drain()
        replay2 += note(0, p0.take())
        p1.drain()
        note(1, p1.take())
        ent = entities(db, MAP_ID)
        verify("c3 post-reconnect replay sent before respawn yields no kill/reward/pickup packets (%.2fs after death)"
               % (time.monotonic() - death_time),
               ent[0][1] == "1" and ent[0][3] == "f" and replay_clean(replay2) and
               not any(o in (ITEM_DROP, ITEM_PICKUP, MONSTER_DIE) for o, _ in reconnect_log))
        verify("c4 DB after replays: exp/gold, inventory, world_kills and ground-item tombstone unchanged",
               ledger() == ledger_after,
               "econ=%s inv=%s kills=%d" % ([econ(0), econ(1)], [inv(c) for c in ids], len(kills(db, MAP_ID))))

        # ------------------------------------------------------------- (a) respawn
        stage("a-respawn")
        def both_respawned():
            for k, p in enumerate((p0, p1)):
                p.drain()
                note(k, p.take())
            return respawn[0] and respawn[1]
        wait_for(both_respawned, args.timeout, "respawn on both entries")
        ent = entities(db, MAP_ID)
        verify("a8 both entries see the same respawn (same id/type/pos/level, full HP) and DB has generation 2 alive",
               respawn[0][0] == respawn[1][0] and respawn[0][0][5] == respawn[0][0][6] == max_hp
               and ent[0][1] == "2" and ent[0][3] == "t", "respawn=%s" % (respawn[0][0],))
        verify("c5 after respawn: still one world_kills row, no extra reward or item",
               [r for r in ledger() if r[0] != "d"] == [r for r in ledger_after if r[0] != "d"])

        stage("teardown")
        p0.logout(); p1.logout()
        players.clear()
        gw4.stop(); gw3.stop(); owner.stop(); registry.stop()
    return time.monotonic() - started


class PrivateParser(argparse.ArgumentParser):
    def error(self, message):
        # argparse's default error can echo a private argv value.
        print("ERROR stage=arguments ValueError", file=sys.stderr)
        raise SystemExit(2)


def main():
    parser = PrivateParser(description=__doc__)
    for name in ("spawn", "registry", "gateway", "mmoctl", "fixture"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=25)
    parser.add_argument("--pickup-retreat", type=float, default=0.0,
                        help="R-30 far-drop control: tiles each peer walks away from the drop before the approach (0 = off)")
    parser.add_argument("--work", type=Path, help="scratch parent directory (default: system temp)")
    add_postgres_arguments(parser)
    args = parser.parse_args()
    t0 = time.monotonic()
    code = 1
    try:
        check(1 <= args.timeout <= 120, "invalid timeout")
        for name in ("spawn", "registry", "gateway", "mmoctl", "fixture"):
            if not getattr(args, name).is_file():
                print("SKIP prerequisite executable is missing: --" + name)
                return 77
            setattr(args, name, getattr(args, name).resolve(strict=True))
        if args.work:
            args.work.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="two_entry_", dir=str(args.work) if args.work else None) as directory:
            with PostgresFixture(args.db_url, args.psql, prefix="mmo_accept2e", timeout=min(args.timeout, 60)) as db:
                try:
                    exercise(args, db, Path(directory))
                finally:
                    keep = os.environ.get("ACCEPT_KEEP_LOGS")  # debugging only: raw service logs, never printed
                    if keep:
                        import shutil
                        for log in Path(directory).glob("*.log"):
                            shutil.copy(log, Path(keep) / log.name)
        code = 0
    except PostgresNotConfigured:
        print("SKIP PostgreSQL is not configured")
        return 77
    except Exception as error:  # own check messages only; no conninfo/log content
        # Fixed stage literal + exception type only: messages may carry paths or argv values.
        print("ERROR stage=%s %s" % (STAGE, type(error).__name__), file=sys.stderr, flush=True)
    passed = sum(1 for _, ok in RESULTS if ok)
    failed = len(RESULTS) - passed + (0 if code == 0 or (RESULTS and not RESULTS[-1][1]) else 1)
    print("SUMMARY " + json.dumps({"passed": passed, "failed": failed, "seconds": round(time.monotonic() - t0, 2),
                                   "ok": code == 0}), flush=True)
    return code


if __name__ == "__main__":
    sys.exit(main())
