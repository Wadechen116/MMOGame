#!/usr/bin/env python3
"""Staged real Registry/Map/two-Gateway process validation.

Run with repository tests on PYTHONPATH. This scaffold owns its PG schema,
dynamic ports and children. The default all scenario requires real player combat/pickup through both
Gateways and admitted Map replacement with new player streams.
Each Map process uses a fresh admitted boot. Registry receipts prove current-owner
Resolve responses. --authenticated-upstream requires mTLS and RouteOpen on the
same Map listener used by every player stream; the default legacy L4 variant
explicitly opts into raw upstream TCP. No PostgreSQL HA or existing-connection
handoff claim is made.
"""
import argparse
from contextlib import ExitStack
import json
import math
import os
import re
import shutil
import struct
import time
from pathlib import Path
import sys
import tempfile

from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments
from pg_multi_process_smoke import (
    free_port, wait_for, names, register_enter, barrier, character, entities,
    events, drops, kills, region, ATTACK, MONSTER_SPAWN, MONSTER_DIE, ITEM_DROP, DIE,
)
from persistence_smoke import peer, login, create, logout
from server_smoke import HEARTBEAT, HEARTBEAT_ACK, MOVE, MOVED, PLAYER_MOVE, packet
from registry_bootstrap_smoke import Child, run_checked
from server_smoke import check, listening

DB_NOW = "(extract(epoch FROM clock_timestamp())*1000)::bigint"


ERROR = 1026


def report_errors(index, observed):
    """Print every S2C_Error a test client receives (bounded text; no secrets are carried in errors)."""
    for opcode, body in observed:
        if opcode == ERROR and len(body) >= 4:
            code = struct.unpack_from("<I", body)[0]
            text = body[4:132].split(b"\0", 1)[0].decode("ascii", "replace")
            print("INFO client%d S2C_Error %d %s" % (index, code, text), flush=True)


def decode_resolve_receipt(encoded):
    """Strict bounded ControlCodec v1 TLV oracle; never print raw payloads."""
    raw = bytes.fromhex(encoded)
    check(4 <= len(raw) <= 65536, "invalid persisted Resolve payload length")
    schema, count = struct.unpack_from("<HH", raw)
    check(schema == 1 and count <= 64, "invalid persisted Resolve schema/field count")
    fields, offset, previous = {}, 4, 0
    for _ in range(count):
        check(offset + 6 <= len(raw), "truncated persisted Resolve TLV header")
        tag, length = struct.unpack_from("<HI", raw, offset)
        offset += 6
        check(tag > previous and (tag <= 10 or tag >= 0x8000) and length <= len(raw) - offset,
              "invalid persisted Resolve TLV field")
        fields[tag] = raw[offset:offset + length]
        offset += length
        previous = tag
    check(offset == len(raw) and all(tag in fields for tag in range(1, 11)),
          "persisted successful Resolve is incomplete or has trailing bytes")
    widths = {1: 2, 2: 24, 3: 8, 4: 8, 5: 8, 6: 8, 8: 1, 9: 4, 10: 4}
    check(all(len(fields[tag]) == width for tag, width in widths.items()),
          "persisted Resolve field has wrong numeric width")
    check(struct.unpack("<H", fields[1])[0] == 0 and fields[8] == b"\1" and
          struct.unpack("<I", fields[9])[0] > 0 and struct.unpack("<I", fields[10])[0] > 0,
          "persisted successful Resolve lacks fresh ready authority")
    endpoint = fields[7]
    check(len(endpoint) in (7, 19) and ((endpoint[0] == 4 and len(endpoint) == 7) or
          (endpoint[0] == 6 and len(endpoint) == 19)), "persisted Resolve endpoint encoding is invalid")
    owner = tuple(struct.unpack("<Q", fields[tag])[0] for tag in (3, 4, 5))
    check(all(owner), "persisted Resolve owner identity is zero")
    return struct.unpack("<QQQ", fields[2]), owner, endpoint


