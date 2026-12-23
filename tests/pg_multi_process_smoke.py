#!/usr/bin/env python3
"""Real multi-process PostgreSQL authority/lifecycle smoke checks (stdlib only).

This is direct MapService/DB fencing validation, not Gateway failover, replicated
PostgreSQL HA, cross-host recovery or a capacity claim. Each selected case owns a
random schema, dynamic TCP ports and child processes. Character/world generations
are checked with scoped PG rows because the legacy player wire lacks epochs and
generations. Drop restoration additionally checks the owner's startup counters;
use --require-item-snapshot to also verify item contents and stored positions on
the legacy wire. Expiry always proves a real drop becomes a durable tombstone.
"""

import argparse
from collections import Counter
from contextlib import ExitStack
import os
import math
import json
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from pg_smoke_support import (
    PostgresFixture, PostgresNotConfigured, add_postgres_arguments, sql_literal,
)
from persistence_smoke import credentials, create, login, logout, peer
from server_smoke import (
    REGISTER, LOGIN, CREATE, CREATED, MOVE, MOVED, PLAYER_MOVE, HEARTBEAT,
    HEARTBEAT_ACK, check, listening, packet, player_packet, text32,
    stop_owned_process,
)

ATTACK, MONSTER_SPAWN, MONSTER_DIE, ITEM_DROP, ERROR = 5, 1009, 1010, 1015, 1026
DIE = struct.Struct("<IIII")
DB_NOW = "(extract(epoch FROM clock_timestamp())*1000)::bigint"


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def wait_for(probe, timeout, description, pulse=None):
    deadline = time.monotonic() + timeout
    while True:
        result = probe()
        if result:
            return result
        if time.monotonic() >= deadline:
            raise TimeoutError("deadline waiting for " + description)
        if pulse is not None:
            pulse()
        time.sleep(0.05)


def barrier(client, forbidden=()):
    client.send(packet(HEARTBEAT, b"\1"))
    deadline = time.monotonic() + client.timeout
    seen = []
    while True:
        opcode, body = client.receive(deadline)
        check(opcode not in forbidden, "refused character executed gameplay or entered the world")
        seen.append((opcode, body))
        if opcode == HEARTBEAT_ACK:
            check(body == b"\1", "invalid heartbeat barrier")
            return seen


class MapProcess:
    def __init__(self, executable, database, work, label, map_id, node_id, timeout,
                 monsters=1, seed=43, fixture_drop_item=None):
        self.executable = executable
        self.database = database
        self.work = work
        self.label = label
        self.map_id, self.node_id = map_id, node_id
        self.timeout, self.monsters, self.seed = timeout, monsters, seed
        self.fixture_drop_item = fixture_drop_item
        self.port = free_port()
        self.process = None
        self.log_path = work / (label + ".log")
        self.log = self.log_path.open("wb")
        self.launch_offset = 0

    def launch(self):
        check(self.process is None, "attempt to launch an already-owned child")
        check(not listening("127.0.0.1", self.port), "chosen port is occupied; no process was touched")
        self.log.flush()
        self.launch_offset = self.log_path.stat().st_size
        command = [str(self.executable), "--db", self.database.db_url, "--port", str(self.port),
             "--node-id", str(self.node_id), "--map-id", str(self.map_id),
             "--instance-id", self.label, "--monsters", str(self.monsters),
             "--seed", str(self.seed), "--kdf-iterations", "1000"]
        if self.fixture_drop_item is not None:
            command += ["--fixture-drop-item",str(self.fixture_drop_item)]
        self.process = subprocess.Popen(
            command,
            cwd=str(self.work), stdout=self.log, stderr=subprocess.STDOUT,
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)

    def start(self):
        self.launch()
        def ready():
            check(self.process.poll() is None, "owned MapService exited instead of accepting its region")
            return listening("127.0.0.1", self.port)
        wait_for(ready, self.timeout, "owned MapService startup")

    def refuse(self):
        self.launch()
        code = self.process.wait(timeout=self.timeout)
        check(code == 4, "competing owner must refuse authority with exit 4")
        self.process = None
        check(not listening("127.0.0.1", self.port), "refused owner left a player listener behind")

    def stop(self):
        check(self.process is not None and self.process.poll() is None,
              "MapService was not live before its requested graceful shutdown")
        self.process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
        code = self.process.wait(timeout=self.timeout)
        self.process = None
        check(code == 0, "owned MapService graceful shutdown did not exit successfully")
        check(not listening("127.0.0.1", self.port), "gracefully stopped owner still listens")

    def crash(self):
        check(self.process is not None and self.process.poll() is None, "crash target was not this test's live child")
        self.process.kill()  # ONLY the exact Popen child owned by this case; never a database process
        code = self.process.wait(timeout=self.timeout)
        self.process = None
        check(code != 0, "forced owner termination unexpectedly reported graceful success")
        check(not listening("127.0.0.1", self.port), "crashed owner still listens")

    def restored_counters(self, dead, drops):
        text = self.log_path.read_bytes()[self.launch_offset:].decode("utf-8", errors="replace")
        found = re.search(r"\[WORLD\] authority for map \d+:.*\(new (\d+), dead (\d+), ignored (\d+)\) ground_items=(\d+)/(\d+)", text)
        check(found is not None, "owner did not report its completed world restore")
        values = tuple(int(value) for value in found.groups())
        check(values == (0, dead, 0, drops, drops), "restart spawned a fresh world or failed to restore dead monsters/drops")

    def cleanup(self):
        try:
            if self.process is not None:
                stop_owned_process(self.process)
                check(self.process.poll() is not None, "owned child did not terminate during cleanup")
                self.process = None
        finally:
            self.log.close()


