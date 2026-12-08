#!/usr/bin/env python3
"""Real player-wire guild rank/leader administration with durable DB oracles.

Creates three accounts in an own SQLite file, or an own PostgreSQL schema when
--db-url is supplied. The fixture explicitly lowers PBKDF2 to 1000 iterations
and disables monsters. Offline gold is test setup. Only this test's game child,
ports and database/schema are managed; raw logs/conninfo/passwords are not shown.
"""

import argparse
from contextlib import ExitStack, nullcontext
from pathlib import Path
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from durability_smoke import free_port
from guild_smoke import (
    GUILD_CREATE, GUILD_JOIN, GUILD_INFO, MEMBER_UPDATE, ERROR, INFO, MEMBER,
    database_state, enter, heartbeat_barrier, member_event, prepare_accounts,
    read_info, wait_state,
)
from persistence_smoke import OwnedServer, logout, peer
from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments
from server_smoke import check, packet, text32

SET_RANK, TRANSFER_LEADER = 21, 22
ROLES = ("leader", "member", "outsider")


def drain(clients):
    for client in clients.values():
        heartbeat_barrier(client)


def snapshot(client, guild_id, master_session, ranks, member_count):
    """Consume one authoritative snapshot/update set without discarding siblings."""
    deadline = time.monotonic() + client.timeout
    current_info = None
    updated = {}
    while True:
        opcode, body = client.receive(deadline)
        if opcode == ERROR:
            check(len(body) == 132, "guild admin error has wrong body size")
            raise AssertionError("guild admin returned error code %d" % struct.unpack_from("<I", body)[0])
        if opcode == GUILD_INFO:
            check(len(body) == INFO.size, "guild info has wrong body size")
            info = INFO.unpack(body)
            check(info[0] == guild_id and info[2] == master_session and info[4] == member_count,
                  "guild snapshot names wrong guild, master session or member count")
            current_info = info
        elif opcode == MEMBER_UPDATE:
            check(len(body) == MEMBER.size, "guild member update has wrong body size")
            update = MEMBER.unpack(body)
            check(update[0] == guild_id and update[1] == 0,
                  "guild administration returned a leave instead of an upsert")
            updated[update[2]] = update[4]
        if current_info is not None and all(updated.get(identifier) == rank for identifier, rank in ranks.items()):
            return current_info


def members_state(guild_id, durable_ids, ranks):
    return sorted((guild_id, durable_ids[role], rank) for role, rank in ranks.items())