def exercise(args, database, work):
    tls = work / "tls"
    tls.mkdir()
    run_checked([str(args.fixture), str(tls)], args.timeout)

    def policy(node, role):
        run_checked([str(args.mmoctl), "policy", "--db", database.db_url,
                     "--node", str(node), "--role", role, "--enabled", "true"], args.timeout)

    def admit(node, role, boot, grant, epoch):
        run_checked([str(args.mmoctl), "admit", "--db", database.db_url,
                     "--node", str(node), "--role", role, "--boot", str(boot),
                     "--grant-id", str(grant), "--expected-epoch", str(epoch),
                     "--ttl-ms", "60000"], args.timeout)

    for node, role, boot in ((2, "map", 200), (3, "gateway", 300), (4, "gateway", 400)):
        policy(node, role)
        admit(node, role, boot, node, 0)
    reserved = set()

    def port():
        for _ in range(20):
            chosen = free_port()
            if chosen not in reserved:
                reserved.add(chosen)
                return chosen
        raise RuntimeError("could not select distinct owned ports")

    registry_port, map_port, gateway_a_port, gateway_b_port = [port() for _ in range(4)]
    registry_command = [str(args.registry), "--db", database.db_url, "--listen", "127.0.0.1",
        "--port", str(registry_port), "--node-id", "1", "--boot-id", "100",
        "--ca", str(tls / "ca.crt"), "--cert", str(tls / "node1.crt"), "--key", str(tls / "node1.key"),
        "--peer", "2:Map", "--peer", "3:Gateway", "--peer", "4:Gateway",
        "--timeout-ms", "1000", "--max-workers", "8", "--max-requests", "4096"]

    def registry_flags(node):
        return ["--registry", "127.0.0.1:" + str(registry_port), "--registry-node-id", "1",
                "--registry-ca", str(tls / "ca.crt"), "--registry-cert", str(tls / ("node%d.crt" % node)),
                "--registry-key", str(tls / ("node%d.key" % node))]

    def map_command(boot):
        command = [str(args.spawn), "--db", database.db_url, "--port", str(map_port), "--node-id", "2",
                "--boot-id", str(boot), "--map-id", "701", "--monsters", "1", "--seed", "43",
                "--fixture-drop-item", "1", "--kdf-iterations", "1000", "--advertise-ip", "127.0.0.1",
                "--registry-wait-ms", "5000"] + registry_flags(2)
        if args.authenticated_upstream:
            command += ["--gateway-ca", str(tls / "ca.crt"), "--gateway-cert", str(tls / "node2.crt"),
                        "--gateway-key", str(tls / "node2.key"),
                        "--gateway-peer", "3@300", "--gateway-peer", "4@400"]
        return command

    def gateway_command(node, boot, player_port):
        # Actual tools/gateway_main.cpp CLI. Gateway has NO DB URL.
        command = [str(args.gateway), "--listen", "127.0.0.1", "--port", str(player_port),
                "--advertise-ip", "127.0.0.1", "--node-id", str(node), "--boot-id", str(boot),
                "--world-id", "1", "--map-id", "701", "--region-id", "1",
                "--allow-upstream", "2@127.0.0.1:" + str(map_port)] + registry_flags(node)
        if args.authenticated_upstream:
            command += ["--upstream-ca", str(tls / "ca.crt"),
                        "--upstream-cert", str(tls / ("node%d.crt" % node)),
                        "--upstream-key", str(tls / ("node%d.key" % node))]
        else:
            command += ["--allow-raw-upstream"]
        return command

    def proof_ready(boot, epoch):
        return database.scalar("SELECT count(*) FROM region_ready_proof p JOIN world_regions r "
            "USING(world_id,map_id,region_id) JOIN registry_nodes n ON n.node_id=p.owner_node "
            "WHERE p.world_id=1 AND p.map_id=701 AND p.region_id=1 AND p.owner_node=2 "
            "AND p.owner_boot=%d AND r.owner_boot=%d AND r.owner_node=2 AND p.owner_epoch=r.epoch "
            "AND n.active_boot=%d AND n.registration_epoch=%d AND p.registration_epoch=n.registration_epoch "
            "AND p.expires_db_ms>" % (boot, boot, boot, epoch) + DB_NOW +
            " AND r.lease_expires_ms>" + DB_NOW + " AND n.last_counter>0") == "1"

    with ExitStack() as stack:
        def start(command, label, player_port):
            check(not listening("127.0.0.1", player_port), "chosen owned port became occupied")
            child = stack.enter_context(Child(command, work, label, args.timeout))
            wait_for(lambda: child.live() and listening("127.0.0.1", player_port),
                     args.timeout, "owned " + label + " listener")
            return child

        registry = start(registry_command, "registry", registry_port)
        owner = start(map_command(200), "map200", map_port)
        wait_for(lambda: owner.live() and proof_ready(200, 1), args.timeout, "Map live fenced ready proof")
        first = start(gateway_command(3, 300, gateway_a_port), "gateway3", gateway_a_port)
        second = start(gateway_command(4, 400, gateway_b_port), "gateway4", gateway_b_port)
        wait_for(lambda: first.live() and second.live() and database.scalar(
            "SELECT count(*) FROM registry_nodes n JOIN registry_node_policy p USING(node_id) "
            "WHERE ((node_id=3 AND active_boot=300) OR (node_id=4 AND active_boot=400)) "
            "AND n.role=2 AND p.authorized_role=2 AND p.enabled AND registration_epoch=1") == "2",
            args.timeout, "two trusted Gateway registrations")
        print("PASS bootstrap: two independently admitted Gateway processes and one ready Map", flush=True)
        completed = {"phase": args.phase, "gateways": 2, "map_id": 701,
                     "authenticated_upstream": args.authenticated_upstream,
                     "transport": "mtls-route-open-v1" if args.authenticated_upstream else "raw-tcp",
                     "player_race_verified": False, "replacement_verified": False,
                     "map_boots": [200], "registration_epochs": [1], "resolved_current_owners_verified": False}

        def endpoint(player_port):
            return type("Endpoint", (), {"port": player_port, "timeout": args.timeout})()

        def through_gateway_ready(child, player_port):
            child.live()
            try:
                with peer("127.0.0.1", player_port, min(args.timeout, 0.5)) as probe:
                    probe.send(packet(HEARTBEAT, b"\1"))
                    return probe.wait(HEARTBEAT_ACK) == b"\1"
            except (OSError, EOFError, TimeoutError, AssertionError):
                return False

        def gateways_ready(map_boot):
            owner_epoch = region(database, 701)[2]
            expected_owner = (2, map_boot, owner_epoch)
            expected_endpoint = b"\4" + struct.pack("<H", map_port) + bytes((127, 0, 0, 1))
            def observed_current_resolve(node, gateway_boot):
                rows = database.query("SELECT encode(response_payload,'hex') FROM registry_request_log "
                    "WHERE node_id=%d AND boot_id=%d AND role=2 AND message_type=20 AND wire_status=0 "
                    "ORDER BY request_lo DESC LIMIT 128" % (node, gateway_boot))
                for row in rows:
                    resolved_region, resolved_owner, resolved_endpoint = decode_resolve_receipt(row[0])
                    if resolved_region == (1, 701, 1) and resolved_owner == expected_owner and resolved_endpoint == expected_endpoint:
                        return True
                return False
            # Same backend port alone cannot prove a new route was resolved.
            # Require a successful durable Registry response for each Gateway's
            # exact current boot, then a real end-to-end player-plane heartbeat.
            wait_for(lambda: first.live() and observed_current_resolve(3, 300), args.timeout, "Gateway3 current-owner Resolve receipt")
            wait_for(lambda: second.live() and observed_current_resolve(4, 400), args.timeout, "Gateway4 current-owner Resolve receipt")
            def installed_current_route(child):
                child.live()
                child.log.flush()
                # Numeric control metadata only; never disclose raw logs.
                selected = re.findall(rb"\[GATEWAY\] route owner_node=(\d+) owner_boot=(\d+) owner_epoch=(\d+) revision=(\d+)",
                                      child.log_path.read_bytes())
                return any(tuple(int(value) for value in entry[:3]) == expected_owner and int(entry[3]) > 0
                           for entry in selected)
            wait_for(lambda: installed_current_route(first), args.timeout, "Gateway3 installed current-owner route")
            wait_for(lambda: installed_current_route(second), args.timeout, "Gateway4 installed current-owner route")
            wait_for(lambda: through_gateway_ready(first, gateway_a_port), args.timeout, "Gateway3 forwards to current Map")
            wait_for(lambda: through_gateway_ready(second, gateway_b_port), args.timeout, "Gateway4 forwards to current Map")

        gateways_ready(200)  # Listener/registration or same-port TCP alone is insufficient.
        if args.phase == "all":
            identities = [names(), names()]
            gateway_ports = [gateway_a_port, gateway_b_port]
            # Create accounts over BOTH real Gateway paths. Combat preparation
            # is offline only; genuine wire attacks/pickups perform all rewards.
            for identity, player_port in zip(identities, gateway_ports):
                context, client, _ = register_enter(endpoint(player_port), identity["account"],
                                                     identity["password"], identity["character"])
                try:
                    logout(client)
                finally:
                    context.__exit__(None, None, None)
            owner.stop()
            check(not listening("127.0.0.1", map_port), "offline fixture Map still listens")
            ids = [int(character(database, identity["character"])[0]) for identity in identities]
            check(len(set(ids)) == 2, "Gateway paths selected the same persistent character")
            for identifier in ids:
                database.execute("BEGIN; UPDATE characters SET level=10,exp=0,gold=0,hp=450,mp=100,x=61,y=50,"
                    "data_version=data_version+1 WHERE id=%d; " % identifier +
                    "INSERT INTO equipment(character_id,equip_slot,item_id) VALUES(%d,0,5),(%d,1,9) " % (identifier, identifier) +
                    "ON CONFLICT(character_id,equip_slot) DO UPDATE SET item_id=excluded.item_id; COMMIT;")
            # v11 cx/cy checkpoints override the serialized position on restore.
            # Clear them while the Map is offline so this fixture owns its spawn.
            database.execute("UPDATE world_entities SET state=convert_to('m1 0 60.5 50 50','UTF8'),cx=NULL,cy=NULL "
                "WHERE world_id=1 AND map_id=701 AND region_id=1 AND entity_id=%d" % ((701 << 32) | 1))
            admit(2, "map", 201, 20, 1)
            owner = start(map_command(201), "map201_combat", map_port)
            completed["map_boots"].append(201); completed["registration_epochs"].append(2)
            wait_for(lambda: owner.live() and proof_ready(201, 2), args.timeout, "combat Map restored ready proof")
            gateways_ready(201)
            baselines = [character(database, identity["character"]) for identity in identities]

            def inventory_counts():
                return [int(database.scalar("SELECT coalesce(sum(count),0) FROM inventory WHERE character_id=%d AND item_id=1" % identifier))
                        for identifier in ids]

            initial_inventory = inventory_counts()
            clients, session_ids, packets = [], [], []

            def enter_existing(player_port, identity):
                context = peer("127.0.0.1", player_port, args.timeout)
                client = context.__enter__()
                stack.callback(context.__exit__, None, None, None)
                login(client, identity["account"], identity["password"])
                session_id = create(client, identity["character"], 0)
                observed = []
                deadline = time.monotonic() + args.timeout
                while True:
                    opcode, body = client.receive(deadline)
                    observed.append((opcode, body))
                    if opcode == MOVED and len(body) == PLAYER_MOVE.size and PLAYER_MOVE.unpack(body)[0] == session_id:
                        position = PLAYER_MOVE.unpack(body)
                        check(math.hypot(position[1] - 61, position[2] - 50) < 0.01,
                              "offline character position did not restore through Gateway")
                        break
                observed.extend(barrier(client))
                return context, client, session_id, observed

            for player_port, identity in zip(gateway_ports, identities):
                context, client, session_id, observed = enter_existing(player_port, identity)
                clients.append(client); session_ids.append(session_id); packets.append(observed)
            monsters = [[struct.unpack("<IBffHii", body) for opcode, body in observed
                         if opcode == MONSTER_SPAWN and len(body) == 23] for observed in packets]
            check(all(len(values) == 1 for values in monsters), "both Gateway players did not observe one real monster")
            check(monsters[0][0][:2] == monsters[1][0][:2] and monsters[0][0][4:] == monsters[1][0][4:] and monsters[0][0][0] == 1,
                  "Gateway entrances exposed different monster identity/state")
            check(len(entities(database, 701)) == 1 and len(kills(database, 701)) == 0,
                  "Gateway entrances created additional world/kill state")
            check(database.scalar("SELECT count(*) FROM character_leases WHERE character_id IN (%d,%d) " % tuple(ids) +
                "AND owner_node=2 AND owner_boot=201 AND expires_db_ms>" + DB_NOW) == "2",
                "Gateway players did not hold two live character leases on the same Map owner")
            print("PASS two live Gateway players observe the same persistent Map701 monster", flush=True)

            # Both heroes are within attack/pickup range of the fixed offline
            # monster. A one-hit fixture avoids RNG, but attack scheduling may
            # legitimately wait for an ordinary server cooldown.
            deadline = time.monotonic() + args.timeout
            next_attack = 0.0
            while time.monotonic() < deadline:
                if not any(opcode == MONSTER_DIE for opcode, _ in packets[0]) and time.monotonic() >= next_attack:
                    clients[0].send(packet(ATTACK, struct.pack("<I", 1)))
                    next_attack = time.monotonic() + 0.55
                for client, observed in zip(clients, packets):
                    observed.extend(barrier(client))
                if all(any(opcode == MONSTER_DIE for opcode, _ in observed) and
                       any(opcode == ITEM_DROP for opcode, _ in observed) for observed in packets):
                    break
                time.sleep(0.05)
            deaths = [[DIE.unpack(body) for opcode, body in observed if opcode == MONSTER_DIE and len(body) == DIE.size]
                      for observed in packets]
            item_packets = [[struct.unpack("<II32sBff", body) for opcode, body in observed
                             if opcode == ITEM_DROP and len(body) == 49] for observed in packets]
            check(all(len(values) == 1 for values in deaths) and deaths[0][0] == deaths[1][0] and
                  deaths[0][0] == (1, session_ids[0], 10, 5), "both Gateway players did not observe one matching committed death")
            check(all(len(values) == 1 for values in item_packets) and item_packets[0][0] == item_packets[1][0] and
                  item_packets[0][0][1] == 1, "both Gateway players did not observe the same known-item drop")
            durable_drop = drops(database, 701, positions=True)
            check(len(durable_drop) == 1 and durable_drop[0][2:5] == ("1", "1", "0"),
                  "wire drop lacks exactly one available durable item1")
            drop_wire = item_packets[0][0][0]
            check(drop_wire != 0 and math.hypot(item_packets[0][0][4] - 61, item_packets[0][0][5] - 50) < 3,
                  "drop fixture is outside pickup range")
            print("INFO drop wire=%d at (%.2f,%.2f), distance %.2f from both heroes" % (
                drop_wire, item_packets[0][0][4], item_packets[0][0][5],
                math.hypot(item_packets[0][0][4] - 61, item_packets[0][0][5] - 50)), flush=True)
            # The drop lands within +-1 of where the monster died, and the monster
            # may legitimately patrol/chase before the kill, so the drop can be
            # outside ATTACK_RANGE (2.0) of the spawn point; the Map then ignores
            # the pickup (no reply). Walk both heroes onto the drop first, with
            # ordinary server-validated moves, and walk back after the race so
            # the replacement phase still restores the fixture position.
            def walk_to(index, x, y):
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    clients[index].send(packet(MOVE, struct.pack("<ffB", x, y, 0)))
                    seen = barrier(clients[index])
                    packets[index].extend(seen)
                    own = [PLAYER_MOVE.unpack(body) for opcode, body in seen
                           if opcode == MOVED and len(body) == PLAYER_MOVE.size and PLAYER_MOVE.unpack(body)[0] == session_ids[index]]
                    if own and math.hypot(own[-1][1] - x, own[-1][2] - y) < 0.01:
                        return
                    time.sleep(0.05)
                raise TimeoutError("deadline waiting for hero %d to walk to (%.2f,%.2f)" % (index, x, y))
            for index in range(2):
                walk_to(index, item_packets[0][0][4], item_packets[0][0][5])
            packets = [[], []]
            # Enqueue both contenders before reading either result. Each goes
            # through its independent Gateway process to the same Map authority.
            for client in clients:
                client.send(packet(10, struct.pack("<I", drop_wire)))
            def picked_once():
                return int(database.scalar("SELECT count(*) FROM world_ground_items WHERE world_id=1 AND map_id=701 "
                    "AND region_id=1 AND taken_by>0")) == 1
            # "Busy..." 409s are the Map's documented retryable answer (a save or
            # world grant of the character is still being made durable, e.g. the
            # kill reward); a real client retries, so does this one (bounded).
            # Every other error (e.g. "Not your loot yet") is final.
            retries = [0, 0]
            def pickup_pulse():
                for index, (client, observed) in enumerate(zip(clients, packets)):
                    fresh = barrier(client)
                    report_errors(index, fresh)
                    observed.extend(fresh)
                    busy = any(opcode == ERROR and len(body) >= 8 and struct.unpack_from("<I", body)[0] == 409 and
                               body[4:8] == b"Busy" for opcode, body in fresh)
                    if busy:
                        check(retries[index] < 100, "pickup stayed Busy for 100 retries")
                        retries[index] += 1
                        client.send(packet(10, struct.pack("<I", drop_wire)))
            wait_for(picked_once, args.timeout, "one committed cross-Gateway pickup", pulse=pickup_pulse)
            for client, observed in zip(clients, packets):
                observed.extend(barrier(client))
            after_inventory = inventory_counts()
            increments = [after - before for after, before in zip(after_inventory, initial_inventory)]
            check(sorted(increments) == [0, 1], "one cross-Gateway race granted zero or multiple inventory copies")
            winner = increments.index(1)
            taken_by = int(drops(database, 701)[0][4])
            check(taken_by == ids[winner], "ground-item tombstone names a different inventory recipient")
            def pickup_replies_arrived():
                for client, observed in zip(clients, packets):
                    observed.extend(barrier(client))
                both_broadcasts = all(any(opcode == 1016 and len(body) == 8 and
                    struct.unpack("<II", body) == (drop_wire, session_ids[winner])
                    for opcode, body in observed) for observed in packets)
                winner_inventory = any(opcode == 1017 and len(body) == 46 and
                    struct.unpack_from("<I", body, 4)[0] == 1 and
                    struct.unpack_from("<I", body, 42)[0] == after_inventory[winner]
                    for opcode, body in packets[winner])
                return both_broadcasts and winner_inventory
            wait_for(pickup_replies_arrived, args.timeout, "committed pickup broadcasts and winner inventory reply")
            wire_recipients = {index for index, observed in enumerate(packets) if any(
                opcode == 1017 and len(body) == 46 and struct.unpack_from("<I", body, 4)[0] == 1 and
                struct.unpack_from("<I", body, 42)[0] == after_inventory[index] for opcode, body in observed)}
            check(wire_recipients == {winner}, "inventory wire acknowledgement was not confined to the durable winner")
            pickup_broadcasts = [[struct.unpack("<II", body) for opcode, body in observed if opcode == 1016 and len(body) == 8]
                                 for observed in packets]
            check(all((drop_wire, session_ids[winner]) in values for values in pickup_broadcasts),
                  "both Gateway clients did not observe the same committed pickup winner")
            check(len(kills(database, 701)) == 1, "cross-Gateway clients duplicated a monster reward latch")
            rewards = [character(database, identity["character"]) for identity in identities]
            check(all((int(row[3]), int(row[4])) == (int(base[3]) + (10 if index == 0 else 0),
                      int(base[4]) + (5 if index == 0 else 0)) for index, (row, base) in enumerate(zip(rewards, baselines))),
                  "cross-Gateway race duplicated or misplaced kill rewards")
            for index in range(2):
                walk_to(index, 61.0, 50.0)
            completed["player_race_verified"] = True
            print("PASS shared death/drop and two-Gateway pickup produce exactly one durable inventory recipient", flush=True)

            # Keep BOTH streams live until old owner shutdown. Reconnection is
            # explicit: never replay unknown player bytes into the new owner.
            old_region = region(database, 701)
            owner.stop()
            for client in clients:
                client.expect_closed()
            check(not listening("127.0.0.1", map_port), "old Map retained backend listener")
            before_entities, before_events = entities(database, 701), events(database, 701)
            before_kills, before_drops = kills(database, 701), drops(database, 701, positions=True)
            before_characters = [character(database, identity["character"]) for identity in identities]
            check(inventory_counts() == after_inventory, "old-owner shutdown changed committed inventory")
            admit(2, "map", 202, 21, 2)
            replacement = start(map_command(202), "map202", map_port)
            completed["map_boots"].append(202); completed["registration_epochs"].append(3)
            wait_for(lambda: replacement.live() and proof_ready(202, 3), args.timeout, "replacement Map202 fenced ready proof")
            new_region = region(database, 701)
            check(new_region[0:2] == (2, 202) and new_region[2] == old_region[2] + 1,
                  "same-port replacement did not acquire a new fenced owner epoch")
            # Parse only known numeric restore counters; never print raw logs.
            replacement.log.flush()
            restore_log = replacement.log_path.read_bytes().decode("utf-8", errors="replace")
            restored = re.search(r"\[WORLD\] authority for map \d+:.*\(new (\d+), dead (\d+), ignored (\d+)\) ground_items=(\d+)/(\d+)", restore_log)
            expected_dead = sum(row[3] == "f" for row in before_entities)
            check(restored is not None and tuple(int(value) for value in restored.groups()) == (0, expected_dead, 0, 0, 0),
                  "replacement generated a fresh world or restored an already-picked drop")
            check(kills(database, 701) == before_kills and drops(database, 701, positions=True) == before_drops,
                  "replacement changed committed kill or pickup history")
            check(events(database, 701)[:len(before_events)] == before_events,
                  "replacement lost or rewrote durable event history")
            check(inventory_counts() == after_inventory, "replacement regranted the picked item")
            gateways_ready(202)
            completed["resolved_current_owners_verified"] = True
            for index, (player_port, identity) in enumerate(zip(gateway_ports, identities)):
                _, current, _, observed = enter_existing(player_port, identity)
                check(not any(opcode == ITEM_DROP for opcode, _ in observed), "new Gateway stream revived an already-picked item")
                row = character(database, identity["character"])
                check(row[0] == before_characters[index][0] and row[3:5] == before_characters[index][3:5],
                      "replacement selected a different character or duplicated economy")
                logout(current)
            check(inventory_counts() == after_inventory and kills(database, 701) == before_kills,
                  "new Gateway logins duplicated committed inventory or rewards")
            first.live(); second.live()
            completed["replacement_verified"] = True
            print("PASS admitted Map202 restores same DB on same backend port; old streams close and new Gateway logins succeed", flush=True)
            replacement.stop()
        else:
            owner.stop()
        second.stop()
        first.stop()
        registry.stop()
    check(args.phase == "bootstrap" or (completed["player_race_verified"] and completed["replacement_verified"] and completed["resolved_current_owners_verified"] and
          completed["map_boots"] == [200, 201, 202] and completed["registration_epochs"] == [1, 2, 3]),
          "full Gateway scenario did not execute every required phase")
    print("RESULT " + json.dumps(completed), flush=True)