class Fleet:
    def __init__(self, executable, database, work, timeout, fixture_drop_item=None):
        self.executable, self.database, self.work, self.timeout = executable, database, work, timeout
        self.fixture_drop_item = fixture_drop_item
        self.children = []

    def new(self, label, map_id, node_id, monsters=1, seed=43):
        child = MapProcess(self.executable, self.database, self.work, label, map_id, node_id,
                           self.timeout, monsters, seed, self.fixture_drop_item)
        # Keep simultaneous children on distinct released reservations too.
        while any(old.port == child.port for old in self.children):
            child.port = free_port()
        self.children.append(child)
        return child

    def close(self):
        failed = False
        for child in reversed(self.children):
            try:
                child.cleanup()
            except (OSError, RuntimeError, AssertionError, subprocess.SubprocessError):
                failed = True
        check(not failed, "one or more owned children could not be cleaned up")


def region(database, map_id):
    rows = database.query(
        "SELECT owner_node,owner_boot,epoch,lease_expires_ms,committed_seq," + DB_NOW +
        " FROM world_regions WHERE world_id=1 AND map_id=%d AND region_id=1" % map_id)
    check(len(rows) == 1 and len(rows[0]) == 6, "missing or ambiguous authoritative region row")
    return tuple(int(value) for value in rows[0])


def entities(database, map_id):
    return database.query(
        "SELECT entity_id,generation,version,alive,convert_from(state,'UTF8') FROM world_entities "
        "WHERE world_id=1 AND map_id=%d AND region_id=1 ORDER BY entity_id" % map_id)


def character(database, name):
    rows = database.query(
        "SELECT id,account_id,level,exp,gold,data_version,x,y FROM characters WHERE name=" + sql_literal(name))
    check(len(rows) == 1, "character is missing or duplicated")
    return tuple(rows[0])


def events(database, map_id):
    return database.query(
        "SELECT seq,epoch,type,encode(payload,'hex') FROM world_events "
        "WHERE world_id=1 AND map_id=%d AND region_id=1 ORDER BY seq" % map_id)


def drops(database, map_id, positions=False):
    return database.query(
        "SELECT entity_id,generation,item_id,count,taken_by" + (",x,y" if positions else "") + " FROM world_ground_items "
        "WHERE world_id=1 AND map_id=%d AND region_id=1 ORDER BY entity_id,generation" % map_id)


def kills(database, map_id):
    entity_id = (map_id << 32) | 1
    return database.query(
        "SELECT generation,killer_character_id,request_hi,request_lo,seq FROM world_kills "
        "WHERE world_id=1 AND entity_id=%d ORDER BY generation" % entity_id)


def world_view(database, map_id, name):
    return {"entities": entities(database,map_id), "events": events(database,map_id),
            "drops": drops(database,map_id), "kills": kills(database,map_id),
            "character": character(database,name), "sequence": region(database,map_id)[4]}


