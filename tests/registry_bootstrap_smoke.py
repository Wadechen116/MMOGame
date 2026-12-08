#!/usr/bin/env python3
"""Owned Registry/Map processes + real PostgreSQL admission/revocation smoke.

This is one-host deployment validation, not cross-PC or PostgreSQL HA. Test CA,
dynamic ports, child processes and PostgreSQL schema belong only to this test.
Captured output/commands are never printed: inherited credentials stay private.
"""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments
from pg_multi_process_smoke import free_port, wait_for, names, register_enter
from server_smoke import check, listening


class Child:
    def __init__(self, command, directory, label, timeout, *, env=None):
        self.timeout = timeout
        self.log_path = directory / (label + ".log")
        self.log = self.log_path.open("wb")
        try:
            self.process = subprocess.Popen(
                command, cwd=str(directory), stdout=self.log, stderr=subprocess.STDOUT, env=env,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0)
        except (OSError, ValueError):
            self.log.close()
            raise RuntimeError("owned Registry bootstrap child could not start") from None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        try:
            if self.process.poll() is None:
                try:
                    self.process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
                except OSError:
                    pass
                try:
                    self.process.wait(timeout=self.timeout)
                except subprocess.TimeoutExpired:
                    self.process.terminate()
                    try:
                        self.process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        self.process.kill()
                        self.process.wait(timeout=3)
        finally:
            self.log.close()

    def wait_code(self, expected):
        try:
            actual = self.process.wait(timeout=self.timeout)
        except subprocess.TimeoutExpired:
            raise RuntimeError("owned Registry bootstrap child did not exit before deadline") from None
        check(actual == expected, "owned Registry bootstrap child returned an unexpected exit code")

    def live(self):
        check(self.process.poll() is None, "owned Registry bootstrap child exited prematurely")
        return True

    def stop(self):
        self.live()
        self.process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
        self.wait_code(0)


def run_checked(command, timeout):
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                timeout=timeout, check=False)
    except (OSError, ValueError, subprocess.TimeoutExpired):
        raise RuntimeError("Registry bootstrap helper could not complete") from None
    check(result.returncode == 0, "Registry bootstrap helper refused its requested operation")
    return result.stdout


