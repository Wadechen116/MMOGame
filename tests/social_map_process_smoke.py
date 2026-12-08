#!/usr/bin/env python3
"""Own Registry, Social and two real Map processes: durable player chat across maps."""
import argparse
from contextlib import ExitStack
import os
import json
import secrets
from pathlib import Path
import struct
import sys
import tempfile
import traceback
from types import SimpleNamespace

from guild_smoke import read_info
from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments, sql_literal
from pg_multi_process_smoke import free_port, wait_for, names, register_enter
from persistence_smoke import peer, login, create, logout
from registry_bootstrap_smoke import Child, run_checked
from server_smoke import check, listening, packet, text32, player_packet, MOVED, PLAYER_MOVE

READY = struct.Struct("<HQQ")
DELIVERY = struct.Struct("<QQQQQQBQ32sH512s")
DB_NOW = "(extract(epoch FROM clock_timestamp())*1000)::bigint"


def negotiate(client):
    client.send(packet(24, struct.pack("<H", 1)))
    body = client.wait(1029)
    check(len(body) == READY.size, "wrong SocialReady size")
    version, world, character = READY.unpack(body)
    check(version == 1 and world == 1 and character > 0, "real Map social bridge not available")
    return character


def publish(client, scope, text, recipient=""):
    encoded = text.encode("utf-8")
    check(0 < len(encoded) <= 512, "invalid test text length")
    client.send(packet(25, struct.pack("<B32sH512s", scope, text32(recipient), len(encoded), encoded)))


def receive(client, expected):
    while True:
        body = client.wait(1028)
        check(len(body) == DELIVERY.size, "wrong player delivery size")
        value = DELIVERY.unpack(body)
        check(0 < value[9] <= 512, "invalid delivered UTF-8 length")
        text = value[10][:value[9]].decode("utf-8")
        if text == expected:
            return value


def receipt(client, delivery, corrupt=False):
    world, recipient, _, hi, lo, sequence = delivery[:6]
    client.send(packet(23, struct.pack("<QQQQQ", world, recipient, hi, lo, sequence + int(corrupt))))


def qt_recipient(args, database, work, stack, map_port, sender):
    """The Qt UI's receipt is the only operation allowed to Ack this message."""
    environment = os.environ.copy()
    environment["MMO_QT_SOCIAL_PASSWORD"] = secrets.token_hex(12)
    environment["QT_QPA_PLATFORM"] = "offscreen"
    environment.pop("QT_PLUGIN_PATH", None)
    environment.pop("QT_QPA_PLATFORM_PLUGIN_PATH", None)
    if os.name == "nt":
        import ctypes
        buffer = ctypes.create_unicode_buffer(32768)
        check(ctypes.windll.kernel32.GetWindowsDirectoryW(buffer, len(buffer)) > 0, "Windows directory unavailable")
        environment["PATH"] = os.pathsep.join((str(Path(buffer.value)/"System32"), buffer.value))
        environment["SystemRoot"] = buffer.value
    release = work / "qt-social-release"
    render = args.render.resolve() if args.render else work / "qt-social.png"
    render.parent.mkdir(parents=True, exist_ok=True)
    command = [str(args.qt_client), "--smoke", "--register", "--host", "127.0.0.1", "--port", str(map_port),
        "--account", "qt_social_recipient", "--character", "QtCourier", "--password-env", "MMO_QT_SOCIAL_PASSWORD",
        "--require-social", "--smoke-release-file", str(release), "--timeout-ms", "30000", "--render", str(render)]
    qt = stack.enter_context(Child(command, work, "qt_recipient", args.timeout, env=environment))
    wait_for(lambda: database.scalar("SELECT count(*) FROM characters c JOIN character_leases l ON l.character_id=c.id "
        "WHERE c.name='QtCourier' AND c.map_id=702 AND l.owner_node=4 AND l.expires_db_ms>"+DB_NOW) == "1",
        args.timeout, "Qt recipient login", pulse=qt.live)
    publish(sender, 1, "Qt 視窗跨地圖收件與確認 ✓", "QtCourier")
    wait_for(lambda: database.scalar("SELECT count(*) FROM social_messages") == "3" and
             database.scalar("SELECT count(*) FROM social_outbox WHERE state=1") == "4" and
             database.scalar("SELECT count(*) FROM social_inbox") == "4",
             args.timeout, "real Qt display receipt committed", pulse=qt.live)
    # Success is released only after the database proves the UI receipt. There
    # is no timing-based sleep and no synthetic test-side Ack for QtCourier.
    release.write_text("durable UI receipt observed\n", encoding="utf-8")
    qt.wait_code(0)
    reports = [json.loads(line) for line in qt.log_path.read_bytes().decode("utf-8", errors="replace").splitlines() if line.startswith('{"')]
    check(reports and reports[-1].get("ok") and reports[-1].get("socialReady") and
          reports[-1].get("socialDeliveries") == 1 and reports[-1].get("socialReceipts", 0) >= 1,
          "Qt UI did not display/confirm the unique Social delivery")
    check(render.is_file() and render.stat().st_size > 1000, "Qt Social screenshot missing")
    print("PASS standalone Windows Qt: real cross-map UTF-8 display once, UI receipt durably Acked, screenshot saved", flush=True)