def names():
    suffix = uuid.uuid4().hex[:9]
    return {"account": "multi_"+suffix, "password": "smoke_"+suffix,
            "character": "mc"+suffix, "observer": "obs_"+suffix, "observer_char": "oc"+suffix}


def register_enter(server, account, password, name):
    client_context = peer("127.0.0.1",server.port,server.timeout)
    client = client_context.__enter__()
    try:
        check(credentials(client,REGISTER,account,password)[0] == 1, "test account registration failed")
        login(client,account,password)
        identifier = create(client,name,0)
        player_packet(client,MOVED,identifier,PLAYER_MOVE)
        return client_context, client, identifier
    except BaseException:
        client_context.__exit__(*sys.exc_info())
        raise


def authority_case(fleet, database, args):
    owner = fleet.new("authority_a",101,1101)
    owner.start()
    lease = region(database,101)
    check(lease[0] == owner.node_id and lease[3] > lease[5], "first owner lacks a live DB lease")
    before = (entities(database,101),events(database,101))
    check(len(before[0]) == 1 and len(before[1]) == 1, "single-monster fixture did not persist exactly one spawn")
    contender = fleet.new("authority_b",101,1102)
    contender.refuse()
    after = region(database,101)
    check(after[:3] == lease[:3] and after[4] == lease[4], "refused owner changed region identity/sequence")
    check((entities(database,101),events(database,101)) == before, "refused process persisted an extra spawn")
    owner.stop()
    print("PASS same-map competing process refuses exit4; no additional durable spawn or listener",flush=True)


def character_case(fleet, database, args):
    first = fleet.new("character_a",111,1201,monsters=0)
    second = fleet.new("character_b",112,1202,monsters=0)
    first.start(); second.start()
    identity = names()
    with ExitStack() as stack:
        context, client, identifier = register_enter(first,identity["account"],identity["password"],identity["character"])
        stack.callback(context.__exit__,None,None,None)
        before = character(database,identity["character"])
        char_id = int(before[0])
        lease_before = database.query("SELECT owner_node,owner_boot,epoch,expires_db_ms FROM character_leases WHERE character_id=%d" % char_id)
        check(len(lease_before) == 1 and int(lease_before[0][0]) == first.node_id,
              "first process did not acquire its character lease")
        other = stack.enter_context(peer("127.0.0.1",second.port,args.timeout))
        response = credentials(other,LOGIN,identity["account"],identity["password"])
        if response[0] == 1:
            other.send(packet(CREATE,text32(identity["character"])+b"\0"))
            deadline = time.monotonic()+args.timeout
            while True:
                opcode,body = other.receive(deadline)
                check(opcode != CREATED, "second process admitted the already-leased character")
                if opcode == ERROR:
                    check(len(body) == 132 and struct.unpack_from("<I",body)[0] == 409 and
                          b"online on another server" in body[4:].lower(),
                          "character refusal did not identify the held character lease")
                    break
            other.send(packet(MOVE,struct.pack("<ffB",1.0,1.0,0)))
            barrier(other,forbidden=(CREATED,MOVED))
            logout(other)
        else:
            check(response[0] == 0, "invalid cross-process account response")
        after = character(database,identity["character"])
        lease_after = database.query("SELECT owner_node,owner_boot,epoch FROM character_leases WHERE character_id=%d" % char_id)
        check(after == before and lease_after == [lease_before[0][:3]], "denied second process mutated character/lease")
        client.send(packet(HEARTBEAT,b"\1")); client.wait(HEARTBEAT_ACK)
        logout(client)
    second.stop(); first.stop()
    print("PASS distinct maps run simultaneously; a live character is refused on the other process without mutation",flush=True)


