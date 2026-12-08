#!/usr/bin/env python3
"""Real Registry + Social + Map-role test client, own PostgreSQL schema/children.

One-host service validation; no player UI, cross-PC or database HA claim.
"""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments
from pg_multi_process_smoke import free_port, wait_for
from registry_bootstrap_smoke import Child, run_checked
from server_smoke import check, listening


def exercise(args, database, work):
    tls = work / "tls"
    tls.mkdir()
    run_checked([str(args.fixture), str(tls)], args.timeout)
    ports = set()
    while len(ports) < 2:
        ports.add(free_port())
    registry_port, social_port = sorted(ports)
    for node, role in ((2, "map"), (3, "social")):
        run_checked([str(args.mmoctl), "policy", "--db", database.db_url,
                     "--node", str(node), "--role", role, "--enabled", "true"], args.timeout)
    run_checked([str(args.mmoctl), "admit", "--db", database.db_url, "--node", "2", "--role", "map",
                 "--boot", "200", "--grant-id", "2", "--expected-epoch", "0", "--ttl-ms", "60000"], args.timeout)
    registry_command = [str(args.registry), "--db-env", "MMO_SOCIAL_TEST_DB", "--listen", "127.0.0.1",
                        "--port", str(registry_port), "--node-id", "1", "--boot-id", "100",
                        "--ca", str(tls / "ca.crt"), "--cert", str(tls / "node1.crt"),
                        "--key", str(tls / "node1.key"), "--peer", "2:Map", "--peer", "3:Social",
                        "--max-workers", "4", "--max-requests", "4096", "--timeout-ms", "1000"]
    social_command = [str(args.social), "--db-env", "MMO_SOCIAL_TEST_DB", "--world-id", "1", "--node-id", "3",
                      "--boot-id", "300", "--listen", "127.0.0.1", "--advertise-ip", "127.0.0.1",
                      "--port", str(social_port), "--ca", str(tls / "ca.crt"), "--cert", str(tls / "node3.crt"),
                      "--key", str(tls / "node3.key"), "--peer", "2", "--registry-ip", "127.0.0.1",
                      "--registry-port", str(registry_port), "--registry-node-id", "1",
                      "--registry-ca", str(tls / "ca.crt"), "--registry-cert", str(tls / "node3.crt"),
                      "--registry-key", str(tls / "node3.key"), "--startup-ms", "5000", "--timeout-ms", "1000",
                      "--max-workers", "2", "--max-queued", "2", "--max-requests", "64"]
    previous = os.environ.get("MMO_SOCIAL_TEST_DB")
    os.environ["MMO_SOCIAL_TEST_DB"] = database.db_url
    try:
        with ExitStack() as stack:
            registry = stack.enter_context(Child(registry_command, work, "registry", args.timeout))
            wait_for(lambda: registry.live() and listening("127.0.0.1", registry_port),
                     args.timeout, "Registry listener")
            denied = stack.enter_context(Child(social_command, work, "social_unadmitted", args.timeout))
            denied.wait_code(4)
            check(not listening("127.0.0.1", social_port), "unadmitted Social opened a listener")
            print("PASS Social cannot self-admit and opens no listener before operator admission", flush=True)
            run_checked([str(args.mmoctl), "admit", "--db", database.db_url, "--node", "3", "--role", "social",
                         "--boot", "300", "--grant-id", "3", "--expected-epoch", "0", "--ttl-ms", "60000"], args.timeout)
            social = stack.enter_context(Child(social_command, work, "social", args.timeout))
            wait_for(lambda: social.live() and listening("127.0.0.1", social_port),
                     args.timeout, "registered Social listener")
            result = subprocess.run([str(args.client), "--ca", str(tls / "ca.crt"), "--cert", str(tls / "node2.crt"),
                                     "--key", str(tls / "node2.key"), "--registry-port", str(registry_port),
                                     "--social-port", str(social_port)], capture_output=True, timeout=args.timeout, check=False)
            check(result.returncode == 0, "independent Map-role service client failed")
            check(database.scalar("SELECT COUNT(*) FROM social_messages") == "1", "publish replay duplicated a message")
            check(database.query("SELECT state,seq FROM social_outbox") == [("1", "1")], "durable outbox Ack/sequence mismatch")
            check(database.scalar("SELECT COUNT(*) FROM social_inbox") == "1", "durable inbox duplicated or missing")
            check(database.query("SELECT pending_count,pending_bytes,last_seq FROM social_mailboxes") == [("0", "0", "1")],
                  "mailbox quota/sequence was not reclaimed exactly once")
            check(database.scalar("SELECT SUM(publishes) FROM social_sender_limits") == "1", "replay recharged sender rate")
            print("PASS real service processes: publish/reconnect/conflict/Poll/Accept/Ack with durable one-message oracles", flush=True)
            wait_for(lambda: int(database.scalar("SELECT COUNT(*) FROM registry_request_log WHERE node_id=3 AND boot_id=300 "
                                                "AND role=4 AND message_type=12 AND wire_status=0")) > 0,
                     args.timeout, "Social persistent authenticated heartbeat receipt", pulse=social.live)
            run_checked([str(args.mmoctl), "policy", "--db", database.db_url,
                         "--node", "3", "--role", "social", "--enabled", "false"], args.timeout)
            social.wait_code(4)
            check(not listening("127.0.0.1", social_port), "revoked Social retained a listener")
            check(database.scalar("SELECT COUNT(*) FROM social_messages") == "1", "revocation duplicated persisted chat")
            registry.stop()
            print("PASS Social heartbeat confirmed, operator revocation fail-stops process and listener", flush=True)
    finally:
        if previous is None:
            os.environ.pop("MMO_SOCIAL_TEST_DB", None)
        else:
            os.environ["MMO_SOCIAL_TEST_DB"] = previous


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("registry", "social", "client", "mmoctl", "fixture"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=25)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    try:
        check(1 <= args.timeout <= 120, "invalid timeout")
        for name in ("registry", "social", "client", "mmoctl", "fixture"):
            setattr(args, name, getattr(args, name).resolve(strict=True))
        with tempfile.TemporaryDirectory(prefix="mmo_social_process_") as directory:
            with PostgresFixture(args.db_url,args.psql,prefix="mmo_social_process",timeout=args.timeout) as database:
                exercise(args,database,Path(directory))
        return 0
    except PostgresNotConfigured:
        print("SKIP PostgreSQL Social process fixture is not configured")
        return 77
    except (OSError, RuntimeError, TimeoutError, ValueError, AssertionError, EOFError, subprocess.SubprocessError):
        print("FAIL Social service process verification did not complete")
        return 1


if __name__ == "__main__":
    sys.exit(main())
