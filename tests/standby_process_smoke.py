#!/usr/bin/env python3
"""Owned Registry/Gateway/Map hot-standby race, crash/suspend and gap tests.

Real PostgreSQL, mTLS RouteOpen and player wire. One host only; no transparent
connection handoff, cross-PC deployment or replicated PostgreSQL HA claim.
"""
import argparse
from contextlib import ExitStack, contextmanager
import ctypes
import os
import math
from pathlib import Path
import re
import signal
import struct
import sys
import tempfile
import time
import traceback
from types import SimpleNamespace

from gateway_process_smoke import decode_resolve_receipt
from pg_smoke_support import PostgresFixture, PostgresNotConfigured
from pg_multi_process_smoke import (
    free_port, wait_for, names, register_enter, region, character, events, drops, kills, earn_drop, barrier,
)
from persistence_smoke import peer, login, create, logout
from registry_bootstrap_smoke import Child, run_checked
from server_smoke import check, listening, packet, player_packet, MOVED, PLAYER_MOVE, HEARTBEAT, HEARTBEAT_ACK

DB_NOW = "(extract(epoch FROM clock_timestamp())*1000)::bigint"


class StandbyStageFailure(RuntimeError):
    """A static phase label plus the original error, without raw child output."""
    def __init__(self, phase, original):
        super().__init__("owned standby stage failed: " + phase)
        self.phase, self.original = phase, original


@contextmanager
def stage(phase):
    try:
        yield
    except StandbyStageFailure:
        raise
    except Exception as error:
        raise StandbyStageFailure(phase, error) from error


def reconnect_after_takeover(database, identity, identifier, winner, boot, gateway_port,
                             timeout, recovery_timeout, gateway_ready):
    """Resample readiness after the lease wait; attempt gameplay admission once.

    A heartbeat/Resolve observed before the old character's TTL expires does not
    establish that a route is still usable when a new player stream opens.
    Readiness probes may be sampled again, but login/select are never replayed
    after a transport error: either may already have reached the authoritative
    Map. A failure retains its exact static wire phase for the next real run.
    """
    with stage("old_character_lease_expiry"):
        wait_for(lambda: database.scalar("SELECT count(*) FROM character_leases WHERE character_id=%d AND expires_db_ms>" %
                 identifier + DB_NOW) == "0", recovery_timeout, "old character lease expiry")
    with stage("gateway_ready_after_character_expiry"):
        wait_for(gateway_ready, timeout, "current Gateway route after character lease expiry")
    with stage("gateway_reconnect_open"):
        with peer("127.0.0.1", gateway_port, timeout) as restored:
            with stage("gateway_reconnect_login"):
                login(restored, identity["account"], identity["password"])
            with stage("gateway_reconnect_select"):
                session = create(restored, identity["character"], 0)
            with stage("gateway_reconnect_self_snapshot"):
                player_packet(restored, MOVED, session, PLAYER_MOVE)
            with stage("gateway_reconnect_heartbeat"):
                barrier(restored)
            with stage("gateway_reconnect_character_owner"):
                check(database.scalar("SELECT count(*) FROM character_leases WHERE character_id=%d AND owner_node=%d AND owner_boot=%d AND expires_db_ms>" %
                                      (identifier, winner, boot) + DB_NOW) == "1", "reconnected character lease did not move")
            with stage("gateway_reconnect_logout"):
                logout(restored)


def approach_actual_drop(client, identifier, position, drop, timeout):
    """Paced normal movement to the actual wire drop, using server self corrections."""
    x, y = float(position[0]), float(position[1])
    dx, dy = float(drop[0]), float(drop[1])
    check(all(math.isfinite(v) for v in (x,y,dx,dy)), "nonfinite pickup navigation position")
    print("PICKUP_DISTANCE player=(%.6f,%.6f) drop=(%.6f,%.6f) squared=%.6f" %
          (x,y,dx,dy,(x-dx)**2+(y-dy)**2), flush=True)
    deadline = time.monotonic()+timeout
    while math.hypot(x-dx,y-dy)>1.0:
        check(time.monotonic()<deadline, "paced pickup navigation exceeded deadline")
        time.sleep(0.1)
        length = math.hypot(dx-x,dy-y)
        step = min(0.2,length-0.8)
        destination = (x+(dx-x)/length*step,y+(dy-y)/length*step)
        client.send(packet(4,struct.pack("<ffB",*destination,3)))
        corrected = player_packet(client,MOVED,identifier,PLAYER_MOVE)
        nx, ny = float(corrected[1]), float(corrected[2])
        check(all(math.isfinite(v) for v in (nx,ny)), "nonfinite pickup self correction")
        check(math.hypot(nx-x,ny-y)>0.001, "paced pickup movement was not accepted")
        check(math.hypot(nx-dx,ny-dy)<length, "pickup self correction made no approach progress")
        x,y = nx,ny
    return x,y