def keep_child_logs(directory):
    """On failure, copy the child process logs to $MMO_GATEWAY_KEEP_LOGS (opt-in; local operator directory)."""
    target = os.environ.get("MMO_GATEWAY_KEEP_LOGS")
    if not target:
        return
    destination = Path(tempfile.mkdtemp(prefix="gateway_fail_", dir=target))
    for log in Path(directory).rglob("*.log"):
        shutil.copy2(log, destination / log.name)
    print("INFO child logs kept in %s" % destination, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("spawn", "registry", "gateway", "mmoctl", "fixture"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--phase", choices=("bootstrap", "all"), default="all")
    parser.add_argument("--authenticated-upstream", action="store_true",
                        help="require mTLS/RouteOpen between both Gateways and every Map boot")
    parser.add_argument("--timeout", type=float, default=20)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    try:
        check(1 <= args.timeout <= 120, "invalid timeout")
        for name in ("spawn", "registry", "gateway", "mmoctl", "fixture"):
            setattr(args, name, getattr(args, name).resolve(strict=True))
        with tempfile.TemporaryDirectory(prefix="mmogame_gateway_") as directory:
            try:
                with PostgresFixture(args.db_url, args.psql, prefix="mmogame_gateway", timeout=args.timeout) as database:
                    exercise(args, database, Path(directory))
            except BaseException:
                keep_child_logs(Path(directory))
                raise
        return 0
    except PostgresNotConfigured:
        print("SKIP PostgreSQL gateway fixture is not configured")
        return 77
    except (OSError, RuntimeError, TimeoutError, ValueError, AssertionError, EOFError, struct.error):
        # No raw subprocess/log/conninfo diagnostics; case details are explicit above.
        error = sys.exc_info()[1]
        if isinstance(error, (TimeoutError, AssertionError)):
            print("FAIL reason: %s" % error)
        else:
            print("FAIL exception type: %s errno=%s" % (type(error).__name__, getattr(error, "winerror", None) or getattr(error, "errno", None)))
        print("FAIL staged Gateway process verification did not complete")
        return 1


if __name__ == "__main__":
    sys.exit(main())