def exercise(args, database, work):
    tls = work / "tls"
    tls.mkdir()
    run_checked([str(args.fixture), str(tls), "--nodes", "4"], args.timeout)
    ports = set()
    while len(ports) < 4:
        ports.add(free_port())
    registry_port, social_port, first_port, second_port = sorted(ports)
    for node, role, boot in ((2, "map", 200), (3, "social", 300), (4, "map", 400)):
        run_checked([str(args.mmoctl), "policy", "--db", database.db_url, "--node", str(node),
                     "--role", role, "--enabled", "true"], args.timeout)
        run_checked([str(args.mmoctl), "admit", "--db", database.db_url, "--node", str(node),
                     "--role", role, "--boot", str(boot), "--grant-id", str(node),
                     "--expected-epoch", "0", "--ttl-ms", "60000"], args.timeout)
    registry_command = [str(args.registry), "--db-env", "MMO_SOCIAL_MAP_TEST_DB", "--listen", "127.0.0.1",
        "--port", str(registry_port), "--node-id", "1", "--boot-id", "100", "--ca", str(tls/"ca.crt"),
        "--cert", str(tls/"node1.crt"), "--key", str(tls/"node1.key"), "--peer", "2:Map",
        "--peer", "3:Social", "--peer", "4:Map", "--max-workers", "6", "--max-requests", "4096", "--timeout-ms", "1000"]
    social_command = [str(args.social), "--db-env", "MMO_SOCIAL_MAP_TEST_DB", "--world-id", "1", "--node-id", "3",
        "--boot-id", "300", "--listen", "127.0.0.1", "--advertise-ip", "127.0.0.1", "--port", str(social_port),
        "--ca", str(tls/"ca.crt"), "--cert", str(tls/"node3.crt"), "--key", str(tls/"node3.key"),
        "--peer", "2", "--peer", "4", "--registry-ip", "127.0.0.1", "--registry-port", str(registry_port),
        "--registry-node-id", "1", "--registry-ca", str(tls/"ca.crt"), "--registry-cert", str(tls/"node3.crt"),
        "--registry-key", str(tls/"node3.key"), "--timeout-ms", "1000", "--max-workers", "4", "--max-requests", "64"]

    def map_command(node, boot, map_id, port):
        return [str(args.spawn), "--db", database.db_url, "--port", str(port), "--map-id", str(map_id),
            "--node-id", str(node), "--boot-id", str(boot), "--monsters", "0", "--kdf-iterations", "1000",
            "--registry", "127.0.0.1:"+str(registry_port), "--registry-node-id", "1", "--registry-ca", str(tls/"ca.crt"),
            "--registry-cert", str(tls/("node%d.crt" % node)), "--registry-key", str(tls/("node%d.key" % node)),
            "--advertise-ip", "127.0.0.1", "--social-ip", "127.0.0.1", "--social-port", str(social_port),
            "--social-node-id", "3", "--social-boot-id", "300", "--social-world-id", "1", "--social-ca", str(tls/"ca.crt"),
            "--social-cert", str(tls/("node%d.crt" % node)), "--social-key", str(tls/("node%d.key" % node))]

    old_environment = os.environ.get("MMO_SOCIAL_MAP_TEST_DB")
    os.environ["MMO_SOCIAL_MAP_TEST_DB"] = database.db_url
    try:
        with ExitStack() as stack:
            def start(command, label, port):
                child = stack.enter_context(Child(command, work, label, args.timeout))
                wait_for(lambda: child.live() and listening("127.0.0.1", port), args.timeout, label+" listener")
                return child
            registry = start(registry_command, "registry", registry_port)
            social = start(social_command, "social", social_port)
            first = start(map_command(2, 200, 701, first_port), "map701", first_port)
            second = start(map_command(4, 400, 702, second_port), "map702", second_port)
            a, b = names(), names()
            first_endpoint = SimpleNamespace(port=first_port, timeout=args.timeout)
            second_endpoint = SimpleNamespace(port=second_port, timeout=args.timeout)
            a_context, alice, _ = register_enter(first_endpoint, a["account"], a["password"], a["character"])
            stack.callback(a_context.__exit__, None, None, None)
            b_context, bob, _ = register_enter(second_endpoint, b["account"], b["password"], b["character"])
            stack.callback(b_context.__exit__, None, None, None)
            alice_id, bob_id = negotiate(alice), negotiate(bob)
            message = "跨地圖可靠私聊 — Qt delivery"
            publish(alice, 1, message, b["character"])
            original = receive(bob, message)
            check(original[:3] == (1, bob_id, alice_id) and original[6:8] == (1, bob_id), "delivery identity/scope mismatch")
            check(original[8].split(b"\0", 1)[0].decode("ascii") == a["character"], "persistent sender name lookup mismatch")
            check(database.query("SELECT state,seq FROM social_outbox") == [("0", "1")], "delivery auto-Acked before UI receipt")
            receipt(bob, original, corrupt=True)
            # Read the next durable replay, proving a forged receipt did not terminate it.
            replay = receive(bob, message)
            check(replay == original and database.scalar("SELECT state FROM social_outbox") == "0", "forged UI receipt changed durable outbox")
            logout(bob)
            wait_for(lambda: database.scalar("SELECT count(*) FROM character_leases WHERE character_id=%d AND expires_db_ms>" % bob_id+DB_NOW) == "0",
                     args.timeout, "recipient logout lease release")
            with peer("127.0.0.1", second_port, args.timeout) as returning:
                login(returning, b["account"], b["password"])
                session = create(returning, b["character"], 0)
                player_packet(returning, MOVED, session, PLAYER_MOVE)
                check(negotiate(returning) == bob_id, "reconnect changed persistent recipient")
                resumed = receive(returning, message)
                check(resumed == original, "new recipient lease changed logical delivery identity")
                receipt(returning, resumed)
                wait_for(lambda: database.scalar("SELECT state FROM social_outbox") == "1", args.timeout, "explicit UI receipt Ack")
                check(database.scalar("SELECT count(*) FROM social_messages") == "1" and
                      database.scalar("SELECT count(*) FROM social_inbox") == "1" and
                      database.scalar("SELECT sum(publishes) FROM social_sender_limits") == "1", "reconnect duplicated durable message/inbox/rate")
                print("PASS two real Maps: UTF-8 whisper, forged receipt refusal, reconnect/new lease replay, explicit UI Ack", flush=True)
                # Fund only the offline sender, then create/join a guild through real gameplay packets.
                logout(alice)
                wait_for(lambda: database.scalar("SELECT count(*) FROM character_leases WHERE character_id=%d AND expires_db_ms>" % alice_id+DB_NOW) == "0",
                         args.timeout, "sender logout lease release")
                database.execute("UPDATE characters SET gold=2000,data_version=data_version+1 WHERE id=%d" % alice_id)
                with peer("127.0.0.1", first_port, args.timeout) as leader:
                    login(leader, a["account"], a["password"])
                    session = create(leader, a["character"], 0); player_packet(leader, MOVED, session, PLAYER_MOVE); negotiate(leader)
                    leader.send(packet(12, text32("CrossMapGuild")))
                    guild_id = int(wait_for(lambda: database.scalar("SELECT COALESCE(min(id),0) FROM guilds WHERE name='CrossMapGuild'") != "0" and
                                           database.scalar("SELECT id FROM guilds WHERE name='CrossMapGuild'"), args.timeout, "durable guild creation"))
                    read_info(leader, guild_id)
                    returning.send(packet(13, struct.pack("<I", guild_id))); read_info(returning, guild_id)
                    guild_text = "跨地圖公會訊息 ✓"
                    publish(leader, 2, guild_text)
                    leader_copy, member_copy = receive(leader, guild_text), receive(returning, guild_text)
                    check(leader_copy[3:5] == member_copy[3:5] and leader_copy[6:8] == (2, guild_id) and
                          member_copy[6:8] == (2, guild_id), "guild fanout split logical message")
                    receipt(leader, leader_copy); receipt(returning, member_copy)
                    wait_for(lambda: database.scalar("SELECT count(*) FROM social_outbox WHERE state=0") == "0", args.timeout, "guild fanout UI receipts")
                    check(database.scalar("SELECT count(*) FROM social_messages") == "2" and
                          database.scalar("SELECT count(*) FROM social_outbox") == "3" and
                          database.scalar("SELECT count(*) FROM social_inbox") == "3", "guild fanout durable counts mismatch")
                    if args.qt_client:
                        logout(returning)
                        qt_recipient(args, database, work, stack, second_port, leader)
                    logout(leader)
                if not args.qt_client:
                    logout(returning)
            print("PASS real cross-map guild create/join/fanout and exact durable UI receipt counts", flush=True)
            first.stop(); second.stop(); social.stop(); registry.stop()
    finally:
        if old_environment is None:
            os.environ.pop("MMO_SOCIAL_MAP_TEST_DB", None)
        else:
            os.environ["MMO_SOCIAL_MAP_TEST_DB"] = old_environment


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("spawn", "registry", "social", "mmoctl", "fixture"):
        parser.add_argument("--"+name, type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=25)
    parser.add_argument("--qt-client", type=Path)
    parser.add_argument("--render", type=Path)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    try:
        check(1 <= args.timeout <= 120, "invalid timeout")
        for name in ("spawn", "registry", "social", "mmoctl", "fixture"):
            setattr(args, name, getattr(args, name).resolve(strict=True))
        if args.qt_client:
            args.qt_client = args.qt_client.resolve(strict=True)
        with tempfile.TemporaryDirectory(prefix="mmo_social_map_") as directory:
            with PostgresFixture(args.db_url, args.psql, prefix="mmo_social_map", timeout=args.timeout) as database:
                exercise(args, database, Path(directory))
        return 0
    except PostgresNotConfigured:
        print("SKIP PostgreSQL cross-map Social fixture is not configured"); return 77
    except Exception as error:
        frames = traceback.extract_tb(error.__traceback__)
        print("FAIL cross-map Social process: %s; %s" % (type(error).__name__, " -> ".join("%s:%d" % (frame.name, frame.lineno) for frame in frames[-8:])))
        if isinstance(error, AssertionError) or (isinstance(error, TimeoutError) and str(error).startswith("deadline waiting for ")):
            print(str(error))
        return 1


if __name__ == "__main__":
    sys.exit(main())