def prepare_combat(fleet,database,map_id,node_id):
    server = fleet.new("combat_%d" % map_id,map_id,node_id)
    identity = names()
    server.start()
    context,client,_ = register_enter(server,identity["account"],identity["password"],identity["character"])
    try:
        logout(client)
    finally:
        context.__exit__(None,None,None)
    server.stop()
    record = character(database,identity["character"])
    char_id = int(record[0])
    # Offline fixture preparation only: genuine wire attacks still decide/commit
    # the kills. Equipment ensures a one-hit slime kill without artificial DB rewards.
    database.execute(
        "BEGIN; UPDATE characters SET level=10,exp=0,gold=0,hp=450,mp=100,x=61,y=50,"
        "data_version=data_version+1 WHERE id=%d; " % char_id +
        "INSERT INTO equipment(character_id,equip_slot,item_id) VALUES(%d,0,5),(%d,1,9) " % (char_id,char_id) +
        "ON CONFLICT(character_id,equip_slot) DO UPDATE SET item_id=excluded.item_id; " +
        # Also void the v8/v11 HP+position checkpoint: if the monster patrolled
        # >0.5 tiles during the setup run, the owner flushed cx/cy, and restore
        # prefers that checkpoint over `state`, leaving the slime out of AOI.
        "UPDATE world_entities SET state=convert_to('m1 0 60.5 50 50','UTF8'),"
        "hp=0,hp_generation=0,cx=NULL,cy=NULL "
        "WHERE world_id=1 AND map_id=%d AND region_id=1 AND entity_id=%d; COMMIT;" % (map_id,(map_id<<32)|1))
    baseline = character(database,identity["character"])
    server.start()
    return server,identity,baseline


