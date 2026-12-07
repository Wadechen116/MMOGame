#!/usr/bin/env python3
"""Verify durable guild creation, membership and chat over real TCP.

Uses one isolated SQLite file by default, or an own-schema PostgreSQL fixture
with --db-url / MMO_TEST_DB_URL. Owns the spawned server only. Offline SQL gold
grants are explicit test setup, never a gameplay or administration API.
"""

import argparse
from contextlib import ExitStack, closing, nullcontext
import json
from pathlib import Path
import sqlite3
import struct
import sys
import tempfile
import time
import uuid

from durability_smoke import free_port, snapshot, wait_until
from persistence_smoke import OwnedServer, credentials, create, logout, peer
from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments, sql_literal
from server_smoke import LOGIN, REGISTER, HEARTBEAT, HEARTBEAT_ACK, check, packet, text32

GUILD_CREATE, GUILD_JOIN, GUILD_LEAVE, GUILD_CHAT = 12, 13, 14, 17
GUILD_INFO, MEMBER_UPDATE, CHAT_MESSAGE, ERROR = 1020, 1021, 1022, 1026
INFO = struct.Struct("<I32sI32sIIHI")
MEMBER = struct.Struct("<IBI32sB")
CHAT = struct.Struct("<I32s256s")


def database_state(db_path):
    if isinstance(db_path, PostgresFixture):
        # One SQL statement gives all three tables the same PostgreSQL snapshot.
        # JSON preserves integer/text types without imposing psql output parsing
        # on the gameplay assertions below.
        value = db_path.scalar("""
            SELECT jsonb_build_object(
                'characters', COALESCE((SELECT jsonb_object_agg(name, jsonb_build_array(id, gold))
                    FROM characters), '{}'::jsonb),
                'guilds', COALESCE((SELECT jsonb_agg(jsonb_build_array(id, name, leader_id) ORDER BY id)
                    FROM guilds), '[]'::jsonb),
                'memberships', COALESCE((SELECT jsonb_agg(jsonb_build_array(guild_id, character_id, rank)
                    ORDER BY guild_id, character_id) FROM guild_members), '[]'::jsonb))
        """)
        state = json.loads(value)
        return {"characters": {name: tuple(record) for name, record in state["characters"].items()},
                "guilds": [tuple(record) for record in state["guilds"]],
                "memberships": [tuple(record) for record in state["memberships"]]}
    with closing(sqlite3.connect(str(db_path), timeout=0.5, isolation_level=None)) as database:
        database.execute("BEGIN")
        characters = database.execute("SELECT name, id, gold FROM characters ORDER BY id").fetchall()
        guilds = database.execute("SELECT id, name, leader_id FROM guilds ORDER BY id").fetchall()
        memberships = database.execute(
            "SELECT guild_id, character_id, rank FROM guild_members ORDER BY guild_id, character_id").fetchall()
        database.execute("COMMIT")
        return {"characters": {name: (identifier, gold) for name, identifier, gold in characters},
                "guilds": guilds, "memberships": memberships}


def wait_state(db_path, predicate, timeout, description):
    def probe():
        state = database_state(db_path)
        return state if predicate(state) else None
    return wait_until(probe, time.monotonic() + timeout, description)


def read_info(client, guild_id):
    body = client.wait(GUILD_INFO, lambda value: len(value) == INFO.size
                       and struct.unpack_from("<I", value)[0] == guild_id)
    return INFO.unpack(body)


def member_event(client, guild_id, action, session_id):
    def matches(value):
        if len(value) != MEMBER.size:
            return False
        event = MEMBER.unpack(value)
        return event[:3] == (guild_id, action, session_id)
    return MEMBER.unpack(client.wait(MEMBER_UPDATE, matches))


def expect_error(client):
    deadline = time.monotonic() + client.timeout
    while True:
        opcode, body = client.receive(deadline)
        if opcode == GUILD_INFO:
            check(len(body) == INFO.size and INFO.unpack(body)[0] == 0,
                  "failed guild operation unexpectedly returned a successful guild snapshot")
        if opcode == ERROR:
            check(len(body) == 132, "guild error packet has wrong size")
            return


def heartbeat_barrier(client, forbidden=()):
    client.send(packet(HEARTBEAT, b"\1"))
    deadline = time.monotonic() + client.timeout
    while True:
        opcode, body = client.receive(deadline)
        check(opcode not in forbidden, "outsider received guild-only traffic")
        if opcode == HEARTBEAT_ACK:
            check(body == b"\1", "invalid heartbeat barrier acknowledgement")
            return


def enter(client, account, password, character, timeout):
    deadline = time.monotonic() + timeout
    def attempt():
        result = credentials(client, LOGIN, account, password)
        return result[1] if result[0] == 1 else None
    session_id = wait_until(attempt, deadline, "account login after durable logout")
    identifier = create(client, character, 0)
    check(identifier == session_id, "legacy character/session identity differs")
    snapshot(client, identifier)  # Drain the initial self-position snapshot.
    return identifier