def pickup_after_grant(client, committed, item_wire, timeout):
    """Retry only an explicit, non-mutating precondition refusal, never an unknown write.

    A durable save row is visible before its game-thread reply releases GateGrant.
    The heartbeat is a wire barrier, not a save-worker completion acknowledgement.
    """
    request = packet(10, struct.pack("<I", item_wire))
    client.send(request)
    def probe():
        if committed():
            return True
        retry = False
        for opcode, body in barrier(client):
            if opcode != 1026:
                continue
            check(len(body) >= 5, "malformed pickup error")
            code = struct.unpack_from("<I", body)[0]
            message = body[4:].split(b"\0", 1)[0]
            # These exact refusals happen before BeginPickup/PostPickup. They
            # confirm that this request did not publish a world write.
            if code == 409 and message in (b"Busy: try again", b"Busy: a reward is being committed, try again"):
                retry = True
            else:
                raise AssertionError("pickup refused without safe retry classification (code %d)" % code)
        if committed():
            return True
        if retry:
            client.send(request)
        return False
    with stage("durable_pickup_after_grant"):
        wait_for(probe, timeout, "durable pickup")


def suspend_owned(child, resume=False):
    """Only this harness's exact live Popen child; never a PID/name lookup."""
    child.live()
    if os.name == "nt":
        from ctypes import wintypes
        function = getattr(ctypes.WinDLL("ntdll"), "NtResumeProcess" if resume else "NtSuspendProcess")
        function.argtypes = [wintypes.HANDLE]
        function.restype = wintypes.LONG
        check(function(wintypes.HANDLE(int(child.process._handle))) >= 0, "owned Map suspend/resume failed")
    else:
        child.process.send_signal(signal.SIGCONT if resume else signal.SIGSTOP)