def earn_drop(server,database,identity,baseline,args):
    context = peer("127.0.0.1",server.port,args.timeout)
    client = context.__enter__()
    server.combat_drop_packets = []
    diagnostics = {"sent_attacks": 0, "received": Counter(), "errors": [], "player": None, "monster": None, "stats": None}
    def observed(opcode,body):
        diagnostics["received"][opcode] += 1
        if opcode == ITEM_DROP:
            server.combat_drop_packets.append((opcode,body))
        if opcode == ERROR and len(body)>=4:
            diagnostics["errors"].append(struct.unpack_from("<I",body)[0])
        if opcode == MOVED and len(body)==PLAYER_MOVE.size:
            value = PLAYER_MOVE.unpack(body)
            diagnostics["player"] = (round(value[1],3),round(value[2],3))
        if opcode == MONSTER_SPAWN and len(body)==23:
            value = struct.unpack("<IBffHii",body)
            diagnostics["monster"] = (value[0],round(value[2],3),round(value[3],3),value[5])
        if opcode == 1008 and len(body)==30:
            value = struct.unpack("<IHiiiiii",body)
            diagnostics["stats"] = (value[1],value[2],value[6],value[7])
    def pulse():
        for opcode,body in barrier(client):
            observed(opcode,body)
    try:
        login(client,identity["account"],identity["password"])
        identifier = create(client,identity["character"],0)
        deadline = time.monotonic()+args.timeout
        while True:
            opcode,body = client.receive(deadline)
            observed(opcode,body)
            if opcode == MOVED and len(body)==PLAYER_MOVE.size and PLAYER_MOVE.unpack(body)[0]==identifier:
                position = PLAYER_MOVE.unpack(body)
                break
        check(abs(position[1]-61)<0.01 and abs(position[2]-50)<0.01,"offline combat fixture position did not restore")
        overall = time.monotonic()+args.combat_timeout
        for attempt in range(1,args.max_kills+1):
            def alive():
                row = entities(database,server.map_id)
                return row if len(row)==1 and row[0][3]=="t" else None
            current = wait_for(alive,min(args.timeout,max(0.1,overall-time.monotonic())),
                               "durable respawn",pulse=pulse)
            generation = int(current[0][1])
            state = current[0][4].split()
            check(len(state)==5 and state[0]=="m1","unrecognized durable monster spawn state")
            target = (float(state[2]),float(state[3]))
            check(all(math.isfinite(value) for value in target),"nonfinite durable monster spawn position")
            diagnostics["generation"] = generation
            diagnostics["durable_spawn"] = tuple(round(value,3) for value in target)
            # Patrol/respawn coordinates can drift between lives. Move using the
            # real movement budget; never assume a fixed hero remains in range
            # or rely on an NPC chasing back to the original fixture location.
            navigation_deadline = min(overall,time.monotonic()+args.timeout)
            while math.hypot(position[1]-target[0],position[2]-target[1])>1.0:
                check(time.monotonic()<navigation_deadline,"paced navigation to respawn position exceeded deadline")
                time.sleep(0.1)
                dx,dy = target[0]-position[1],target[1]-position[2]
                distance = math.hypot(dx,dy)
                step = min(0.2,distance-0.8)
                destination = (position[1]+dx/distance*step,position[2]+dy/distance*step)
                client.send(packet(MOVE,struct.pack("<ffB",*destination,3)))
                old_position = position
                position = player_packet(client,MOVED,identifier,PLAYER_MOVE)
                diagnostics["player"] = (round(position[1],3),round(position[2],3))
                check(math.hypot(position[1]-old_position[1],position[2]-old_position[2])>0.001,
                      "paced movement toward the durable respawn was not accepted")
            deadline = min(overall,time.monotonic()+args.timeout)
            next_attack = 0.0
            died = False
            while time.monotonic()<deadline:
                now = time.monotonic()
                if now>=next_attack:
                    client.send(packet(ATTACK,struct.pack("<I",1)))
                    diagnostics["sent_attacks"] += 1
                    client.send(packet(HEARTBEAT,b"\1"))
                    next_attack = now+0.55
                try:
                    opcode,body = client.receive(min(deadline,next_attack))
                except (TimeoutError,socket.timeout):
                    continue
                observed(opcode,body)
                if opcode == MONSTER_DIE and len(body)==DIE.size and DIE.unpack(body)[0]==1:
                    death = DIE.unpack(body)
                    check(death[1:]==(identifier,10,5),"kill acknowledgement did not confirm the expected committed reward")
                    died = True; break
            check(died,"real wire attack never committed its monster kill")
            # The grant is already durable when acknowledged. Wait for the
            # owner's queued fresh snapshot too, so later logout doesn't merely
            # appear to change the expected baseline by saving our navigation.
            wait_for(lambda: (lambda row: row if
                     math.hypot(float(row[6])-position[1],float(row[7])-position[2])<0.005 else None)(
                         character(database,identity["character"])),
                     args.timeout,"post-kill fresh character position snapshot",pulse=pulse)
            durable = world_view(database,server.map_id,identity["character"])
            check(len(durable["entities"])==1 and durable["entities"][0][1]==str(generation) and
                  durable["entities"][0][3]=="f" and durable["entities"][0][4].split()[-1]=="0",
                  "acknowledged kill lacks the durable dead monster/final HP state")
            check(len(durable["kills"])==attempt and len({row[0] for row in durable["kills"]})==attempt,
                  "one life was rewarded twice or a kill record is missing")
            reward = durable["character"]
            check((int(reward[3]),int(reward[4]),int(reward[5])) ==
                  (int(baseline[3])+10*attempt,int(baseline[4])+5*attempt,int(baseline[5])+attempt),
                  "DB reward or data_version did not advance exactly once per committed kill")
            if durable["drops"]:
                check(all(int(row[2])>0 and int(row[3])==1 and int(row[4])==0 for row in durable["drops"]),
                      "committed drop contents/tombstone state are invalid")
                if args.fixture_drop_item is not None:
                    check(all(int(row[2])==args.fixture_drop_item for row in durable["drops"]),
                          "explicit deterministic drop fixture did not produce its requested item")
                print("PASS real wire kills commit death, final HP, rewards and at least one actual drop (%d life/lives)" % attempt,flush=True)
                return context,client,identifier,durable
            check(time.monotonic()<overall,"combat/drop test exceeded bounded deadline")
        raise AssertionError("no RNG drop occurred within --max-kills; non-vacuous drop persistence was not proved")
    except BaseException:
        # Only controlled numeric fields and matched status tokens are shown;
        # never print raw server log lines, command arguments or conninfo.
        text = server.log_path.read_bytes().decode("utf-8",errors="replace")
        diagnostics["received"] = dict(sorted(diagnostics["received"].items()))
        diagnostics["accepted_attack_log_count"] = len(re.findall(r"\[ATTACK\] Session \d+ -> Monster \d+:",text))
        diagnostics["pending_kill_log_count"] = len(re.findall(r"Monster \d+ killed!",text))
        diagnostics["refused_kills"] = re.findall(r"kill of monster (\d+) gen (\d+) refused: ([A-Za-z]+)",text)
        print("DIAGNOSTIC combat (numeric protocol/status fields only): "+str(diagnostics),file=sys.stderr,flush=True)
        context.__exit__(*sys.exc_info())
        raise