def run_checks(server, names, timeout, postgres=None):
    db_source = postgres if postgres is not None else server.db_path
    prepare_accounts(server, names, timeout, postgres)
    prepared = database_state(db_source)
    durable_ids = {role: prepared["characters"][names[role + "_char"]][0] for role in ROLES}

    with ExitStack() as stack:
        # Burn several connection IDs explicitly: a mistaken cast from durable
        # character IDs must not accidentally select the intended live target.
        for _ in range(3):
            with peer(server.host, server.port, timeout) as probe:
                heartbeat_barrier(probe)
        clients = {role: stack.enter_context(peer(server.host, server.port, timeout)) for role in ROLES}
        sessions = {role: enter(clients[role], names[role], names["password"], names[role + "_char"], timeout)
                    for role in ROLES}
        check(all(sessions[role] != durable_ids[role] for role in ROLES),
              "fixture did not distinguish wire session IDs from persistent character IDs")
        leader, member, outsider = (clients[role] for role in ROLES)
        leader.send(packet(GUILD_CREATE, text32(names["guild"])))
        body = leader.wait(GUILD_INFO)
        check(len(body) == INFO.size, "guild creation returned malformed metadata")
        info = INFO.unpack(body)
        guild_id = info[0]
        check(guild_id != 0 and info[2] == sessions["leader"] and info[4] == 1,
              "guild creation did not bind the live leader session")
        member_event(leader, guild_id, 0, sessions["leader"])
        member.send(packet(GUILD_JOIN, struct.pack("<I", guild_id)))
        snapshot(member, guild_id, sessions["leader"], {sessions["leader"]: 3, sessions["member"]: 0}, 2)
        member_event(leader, guild_id, 0, sessions["member"])
        wait_state(db_source,
                   lambda state: state["guilds"] == [(guild_id, names["guild"], durable_ids["leader"])] and
                   state["memberships"] == members_state(guild_id, durable_ids, {"leader": 2, "member": 0}),
                   timeout, "initial durable two-member guild")
        drain(clients)

        def denied(actor, opcode, body, label):
            drain(clients)
            before = database_state(db_source)
            clients[actor].send(packet(opcode, body))
            error = clients[actor].wait(ERROR)
            check(len(error) == 132 and struct.unpack_from("<I", error)[0] == 409,
                  "guild refusal did not return the expected 409 error")
            heartbeat_barrier(clients[actor])
            check(database_state(db_source) == before, label + " mutated durable guild/gold state")

        denied("outsider", SET_RANK, struct.pack("<IB", sessions["member"], 1), "outsider rank change")
        denied("outsider", TRANSFER_LEADER, struct.pack("<I", sessions["member"]), "outsider leader transfer")
        denied("leader", SET_RANK, struct.pack("<IB", sessions["outsider"], 1), "nonmember target rank change")
        denied("leader", TRANSFER_LEADER, struct.pack("<I", sessions["outsider"]), "nonmember target leader transfer")
        denied("leader", SET_RANK, struct.pack("<IB", sessions["leader"], 1), "self rank change")
        denied("leader", TRANSFER_LEADER, struct.pack("<I", sessions["leader"]), "self leader transfer")
        denied("leader", SET_RANK, struct.pack("<IB", 0xffffffff, 1), "unknown target rank change")
        denied("leader", TRANSFER_LEADER, struct.pack("<I", 0xffffffff), "unknown target leader transfer")
        print("PASS outsiders and cross-membership targets are refused without DB mutation", flush=True)

        outsider.send(packet(GUILD_JOIN, struct.pack("<I", guild_id)))
        snapshot(outsider, guild_id, sessions["leader"],
                 {sessions["leader"]: 3, sessions["member"]: 0, sessions["outsider"]: 0}, 3)
        for role in ("leader", "member"):
            member_event(clients[role], guild_id, 0, sessions["outsider"])
        wait_state(db_source,
                   lambda state: state["memberships"] == members_state(
                       guild_id, durable_ids, {"leader": 2, "member": 0, "outsider": 0}),
                   timeout, "third durable guild member")
        # Target a THIRD non-leader member, not self/the leader: a refusal must
        # actually depend on actor permissions, not a separate target guard.
        denied("member", SET_RANK, struct.pack("<IB", sessions["outsider"], 1), "ordinary member rank change")
        denied("member", TRANSFER_LEADER, struct.pack("<I", sessions["outsider"]), "ordinary member leader transfer")
        print("PASS ordinary member cannot administer a third valid guild member", flush=True)

        def rank_change(actor, target, rank, expected_leader):
            drain(clients)
            clients[actor].send(packet(SET_RANK, struct.pack("<IB", sessions[target], rank)))
            for client in clients.values():
                snapshot(client, guild_id, sessions[expected_leader], {sessions[target]: rank}, 3)
            return wait_state(db_source,
                              lambda state: state["guilds"] == [(guild_id, names["guild"], durable_ids[expected_leader])] and
                              (guild_id, durable_ids[target], rank) in state["memberships"],
                              timeout, "durable rank and unchanged leader")

        rank_change("leader", "member", 1, "leader")
        denied("member", SET_RANK, struct.pack("<IB", sessions["outsider"], 1), "officer rank change")
        denied("member", TRANSFER_LEADER, struct.pack("<I", sessions["outsider"]), "officer leader transfer")
        rank_change("leader", "member", 0, "leader")
        rank_change("leader", "member", 1, "leader")
        print("PASS leader promotion/demotion persists and broadcasts Officer/Member ranks; officer is not leader", flush=True)

        drain(clients)
        leader.send(packet(TRANSFER_LEADER, struct.pack("<I", sessions["member"])))
        for client in clients.values():
            snapshot(client, guild_id, sessions["member"],
                     {sessions["leader"]: 1, sessions["member"]: 3}, 3)
        transferred = wait_state(
            db_source,
            lambda state: state["guilds"] == [(guild_id, names["guild"], durable_ids["member"])] and
            state["memberships"] == members_state(guild_id, durable_ids, {"leader": 1, "member": 2, "outsider": 0}),
            timeout, "one durable leader with former leader demoted to officer")
        denied("leader", SET_RANK, struct.pack("<IB", sessions["outsider"], 1), "former leader rank change")
        denied("leader", TRANSFER_LEADER, struct.pack("<I", sessions["outsider"]), "former leader second transfer")
        check(database_state(db_source) == transferred, "former leader changed state after definitive transfer")
        print("PASS transfer atomically changes durable leader and both wire ranks; former leader loses authority", flush=True)
        for client in clients.values():
            logout(client)
    server.stop()
    check(database_state(db_source) == transferred, "logout changed committed guild leadership/ranks/gold")
    server.start()

    with ExitStack() as stack:
        clients = {}
        sessions = {}
        # New durable leader enters first so the restored masterId is online.
        for role in ("member", "leader", "outsider"):
            client = stack.enter_context(peer(server.host, server.port, timeout))
            clients[role] = client
            sessions[role] = enter(client, names[role], names["password"], names[role + "_char"], timeout)
            restored = read_info(client, guild_id)
            check(restored[2] == sessions["member"] and restored[4] == 3 and
                  restored[3].split(b"\0", 1)[0] == names["member_char"].encode("ascii"),
                  "restart restored old leader, wrong master session/name or lost membership")
            expected_rank = {"member": 3, "leader": 1, "outsider": 0}[role]
            update = member_event(client, guild_id, 0, sessions[role])
            check(update[4] == expected_rank, "restart restored wrong player-facing guild rank")
        check(database_state(db_source) == transferred, "restart rewrote durable guild state")
        denied("leader", SET_RANK, struct.pack("<IB", sessions["outsider"], 1), "restored former leader rank change")
        denied("leader", TRANSFER_LEADER, struct.pack("<I", sessions["outsider"]), "restored former leader transfer")
        final = rank_change("member", "leader", 0, "member")
        check(final["memberships"] == members_state(guild_id, durable_ids, {"leader": 0, "member": 2, "outsider": 0}),
              "restored new leader did not retain administration authority")
        for role in ROLES:
            expected_gold = prepared["characters"][names[role + "_char"]][1] - (1000 if role == "leader" else 0)
            check(final["characters"][names[role + "_char"]][1] == expected_gold,
                  "guild administration unexpectedly charged or minted gold")
        for client in clients.values():
            logout(client)
    server.stop()
    check(database_state(db_source) == final, "final shutdown changed durable guild administration state")
    print("PASS restart preserves leadership/ranks, former leader remains denied and new leader can administer", flush=True)
    print("RESULT guild_admin_smoke: real wire, three durable characters, transfer and restart verified", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--port", type=int)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 30:
        parser.error("timeout must be 1..30 seconds")
    if args.port is not None and not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    suffix = uuid.uuid4().hex[:8]
    names = {"suffix": suffix, "password": "admin_pw_" + suffix, "guild": "ga" + suffix}
    for role, prefix in (("leader", "al"), ("member", "am"), ("outsider", "ao")):
        names[role] = prefix + "_" + suffix
        names[role + "_char"] = prefix + suffix
    server = None
    try:
        with tempfile.TemporaryDirectory(prefix="mmogame_guild_admin_") as temporary, tempfile.TemporaryFile() as log:
            work = Path(temporary)
            fixture = (PostgresFixture(args.db_url, args.psql, prefix="mmo_guild_admin", timeout=args.timeout)
                       if args.db_url is not None else nullcontext(None))
            with fixture as postgres:
                try:
                    server = OwnedServer(args.spawn.resolve(strict=True), work / "guild_admin.db", "127.0.0.1",
                                         args.port or free_port(), args.timeout, log,
                                         extra_args=("--kdf-iterations", "1000", "--monsters", "0"),
                                         db_url=postgres.db_url if postgres is not None else None)
                    server.start()
                    run_checks(server, names, args.timeout, postgres)
                finally:
                    # Always stop the exact owned child before dropping our schema.
                    if server is not None:
                        server.stop()
        return 0
    except PostgresNotConfigured:
        print("SKIP guild_admin_smoke: PostgreSQL fixture configuration is unset", flush=True)
        return 77
    except (OSError, EOFError, AssertionError, RuntimeError, ValueError, sqlite3.Error, subprocess.SubprocessError) as error:
        # Static check descriptions and exception categories only. Never print
        # captured child logs, argv, SQL or connection strings in either mode.
        description = str(error) if isinstance(error, (AssertionError, TimeoutError)) else type(error).__name__
        print("FAIL guild_admin_smoke: " + description, file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