def exercise(args, database, work, mode):
    tls = work / "tls"
    tls.mkdir()
    run_checked([str(args.fixture), str(tls), "--nodes", "5"], args.timeout)
    ports = set()
    while len(ports) < 5:
        ports.add(free_port())
    registry_port, owner_port, gateway_port, fourth_port, fifth_port = sorted(ports)
    map_ports = {2: owner_port, 4: fourth_port, 5: fifth_port}
    for node, role, boot in ((2,"map",200),(3,"gateway",300),(4,"map",400),(5,"map",500)):
        run_checked([str(args.mmoctl), "policy", "--db", database.db_url, "--node", str(node),
                     "--role", role, "--enabled", "true"], args.timeout)
        run_checked([str(args.mmoctl), "admit", "--db", database.db_url, "--node", str(node),
                     "--role", role, "--boot", str(boot), "--grant-id", str(node),
                     "--expected-epoch", "0", "--ttl-ms", "60000"], args.timeout)
    registry_command = [str(args.registry), "--db", database.db_url, "--listen", "127.0.0.1",
        "--port", str(registry_port), "--node-id", "1", "--boot-id", "100", "--ca", str(tls/"ca.crt"),
        "--cert", str(tls/"node1.crt"), "--key", str(tls/"node1.key"), "--peer", "2:Map",
        "--peer", "3:Gateway", "--peer", "4:Map", "--peer", "5:Map", "--timeout-ms", "1000",
        "--max-workers", "8", "--max-requests", "4096"]

    def registry_flags(node):
        return ["--registry", "127.0.0.1:"+str(registry_port), "--registry-node-id", "1",
                "--registry-ca", str(tls/"ca.crt"), "--registry-cert", str(tls/("node%d.crt" % node)),
                "--registry-key", str(tls/("node%d.key" % node)), "--advertise-ip", "127.0.0.1"]

    def map_command(node, boot, standby=False):
        command = [str(args.spawn), "--db", database.db_url, "--port", str(map_ports[node]), "--node-id", str(node),
            "--boot-id", str(boot), "--map-id", "701", "--monsters", "1", "--seed", "43",
            "--fixture-drop-item", "1", "--kdf-iterations", "1000", "--gateway-ca", str(tls/"ca.crt"),
            "--gateway-cert", str(tls/("node%d.crt" % node)), "--gateway-key", str(tls/("node%d.key" % node)),
            "--gateway-peer", "3@300"] + registry_flags(node)
        return command + (["--standby"] if standby else [])

    gateway_command = [str(args.gateway), "--listen", "127.0.0.1", "--port", str(gateway_port),
        "--node-id", "3", "--boot-id", "300", "--world-id", "1", "--map-id", "701", "--region-id", "1",
        "--upstream-ca", str(tls/"ca.crt"), "--upstream-cert", str(tls/"node3.crt"),
        "--upstream-key", str(tls/"node3.key")] + registry_flags(3)
    for node in (2,4,5):
        gateway_command += ["--allow-upstream", "%d@127.0.0.1:%d" % (node,map_ports[node])]

    def proof(node, boot):
        return database.scalar("SELECT count(*) FROM region_ready_proof p JOIN world_regions r "
            "USING(world_id,map_id,region_id) JOIN registry_nodes n ON n.node_id=p.owner_node "
            "WHERE p.world_id=1 AND p.map_id=701 AND p.region_id=1 AND p.owner_node=%d AND p.owner_boot=%d "
            "AND r.owner_node=p.owner_node AND r.owner_boot=p.owner_boot AND r.epoch=p.owner_epoch "
            "AND n.active_boot=p.owner_boot AND n.registration_epoch=p.registration_epoch "
            "AND n.last_counter>0 AND p.expires_db_ms>" % (node,boot) + DB_NOW +
            " AND r.lease_expires_ms>" + DB_NOW) == "1"

    def proxy_heartbeat():
        try:
            with peer("127.0.0.1",gateway_port,0.5) as client:
                client.send(packet(HEARTBEAT,b"\1"))
                return client.wait(HEARTBEAT_ACK) == b"\1"
        except (OSError,EOFError,TimeoutError,AssertionError):
            return False

    def route_observed(node, boot, epoch):
        rows = database.query("SELECT encode(response_payload,'hex') FROM registry_request_log "
            "WHERE node_id=3 AND boot_id=300 AND role=2 AND message_type=20 AND wire_status=0 "
            "ORDER BY request_lo DESC LIMIT 64")
        endpoint = b"\4"+struct.pack("<H",map_ports[node])+bytes((127,0,0,1))
        return any(decode_resolve_receipt(row[0]) == ((1,701,1),(node,boot,epoch),endpoint) for row in rows)

    with ExitStack() as stack:
        def child(command,label):
            return stack.enter_context(Child(command,work,label,args.timeout))
        def start(command,label,port):
            process = child(command,label)
            wait_for(lambda: process.live() and listening("127.0.0.1",port),args.timeout,label+" listener")
            return process
        registry = start(registry_command,"registry",registry_port)
        owner = start(map_command(2,200),"owner200",owner_port)
        wait_for(lambda: proof(2,200),args.timeout,"initial ready proof",pulse=owner.live)
        if mode == "gap":
            before = region(database,701)
            check(before[4] > 0, "gap fixture has no committed event")
            database.execute("DELETE FROM world_events WHERE world_id=1 AND map_id=701 AND region_id=1 "
                             "AND seq=(SELECT min(seq) FROM world_events WHERE world_id=1 AND map_id=701 AND region_id=1)")
            standby = child(map_command(4,400,True),"gap_standby")
            standby.wait_code(4)
            check(not listening("127.0.0.1",fourth_port),"corrupt-event standby opened a listener")
            check(region(database,701)[:3] == before[:3],"corrupt-event standby took ownership")
            check(database.scalar("SELECT count(*) FROM region_ready_proof WHERE owner_node=4") == "0",
                  "corrupt-event standby published ready proof")
            owner.stop(); registry.stop()
            print("PASS standby event gap -> Fault exit4, no listener/proof/takeover",flush=True)
            return
        gateway = start(gateway_command,"gateway",gateway_port)
        wait_for(proxy_heartbeat,args.timeout,"authenticated Gateway proxy")
        identity = names()
        endpoint = SimpleNamespace(port=gateway_port,timeout=args.timeout,map_id=701,log_path=owner.log_path)
        context, client, _ = register_enter(endpoint,identity["account"],identity["password"],identity["character"])
        try:
            logout(client)
        finally:
            context.__exit__(None,None,None)
        owner.stop()
        identifier = int(character(database,identity["character"])[0])
        database.execute("BEGIN; UPDATE characters SET level=10,exp=0,gold=0,hp=450,mp=100,x=61,y=50,"
            "data_version=data_version+1 WHERE id=%d; " % identifier +
            "INSERT INTO equipment(character_id,equip_slot,item_id) VALUES(%d,0,5),(%d,1,9); " % (identifier,identifier) +
            "UPDATE world_entities SET state=convert_to('m1 0 60.5 50 50','UTF8'),hp=0,hp_generation=0 "
            "WHERE world_id=1 AND map_id=701 AND region_id=1; COMMIT;")
        run_checked([str(args.mmoctl),"admit","--db",database.db_url,"--node","2","--role","map",
                     "--boot","201","--grant-id","20","--expected-epoch","1","--ttl-ms","60000"],args.timeout)
        owner = start(map_command(2,201),"owner201",owner_port)
        endpoint.log_path = owner.log_path
        wait_for(lambda: proof(2,201) and route_observed(2,201,2) and proxy_heartbeat(),args.timeout,"combat owner route")
        standbys = {node:child(map_command(node,node*100,True),"standby%d" % node) for node in (4,5)}
        wait_for(lambda: database.scalar("SELECT count(*) FROM registry_nodes WHERE node_id IN(4,5) AND last_counter>0") == "2",
                 args.timeout,"two standby registrations")
        check(all(not listening("127.0.0.1",map_ports[node]) for node in (4,5)),"standby listened before takeover")
        check(database.scalar("SELECT count(*) FROM region_ready_proof WHERE owner_node IN(4,5)") == "0",
              "standby was resolvable before takeover")
        baseline = character(database,identity["character"])
        args.combat_timeout = args.timeout; args.max_kills = 1; args.fixture_drop_item = 1
        context, client, pickup_session, earned = earn_drop(endpoint,database,identity,baseline,args)
        stack.callback(context.__exit__,None,None,None)
        # Death acknowledgement precedes ItemDrop in the outbound queue; the
        # durable-row poll may finish without another wire read. Drain through
        # an explicit heartbeat barrier before asserting the wire item.
        endpoint.combat_drop_packets.extend(barrier(client))
        item_packets = [struct.unpack("<II32sBff",body) for opcode,body in endpoint.combat_drop_packets if opcode == 1015]
        check(len(item_packets) == 1,"expected exactly one deterministic real-wire drop")
        with stage("approach_actual_drop"):
            approach_actual_drop(client, pickup_session, earned["character"][6:8],
                                 item_packets[0][-2:], args.timeout)
        pickup_after_grant(client, lambda: drops(database,701)[0][4] == str(identifier),
                           item_packets[0][0], args.timeout)
        before_events, before_kills, before_drops = events(database,701),kills(database,701),drops(database,701,True)
        before_character = character(database,identity["character"])
        inventory = database.query("SELECT slot,item_id,count FROM inventory WHERE character_id=%d ORDER BY slot" % identifier)
        old = region(database,701)
        check(old[0:2] == (2,201) and old[3] > old[5]+1000,"missed live lease refusal window")
        started = time.monotonic()
        suspended = False
        try:
            if mode == "suspend":
                suspend_owned(owner); suspended = True
            else:
                owner.process.kill(); check(owner.process.wait(timeout=args.timeout) != 0,"crash unexpectedly exited zero")
            def taken():
                current = region(database,701)
                if current[0] in (4,5):
                    check(current[5] >= old[3],"standby acquired before original DB lease expiry")
                    check(current[2] == old[2]+1,"standby race advanced epoch more than once")
                    return current
                check(current[:3] == old[:3],"unexpected owner while waiting for standby takeover")
                # Near expiry the owner may change between this DB read and a
                # socket probe. Check the early refusal window with headroom.
                if current[5]+1000 < old[3]:
                    check(all(not listening("127.0.0.1",map_ports[node]) for node in (4,5)),"standby listened while old lease live")
                return None
            current = wait_for(taken,args.recovery_timeout,"DB-clock-expired standby race")
            winner, boot = current[:2]
            loser = 5 if winner == 4 else 4
            wait_for(lambda: proof(winner,boot) and listening("127.0.0.1",map_ports[winner]),
                     args.timeout,"standby ready proof and listener")
            check(not listening("127.0.0.1",map_ports[loser]),"both standbys served the same region")
            restore_log = standbys[winner].log_path.read_bytes().decode("utf-8",errors="replace")
            restored = re.search(r"\[WORLD\] authority for map 701:.*\(new (\d+), dead (\d+), ignored (\d+)\) ground_items=(\d+)/(\d+)",restore_log)
            check(restored is not None and tuple(map(int,restored.groups())) == (0,1,0,0,0),
                  "standby created a new world or restored a picked-up item")
            if suspended:
                suspend_owned(owner,True); suspended = False; owner.wait_code(4)
                check(region(database,701)[:3] == current[:3],"resumed old owner revived")
            with stage("retired_player_stream_closed"):
                client.expect_closed()
            with stage("gateway_switched_owner"):
                wait_for(lambda: route_observed(winner,boot,current[2]) and proxy_heartbeat(),args.timeout,"Gateway switched owner")
            reconnect_after_takeover(database, identity, identifier, winner, boot, gateway_port,
                                     args.timeout, args.recovery_timeout,
                                     lambda: proof(winner,boot) and route_observed(winner,boot,current[2]) and proxy_heartbeat())
            check(kills(database,701) == before_kills and drops(database,701,True) == before_drops,"takeover changed committed kill/pickup history")
            check(events(database,701)[:len(before_events)] == before_events,"takeover changed committed event history")
            after = character(database,identity["character"])
            check(after[3:5] == before_character[3:5],"takeover duplicated/lost exp or gold")
            check(database.query("SELECT slot,item_id,count FROM inventory WHERE character_id=%d ORDER BY slot" % identifier) == inventory,
                  "takeover duplicated/lost inventory")
            elapsed = time.monotonic()-started
            print("PASS %s + two-standby race: one epoch increment, unique rewards/pickup, authenticated Gateway reconnect (%.2fs incl TTL)" % (mode,elapsed),flush=True)
            standbys[loser].stop(); gateway.stop(); standbys[winner].stop(); registry.stop()
        finally:
            if suspended and owner.process.poll() is None:
                suspend_owned(owner,True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("spawn","registry","gateway","mmoctl","fixture"):
        parser.add_argument("--"+name,type=Path,required=True)
    parser.add_argument("--case",choices=("all","gap","crash","suspend"),default="all")
    parser.add_argument("--timeout",type=float,default=25)
    parser.add_argument("--recovery-timeout",type=float,default=35)
    from pg_smoke_support import add_postgres_arguments
    add_postgres_arguments(parser)
    args = parser.parse_args()
    try:
        check(1 <= args.timeout <= 120 and 1 <= args.recovery_timeout <= 120,"invalid timeout")
        for name in ("spawn","registry","gateway","mmoctl","fixture"):
            setattr(args,name,getattr(args,name).resolve(strict=True))
        cases = ("gap","crash","suspend") if args.case == "all" else (args.case,)
        for mode in cases:
            with tempfile.TemporaryDirectory(prefix="mmo_standby_"+mode+"_") as directory:
                with PostgresFixture(args.db_url,args.psql,prefix="mmo_standby",timeout=args.timeout) as database:
                    exercise(args,database,Path(directory),mode)
        return 0
    except PostgresNotConfigured:
        print("SKIP PostgreSQL standby process fixture is not configured"); return 77
    except Exception as error:
        phase = error.phase if isinstance(error, StandbyStageFailure) else "unclassified"
        original = error.original if isinstance(error, StandbyStageFailure) else error
        frames = traceback.extract_tb(original.__traceback__)
        location = frames[-1] if frames else None
        print("FAIL owned standby process verification: %s at %s:%s; stage=%s" %
              (type(original).__name__, location.name if location else "unknown", location.lineno if location else 0, phase))
        print("Call path: " + " -> ".join("%s:%d" % (frame.name,frame.lineno) for frame in frames[-8:]))
        if isinstance(original, AssertionError) or (isinstance(original, TimeoutError) and str(original).startswith("deadline waiting for ")):
            print(str(original))
        return 1


if __name__ == "__main__":
    sys.exit(main())