def assert_item_snapshot(packets,expected_drops,description):
    wire = []
    for opcode,body in packets:
        if opcode==ITEM_DROP:
            check(len(body)==49,description+" item packet has invalid size")
            wire.append(struct.unpack("<II32sBff",body))
    check(len(wire)==len(expected_drops) and len({item[0] for item in wire})==len(wire),
          description+" omitted or duplicated ground-item wire identities")
    check(len({(row[0],row[1]) for row in expected_drops})==len(expected_drops),
          "durable item identities were duplicated")
    remaining = list(expected_drops)
    for item in wire:
        check(item[0]!=0 and math.isfinite(item[4]) and math.isfinite(item[5]),
              description+" item wire identity/position is invalid")
        match = next((index for index,row in enumerate(remaining) if len(row)==7 and
                      item[1]==int(row[2]) and
                      math.hypot(item[4]-float(row[5]),item[5]-float(row[6]))<0.005),None)
        check(match is not None,description+" item content/position differs from durable PG identity set")
        remaining.pop(match)
    check(not remaining,description+" omitted a durable item")
    # Global identity/generation is the PG oracle; v1's local wire ID may be
    # remapped by restart. Match contents+coordinates one-to-one, not old local IDs.
    return wire


def restored_wire_probe(server,identity,existing=True,expected_drops=(),require_items=False):
    with peer("127.0.0.1",server.port,server.timeout) as client:
        if not existing:
            check(credentials(client,REGISTER,identity["observer"],identity["password"])[0]==1,"observer registration failed")
        login(client,identity["account"] if existing else identity["observer"],identity["password"])
        create(client,identity["character"] if existing else identity["observer_char"],0)
        initial = barrier(client)
        check(not any(opcode==MONSTER_SPAWN and len(body)>=4 and struct.unpack_from("<I",body)[0]==1
                      for opcode,body in initial),"restart exposed the durable dead monster as a fresh live spawn")
        if require_items:
            assert_item_snapshot(initial,expected_drops,"restored entry")
        client.send(packet(ATTACK,struct.pack("<I",1)))
        barrier(client,forbidden=(MONSTER_DIE,))
        logout(client)


def lifecycle_case(fleet,database,args,crash=False):
    map_id,node_id = (132,1401) if crash else (131,1301)
    server,identity,baseline = prepare_combat(fleet,database,map_id,node_id)
    context,client,_,before = earn_drop(server,database,identity,baseline,args)
    located = drops(database,map_id,positions=True) if args.require_item_snapshot else before["drops"]
    try:
        if crash:
            old_lease = region(database,map_id)
            check(old_lease[3]>old_lease[5],"crash test began without an unexpired region lease")
            server.crash()
        else:
            logout(client)
            server.stop()
    finally:
        context.__exit__(None,None,None)
    if crash:
        check(world_view(database,map_id,identity["character"])==before,"owner crash changed already-committed world/economy rows")
        # Distinct node must refuse while the DB still considers the crashed lease
        # live; no local wall-clock sleep is substituted for this predicate.
        remaining = region(database,map_id)
        check(remaining[3]>remaining[5]+1000,"crash observation missed the early lease-refusal window")
        contender = fleet.new("crash_early",map_id,node_id+1)
        contender.refuse()
        after_refusal = region(database,map_id)
        check(after_refusal[:3]==old_lease[:3],"replacement took authority before DB-clock lease expiry")
        wait_for(lambda: (lambda value: value if value[5]>=value[3] else None)(region(database,map_id)),
                 args.recovery_timeout,"database-clock region lease expiry")
        replacement = fleet.new("crash_replacement",map_id,node_id+2)
    else:
        check(world_view(database,map_id,identity["character"])==before,"graceful stop lost or duplicated the committed lifecycle")
        old_lease = region(database,map_id)
        replacement = fleet.new("graceful_replacement",map_id,node_id+1)
    replacement.start()
    # Probe before the ordinary five-second respawn timer can legitimately create
    # the next generation. Crash leaves the old character lease alive, so use a
    # fresh observer character for the recovered owner's wire probe.
    restored_wire_probe(replacement,identity,existing=not crash,expected_drops=located,
                        require_items=args.require_item_snapshot)
    new_lease = region(database,map_id)
    check(new_lease[0]==replacement.node_id and new_lease[2]==old_lease[2]+1,
          "replacement did not advance region owner epoch")
    after = world_view(database,map_id,identity["character"])
    check(after==before,"restart/failover reset durable world state or duplicated a reward/drop/event")
    replacement.restored_counters(dead=1,drops=len(before["drops"]))
    replacement.stop()
    if crash:
        print("PASS owned-process crash: pre-expiry takeover refused; DB-clock expiry permits epoch+1 recovery without duplicate rewards",flush=True)
    else:
        print("PASS graceful owner restart restores the same durable monster life/drop/reward rows (PG oracle + owner restore counters)",flush=True)