def exercise(args, database, work):
    tls = work / "tls"
    tls.mkdir()
    run_checked([str(args.fixture), str(tls)], args.timeout)
    operator = [str(args.mmoctl)]

    def policy(enabled):
        body = run_checked(operator + ["policy", "--db", database.db_url,
            "--node", "2", "--role", "map", "--enabled", "true" if enabled else "false"], args.timeout)
        try:
            result = json.loads(body)
        except (ValueError, UnicodeError):
            raise RuntimeError("operator returned invalid JSON") from None
        check(isinstance(result, dict), "operator returned unexpected JSON shape")

    def admit(boot, grant, epoch):
        run_checked(operator + ["admit", "--db", database.db_url, "--node", "2",
            "--boot", str(boot), "--grant-id", str(grant), "--role", "map",
            "--ttl-ms", "60000", "--expected-epoch", str(epoch)], args.timeout)

    policy(True)  # Trusted operator also migrates this unique test schema.
    registry_port = free_port()
    registry_command = [str(args.registry), "--db", database.db_url, "--listen", "127.0.0.1",
        "--port", str(registry_port), "--node-id", "1", "--boot-id", "100",
        "--ca", str(tls / "ca.crt"), "--cert", str(tls / "node1.crt"),
        "--key", str(tls / "node1.key"), "--peer", "2:Map", "--timeout-ms", "1000"]

    def map_command(boot, player_port):
        return [str(args.spawn), "--db", database.db_url, "--port", str(player_port),
            "--node-id", "2", "--boot-id", str(boot), "--map-id", "701", "--monsters", "1",
            "--seed", "43", "--kdf-iterations", "1000", "--advertise-ip", "127.0.0.1",
            "--registry", "127.0.0.1:" + str(registry_port), "--registry-node-id", "1",
            "--registry-ca", str(tls / "ca.crt"), "--registry-cert", str(tls / "node2.crt"),
            "--registry-key", str(tls / "node2.key"), "--registry-wait-ms", "5000"]

    now = "(extract(epoch FROM clock_timestamp())*1000)::bigint"

    def proof_ready(boot, epoch):
        return database.scalar(
            "SELECT count(*) FROM region_ready_proof p JOIN world_regions r USING(world_id,map_id,region_id) "
            "JOIN registry_nodes n ON n.node_id=p.owner_node WHERE p.map_id=701 AND p.owner_node=2 "
            "AND p.owner_boot=%d AND r.owner_node=2 AND r.owner_boot=%d AND p.owner_epoch=r.epoch "
            "AND p.registration_epoch=n.registration_epoch AND n.active_boot=%d AND n.registration_epoch=%d "
            "AND p.expires_db_ms>" % (boot, boot, boot, epoch) + now +
            " AND r.lease_expires_ms>" + now + " AND n.last_counter>0") == "1"

    with ExitStack() as stack:
        check(not listening("127.0.0.1", registry_port), "chosen Registry port is occupied")
        registry = stack.enter_context(Child(registry_command, work, "registry", args.timeout))
        wait_for(lambda: registry.live() and listening("127.0.0.1", registry_port),
                 args.timeout, "owned Registry listener")
        refused_port = free_port()
        check(not listening("127.0.0.1", refused_port), "chosen refused Map port is occupied")
        refused = stack.enter_context(Child(map_command(199, refused_port), work, "no_admission", args.timeout))
        refused.wait_code(4)
        check(not listening("127.0.0.1", refused_port), "unadmitted Map accepted players")
        check(database.scalar("SELECT count(*) FROM world_regions") == "0", "unadmitted Map acquired authority")
        check(database.scalar("SELECT count(*) FROM registry_boots") == "0", "unadmitted boot became registered")
        print("PASS unadmitted Map refused before player listener/authority", flush=True)

        admit(200, 1, 0)
        player_port = free_port()
        check(not listening("127.0.0.1", player_port), "chosen registered Map port is occupied")
        owner = stack.enter_context(Child(map_command(200, player_port), work, "registered_map", args.timeout))
        wait_for(lambda: owner.live() and listening("127.0.0.1", player_port),
                 args.timeout, "registered Map player listener")
        wait_for(lambda: owner.live() and proof_ready(200, 1),
            args.timeout, "registered authority, heartbeat and durable ready proof")
        check(database.scalar("SELECT consumed_epoch FROM registry_boot_admissions WHERE node_id=2 AND boot_id=200") == "1",
              "successful Register did not consume trusted admission")
        print("PASS registered Map owns matching live lease, heartbeat and durable ready proof", flush=True)

        print("CHECK Registry restart and Map heartbeat recovery", flush=True)
        counter_before = int(database.scalar("SELECT last_counter FROM registry_nodes WHERE node_id=2"))
        registry.stop()
        check(not listening("127.0.0.1", registry_port), "stopped Registry retained listener")
        registry = stack.enter_context(Child(registry_command, work, "registry_restarted", args.timeout))
        wait_for(lambda: registry.live() and listening("127.0.0.1", registry_port),
                 args.timeout, "restarted owned Registry listener")
        wait_for(lambda: owner.live() and proof_ready(200, 1) and
                 int(database.scalar("SELECT last_counter FROM registry_nodes WHERE node_id=2")) > counter_before,
                 args.timeout, "same Map reconnect and increasing heartbeat after Registry restart")
        check(database.scalar("SELECT count(*) FROM registry_boots WHERE node_id=2") == "1",
              "Registry reconnect created a second admitted boot")
        print("PASS Registry restart preserves Map registration epoch and advances persisted heartbeat counter", flush=True)

        # Create a real online character, then prove policy revocation fences
        # both world and character leases rather than only closing TLS.
        identity = names()
        endpoint = type("Endpoint", (), {"port": player_port, "timeout": args.timeout})()
        context, _, _ = register_enter(endpoint, identity["account"], identity["password"], identity["character"])
        stack.callback(context.__exit__, None, None, None)
        check(database.scalar("SELECT count(*) FROM character_leases WHERE owner_node=2 AND owner_boot=200 AND expires_db_ms>" + now) == "1",
              "registered Map did not hold its online character lease")
        policy(False)
        check(database.scalar("SELECT count(*) FROM region_ready_proof WHERE owner_node=2") == "0",
              "policy revocation retained ready proof")
        check(database.scalar("SELECT count(*) FROM world_regions WHERE owner_node=2 AND lease_expires_ms>" + now) == "0",
              "policy revocation retained live world authority")
        check(database.scalar("SELECT count(*) FROM character_leases WHERE owner_node=2 AND expires_db_ms>" + now) == "0",
              "policy revocation retained live character authority")
        owner.wait_code(4)
        check(not listening("127.0.0.1", player_port), "revoked Map retained player listener")
        print("PASS operator revocation fences world/character leases, removes proof and fail-stops Map", flush=True)

        rejected = stack.enter_context(Child(map_command(200, player_port), work, "disabled_boot", args.timeout))
        rejected.wait_code(4)
        policy(True)
        admit(201, 2, 1)
        replacement_port = free_port()
        check(not listening("127.0.0.1", replacement_port), "chosen replacement Map port is occupied")
        replacement = stack.enter_context(Child(map_command(201, replacement_port), work, "replacement_map", args.timeout))
        wait_for(lambda: replacement.live() and listening("127.0.0.1", replacement_port),
                 args.timeout, "admitted replacement Map")
        wait_for(lambda: replacement.live() and proof_ready(201, 2),
                 args.timeout, "replacement registration, world lease and ready proof")
        retired = stack.enter_context(Child(map_command(200, player_port), work, "retired_boot", args.timeout))
        retired.wait_code(4)
        replacement.stop()
        registry.stop()
        print("PASS retired boot refused and explicitly admitted new boot restores service", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("spawn", "registry", "mmoctl", "fixture"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=20)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    try:
        check(1 <= args.timeout <= 120, "invalid test timeout")
        for flag in ("spawn", "registry", "mmoctl", "fixture"):
            setattr(args, flag, getattr(args, flag).resolve(strict=True))
        with tempfile.TemporaryDirectory(prefix="mmogame_registration_") as directory:
            with PostgresFixture(args.db_url, args.psql, prefix="mmogame_reg_boot", timeout=int(args.timeout)) as database:
                exercise(args, database, Path(directory))
        print("registry_bootstrap_smoke: PASS; owned processes and schema cleaned")
        return 0
    except PostgresNotConfigured:
        print("registry_bootstrap_smoke: SKIP (PostgreSQL configuration unset)")
        return 77
    except Exception:
        print("registry_bootstrap_smoke: FAIL (private child/DB diagnostics withheld)", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