def prepare_accounts(server, names, timeout, postgres=None):
    db_source = postgres if postgres is not None else server.db_path
    for role in ("leader", "member", "outsider"):
        with peer(server.host, server.port, timeout) as client:
            result = credentials(client, REGISTER, names[role], names["password"])
            check(result[0] == 1, "failed to register " + role)
            enter(client, names[role], names["password"], names[role + "_char"], timeout)
            logout(client)
    def all_saved(state):
        return all(names[role + "_char"] in state["characters"] for role in ("leader", "member", "outsider"))
    wait_state(db_source, all_saved, timeout, "all test characters saved")
    # Read the actual saved starting stats, not merely existence of the INSERT,
    # before editing gold; a queued initial Save must not overwrite our grants.
    def initialized():
        if postgres is not None:
            return int(postgres.scalar("SELECT count(*) FROM characters WHERE hp > 0 AND map_id = 1")) == 3
        with closing(sqlite3.connect(str(server.db_path), timeout=0.5)) as database:
            rows = database.execute("SELECT count(*) FROM characters WHERE hp > 0 AND map_id = 1").fetchone()[0]
            return rows == 3
    wait_until(initialized, time.monotonic() + timeout, "initialized starting records")
    # Restart drains queued saves and account fences before offline fixture SQL.
    server.stop()
    if postgres is not None:
        recipients = ", ".join(sql_literal(names[role + "_char"]) for role in ("leader", "outsider"))
        postgres.execute("BEGIN; UPDATE characters SET gold = 2000, data_version = data_version + 1 "
                         "WHERE name IN (%s); COMMIT;" % recipients)
        check(int(postgres.scalar("SELECT count(*) FROM characters WHERE name IN (%s) AND gold = 2000"
                                  % recipients)) == 2, "offline PostgreSQL guild gold fixture was not applied")
    else:
        with closing(sqlite3.connect(str(server.db_path), timeout=1, isolation_level=None)) as database:
            database.execute("BEGIN IMMEDIATE")
            database.executemany("UPDATE characters SET gold = 2000 WHERE name = ?",
                                 [(names["leader_char"],), (names["outsider_char"],)])
            database.execute("COMMIT")
    server.start()


def assert_unchanged(db_source, before, reason):
    check(database_state(db_source) == before, reason)


def guild_chat(sender, recipient, outsider, sender_id, text):
    sender.send(packet(GUILD_CHAT, text.encode("ascii").ljust(256, b"\0")))
    def matches(body):
        return len(body) == CHAT.size and CHAT.unpack(body)[0] == sender_id and \
            CHAT.unpack(body)[2].split(b"\0", 1)[0] == text.encode("ascii")
    sender.wait(CHAT_MESSAGE, matches)  # The server has processed and routed it.
    recipient.wait(CHAT_MESSAGE, matches)
    heartbeat_barrier(outsider, forbidden=(CHAT_MESSAGE,))