def expire_case(fleet,database,args):
    map_id,node_id = 141,1501
    server,identity,baseline = prepare_combat(fleet,database,map_id,node_id)
    context,client,_,committed = earn_drop(server,database,identity,baseline,args)
    try:
        located = drops(database,map_id,positions=True)
        check(located and all(len(row)==7 and int(row[4])==0 for row in located),
              "expiry fixture lacks real untaken positioned drops")
        # Drain the actual kill's ItemDrop, proving local lifetime starts from a
        # real visible item, not an invented database-only fixture.
        visible = assert_item_snapshot(server.combat_drop_packets+barrier(client),located,"fresh kill")
        before_inventory = database.query(
            "SELECT slot,item_id,count FROM inventory WHERE character_id=%d ORDER BY slot" % int(committed["character"][0]))
        expiry_deadline = time.monotonic()+args.expiry_timeout
        next_poll = 0.0
        expired_rows = None
        while time.monotonic()<expiry_deadline:
            check(server.process is not None and server.process.poll() is None,
                  "owner exited before local expiry reached the database")
            # Pulse socket liveness at modest intervals; SQL evidence, not the
            # elapsed delay itself, determines when the case may advance.
            barrier(client)
            if time.monotonic()>=next_poll:
                rows = drops(database,map_id,positions=True)
                if rows and all(int(row[4])==-1 for row in rows):
                    expired_rows = rows
                    break
                check(len(rows)==len(located) and all(int(row[4]) in (0,-1) for row in rows),
                      "expiry removed a tombstone or awarded an item to a player")
                next_poll = time.monotonic()+0.5
            time.sleep(0.15)
        check(expired_rows is not None,"real local item expiry did not commit taken_by=-1 within bounded deadline")
        check([(row[:4],row[5:]) for row in expired_rows]==[(row[:4],row[5:]) for row in located],
              "expiry changed durable identity/generation/content/coordinates")
        active = int(database.scalar(
            "SELECT count(*) FROM world_ground_items WHERE world_id=1 AND map_id=%d AND region_id=1 AND taken_by=0" % map_id))
        check(active==0,"active ground-item projection still includes an expired identity")
        expiry_events = [row for row in events(database,map_id) if int(row[2])==3]
        expected_keys = {(int(row[0]) & ((1<<64)-1),int(row[1])) for row in located}
        observed_keys = []
        for row in expiry_events:
            payload = bytes.fromhex(row[3])
            check(payload.startswith(b"expire") and (len(payload)-6)%17==0,"invalid durable expiry event payload")
            for offset in range(6,len(payload),17):
                entity_id,generation,outcome = struct.unpack_from("<QQB",payload,offset)
                check(outcome==0,"real first-time expiry was recorded as a no-op")
                observed_keys.append((entity_id,generation))
        check(set(observed_keys)==expected_keys and len(observed_keys)==len(expected_keys),
              "expiry journal is missing or duplicated an expired item identity")
        request_sequences = database.query("SELECT seq FROM world_requests WHERE kind=4 ORDER BY seq")
        check({row[0] for row in request_sequences}=={row[0] for row in expiry_events} and
              len(request_sequences)==len(expiry_events),"expiry idempotency records/journal do not agree")
        check(kills(database,map_id)==committed["kills"],"expiry fabricated a new kill/reward")
        check(character(database,identity["character"])[2:6]==committed["character"][2:6],
              "expiry changed level/experience/gold/data_version")
        check(database.query("SELECT slot,item_id,count FROM inventory WHERE character_id=%d ORDER BY slot" %
                             int(committed["character"][0]))==before_inventory,
              "expiry granted inventory instead of creating only a tombstone")
        logout(client)
        server.stop()
    finally:
        context.__exit__(None,None,None)
    # More than 30 seconds has elapsed: ordinary monster respawn is expected.
    # Compare the actual stopped state, not the earlier dead-life snapshot.
    stopped = world_view(database,map_id,identity["character"])
    stopped_lease = region(database,map_id)
    stopped_dead = sum(row[3]=="f" for row in stopped["entities"])
    check(stopped["drops"]==[row[:5] for row in expired_rows],"graceful stop changed expiry tombstones")
    replacement = fleet.new("expiry_replacement",map_id,node_id+1)
    replacement.start()
    with peer("127.0.0.1",replacement.port,args.timeout) as restored:
        login(restored,identity["account"],identity["password"])
        create(restored,identity["character"],0)
        packets = barrier(restored)
        check(not any(opcode==ITEM_DROP for opcode,_ in packets),
              "restart resurrected an expired item in the actual client snapshot")
        logout(restored)
    replacement.restored_counters(dead=stopped_dead,drops=0)  # actual owner's LoadRegion restored zero active items
    new_lease = region(database,map_id)
    check(new_lease[0]==replacement.node_id and new_lease[2]==stopped_lease[2]+1,
          "expiry restart did not take the next owner epoch")
    final = world_view(database,map_id,identity["character"])
    check(final==stopped,"expiry restart reset an entity, tombstone, sequence or economy result")
    check(drops(database,map_id,positions=True)==expired_rows,"restart changed positioned expiry tombstones")
    replacement.stop()
    print("PASS real local expiry commits tombstones; active SQL set and restarted LoadRegion/client snapshot exclude them",flush=True)
    print("RESULT "+json.dumps({"case":"expire","map":map_id,"wire_drop_count":len(visible),
          "expired_tombstones":len(expired_rows),"expiry_events":len(expiry_events),
          "kill_count":len(final["kills"]),"owner_epoch_before":stopped_lease[2],
          "owner_epoch_after":new_lease[2],"monster_generation_after_expiry":int(final["entities"][0][1]),
          "remaining_active_items":0,"durable_state_preserved":True},sort_keys=True),flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn",type=Path,required=True,metavar="SERVER_EXE")
    parser.add_argument("--case",choices=("all","authority","character","lifecycle","crash","expire"),default="all")
    parser.add_argument("--timeout",type=float,default=15)
    parser.add_argument("--recovery-timeout",type=float,default=35)
    parser.add_argument("--combat-timeout",type=float,default=100)
    parser.add_argument("--max-kills",type=int,default=12)
    parser.add_argument("--fixture-drop-item",type=int,
                        help="forward explicit deterministic item fixture to servers (requires supporting server)")
    parser.add_argument("--expiry-timeout",type=float,default=60,
                        help="bounded wait for real local item expiry and durable tombstone")
    parser.add_argument("--require-item-snapshot",action="store_true",
                        help="also require restored drops in the legacy entry snapshot (needs snapshot integration)")
    add_postgres_arguments(parser)
    args = parser.parse_args()
    if not 1<=args.timeout<=60 or not 10<=args.recovery_timeout<=120 or not 10<=args.combat_timeout<=300 or not 1<=args.max_kills<=40:
        parser.error("invalid timeout, recovery/combat deadline or kill budget")
    if not 31<=args.expiry_timeout<=60 or (args.fixture_drop_item is not None and not 1<=args.fixture_drop_item<=0xffffffff):
        parser.error("expiry timeout must be 31..60 and fixture item ID must be nonzero uint32")
    selected = ("authority","character","lifecycle","crash","expire") if args.case=="all" else (args.case,)
    try:
        executable = args.spawn.resolve(strict=True)
        for selected_case in selected:
            with PostgresFixture(args.db_url,args.psql,prefix="mmo_pg_multi") as database:
                with tempfile.TemporaryDirectory(prefix="mmogame_pg_multi_") as temporary:
                    fleet = Fleet(executable,database,Path(temporary),args.timeout,args.fixture_drop_item)
                    try:
                        if selected_case=="authority": authority_case(fleet,database,args)
                        elif selected_case=="character": character_case(fleet,database,args)
                        elif selected_case=="expire": expire_case(fleet,database,args)
                        else: lifecycle_case(fleet,database,args,crash=selected_case=="crash")
                    finally:
                        fleet.close()
        print("PASS selected multi-process PG cases; owned children and schemas cleaned",flush=True)
        return 0
    except PostgresNotConfigured:
        print("SKIP multi-process PostgreSQL: connection configuration is unset",flush=True)
        return 77
    except (OSError,EOFError,AssertionError,RuntimeError,ValueError,subprocess.SubprocessError) as error:
        detail = str(error) if isinstance(error,(AssertionError,TimeoutError)) else type(error).__name__
        print("FAIL multi-process PostgreSQL: "+detail,file=sys.stderr,flush=True)
        return 1


if __name__=="__main__":
    sys.exit(main())