def run_guild_checks(server, names, timeout, postgres=None):
    db_source = postgres if postgres is not None else server.db_path
    prepare_accounts(server, names, timeout, postgres)
    with ExitStack() as stack:
        clients = {role: stack.enter_context(peer(server.host, server.port, timeout))
                   for role in ("leader", "member", "outsider")}
        identifiers = {role: enter(clients[role], names[role], names["password"], names[role + "_char"], timeout)
                       for role in clients}
        leader, member, outsider = (clients[role] for role in ("leader", "member", "outsider"))
        before = database_state(db_source)
        # A zero-gold character cannot create a guild.
        member.send(packet(GUILD_CREATE, text32("poor" + names["suffix"])))
        expect_error(member)
        assert_unchanged(db_source, before, "insufficient-gold create mutated persistent state")

        leader.send(packet(GUILD_CREATE, text32(names["guild"])))
        body = leader.wait(GUILD_INFO)
        check(len(body) == INFO.size, "guild info packet has wrong size")
        info = INFO.unpack(body)
        guild_id = info[0]
        check(guild_id != 0 and info[1].split(b"\0", 1)[0] == names["guild"].encode("ascii") and
              info[2] == identifiers["leader"] and info[4] == 1 and info[5] == 50,
              "created guild metadata is incorrect")
        member_event(leader, guild_id, 0, identifiers["leader"])
        leader_db = before["characters"][names["leader_char"]][0]
        member_db = before["characters"][names["member_char"]][0]
        state = wait_state(db_source, lambda s: s["guilds"] == [(guild_id, names["guild"], leader_db)]
                           and s["memberships"] == [(guild_id, leader_db, 2)]
                           and s["characters"][names["leader_char"]][1] == 1000,
                           timeout, "atomic guild creation and paid cost")
        print("PASS guild creation persists membership and deducts exactly 1000 gold", flush=True)

        leader.send(packet(GUILD_CREATE, text32("again" + names["suffix"])))
        expect_error(leader)
        assert_unchanged(db_source, state, "already-member create charged or changed state")
        outsider.send(packet(GUILD_JOIN, struct.pack("<I", 0xFFFFFFFF)))
        expect_error(outsider)
        assert_unchanged(db_source, state, "invalid-guild join mutated persistent state")
        outsider.send(packet(GUILD_CREATE, text32(names["guild"].upper())))
        expect_error(outsider)
        assert_unchanged(db_source, state, "failed duplicate-name create did not atomically roll back gold/membership")
        print("PASS invalid join and failed paid guild creation leave gold and membership unchanged", flush=True)

        member.send(packet(GUILD_JOIN, struct.pack("<I", guild_id)))
        joined = read_info(member, guild_id)
        check(joined[4] == 2, "join snapshot has wrong member count")
        member_event(leader, guild_id, 0, identifiers["member"])
        state = wait_state(db_source, lambda s: len(s["memberships"]) == 2 and
                           (guild_id, member_db, 0) in s["memberships"], timeout, "joined membership committed")
        member.send(packet(GUILD_JOIN, struct.pack("<I", guild_id)))
        expect_error(member)
        assert_unchanged(db_source, state, "duplicate join mutated gold or membership")
        guild_chat(leader, member, outsider, identifiers["leader"], "guild_" + names["suffix"])
        print("PASS guild join is durable, duplicate membership denied, chat excludes outsiders", flush=True)

        member.send(packet(GUILD_LEAVE))
        member_event(member, guild_id, 1, identifiers["member"])
        read_info(member, 0)
        member_event(leader, guild_id, 1, identifiers["member"])
        wait_state(db_source, lambda s: s["memberships"] == [(guild_id, leader_db, 2)],
                   timeout, "member leave committed")
        member.send(packet(GUILD_JOIN, struct.pack("<I", guild_id)))
        check(read_info(member, guild_id)[4] == 2, "rejoin did not restore membership")
        wait_state(db_source, lambda s: len(s["memberships"]) == 2, timeout, "rejoin committed")
        print("PASS member leave clears the client snapshot and persistent membership", flush=True)
        for client in clients.values():
            logout(client)
    server.stop()
    server.start()

    with ExitStack() as stack:
        clients = {role: stack.enter_context(peer(server.host, server.port, timeout))
                   for role in ("leader", "member", "outsider")}
        identifiers = {}
        for role in clients:
            identifiers[role] = enter(clients[role], names[role], names["password"], names[role + "_char"], timeout)
            if role != "outsider":
                restored = read_info(clients[role], guild_id)
                check(restored[4] == 2 and restored[1].split(b"\0", 1)[0] == names["guild"].encode("ascii"),
                      "restart failed to restore guild metadata/membership count")
        leader, member, outsider = (clients[role] for role in ("leader", "member", "outsider"))
        guild_chat(member, leader, outsider, identifiers["member"], "restored_" + names["suffix"])
        print("PASS process restart restores guild membership and guild-only chat routing", flush=True)
        leader.send(packet(GUILD_LEAVE))
        for role in ("leader", "member"):
            member_event(clients[role], guild_id, 1, identifiers[role])
            read_info(clients[role], 0)
        final = wait_state(db_source, lambda s: not s["guilds"] and not s["memberships"],
                           timeout, "leader leave disbands guild persistently")
        check(final["characters"][names["leader_char"]][1] == 1000 and
              final["characters"][names["outsider_char"]][1] == 2000,
              "guild lifecycle changed gold unexpectedly")
        for client in clients.values():
            logout(client)
    print("PASS leader leave disbands the guild and clears all online member snapshots", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True, metavar="SERVER_EXE")
    parser.add_argument("--port", type=int, help="default: choose an available local port")
    parser.add_argument("--timeout", type=float, default=10)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    if args.port is not None and not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    if not 1 <= args.timeout <= 30:
        parser.error("timeout must be 1..30 seconds")
    suffix = uuid.uuid4().hex[:8]
    names = {"suffix": suffix, "password": "guild_pw_" + suffix, "guild": "g" + suffix}
    for role, prefix in (("leader", "gl"), ("member", "gm"), ("outsider", "go")):
        names[role] = prefix + "_" + suffix
        names[role + "_char"] = prefix + suffix
    with tempfile.TemporaryDirectory(prefix="mmogame_guild_") as temporary:
        work = Path(temporary)
        log_path = work / "server.log"
        server = None
        with log_path.open("wb") as log:
            try:
                fixture = PostgresFixture(args.db_url, psql=args.psql) if args.db_url is not None else nullcontext(None)
                with fixture as postgres:
                    try:
                        options = {"db_url": postgres.db_url} if postgres is not None else {}
                        server = OwnedServer(args.spawn.resolve(strict=True), work / "guild.db", "127.0.0.1",
                                             args.port or free_port(), args.timeout, log, **options)
                        server.start()
                        run_guild_checks(server, names, args.timeout, postgres)
                        return 0
                    finally:
                        # Stop our child before PostgresFixture drops its own schema.
                        if server is not None:
                            server.stop()
            except PostgresNotConfigured:
                print("SKIP: PostgreSQL guild tests not configured; no checks ran", flush=True)
                return 77
            except (OSError, EOFError, AssertionError, RuntimeError, ValueError, sqlite3.Error) as error:
                print("FAIL: %s" % error, file=sys.stderr, flush=True)
                print(log_path.read_text(encoding="utf-8", errors="replace")[-8000:], file=sys.stderr)
                return 1


if __name__ == "__main__":
    sys.exit(main())
