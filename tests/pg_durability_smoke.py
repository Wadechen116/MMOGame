#!/usr/bin/env python3
"""Verify PostgreSQL failed-save recovery and live shutdown over real TCP.

Uses an isolated PostgreSQL schema and only its own server child. A nontransactional
sequence proves that the failing AFTER UPDATE trigger really executed. No running
database daemon or unrelated connection is stopped. Unconfigured PostgreSQL exits
77; a configured but unreachable backend fails.
"""

import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import uuid

from durability_smoke import (
    denied_while_unsaved, free_port, log_text, move_character, near,
    recover_session, snapshot, wait_until,
)
from persistence_smoke import OwnedServer, credentials, create, login, logout, peer
from pg_smoke_support import (
    PostgresFixture, PostgresNotConfigured, add_postgres_arguments, sql_literal,
)
from server_smoke import REGISTER, check


TRIGGER = "pg_durability_reject_save"
FUNCTION = "pg_durability_reject_save_fn"
SEQUENCE = "pg_durability_save_attempts"


def row(database, character):
    rows = database.query(
        "SELECT id, account_id, class_id, hp, map_id, x, y FROM characters "
        "WHERE lower(name) = lower(" + sql_literal(character) + ")")
    check(len(rows) <= 1, "character identity was duplicated")
    if not rows:
        return None
    values = rows[0]
    check(len(values) == 7, "invalid authoritative character row")
    return tuple(int(value) for value in values[:5]) + tuple(float(value) for value in values[5:])


def wait_position(database, character, expected, deadline):
    def probe():
        current = row(database, character)
        return current if current and current[3] > 0 and current[4] == 1 and near(current[5:7], expected) else None
    return wait_until(probe, deadline, "committed PostgreSQL character position")


def install_trigger(database, identifier):
    check(identifier > 0, "cannot inject failure without an owned character")
    # nextval is not rolled back by PostgreSQL. The AFTER trigger raises only
    # after the target character UPDATE reached the database, proving an actual
    # attempted mutation rather than a passing test that never exercised saving.
    database.execute(
        "BEGIN; CREATE SEQUENCE " + SEQUENCE + " START WITH 1; "
        "CREATE FUNCTION " + FUNCTION + "() RETURNS trigger LANGUAGE plpgsql AS $$ "
        "BEGIN IF NEW.id = " + str(identifier) + " THEN "
        "PERFORM nextval('" + SEQUENCE + "'); "
        "RAISE EXCEPTION USING ERRCODE = 'P0001', MESSAGE = 'injected_pg_save_failure'; "
        "END IF; RETURN NEW; END; $$; "
        "CREATE TRIGGER " + TRIGGER + " AFTER UPDATE ON characters "
        "FOR EACH ROW EXECUTE FUNCTION " + FUNCTION + "(); COMMIT;")
    check(int(database.scalar(
        "SELECT count(*) FROM pg_trigger WHERE tgrelid = 'characters'::regclass "
        "AND tgname = " + sql_literal(TRIGGER) + " AND NOT tgisinternal")) == 1,
        "PostgreSQL failure trigger was not installed")
    check(injection_attempts(database) == 0, "failure sequence was called before the target save")


def injection_attempts(database):
    return int(database.scalar(
        "SELECT CASE WHEN is_called THEN last_value ELSE 0 END FROM " + SEQUENCE))


def remove_trigger(database):
    # DROP takes the necessary table lock, so a previously executing trigger
    # finishes before this returns. Keep the sequence as injection evidence.
    database.execute("DROP TRIGGER IF EXISTS " + TRIGGER + " ON characters")


def failure_recovery(server, database, log_path, timeout, recovery_timeout, names):
    with peer(server.host, server.port, timeout) as client:
        registered = credentials(client, REGISTER, names["account"], names["password"])
        check(registered[0] == 1, "PostgreSQL durability registration failed")
        login(client, names["account"], names["password"])
        identifier = create(client, names["character"], 2)
        initial = snapshot(client, identifier)
        committed = wait_position(database, names["character"], initial, time.monotonic() + timeout)
        install_trigger(database, committed[0])
        expected = move_character(client, identifier, initial)
        logout(client)

    wait_until(lambda: injection_attempts(database) > 0, time.monotonic() + timeout,
               "actual PostgreSQL AFTER UPDATE failure injection")
    wait_until(lambda: "SAVE FAILED character=%d" % committed[0] in log_text(log_path),
               time.monotonic() + timeout, "server acknowledgement of PostgreSQL save failure")
    stale = row(database, names["character"])
    check(stale is not None and stale[:3] == committed[:3] and near(stale[5:7], initial),
          "failed PostgreSQL save did not preserve the earlier committed row")
    check(not near(stale[5:7], expected), "PostgreSQL failure injection did not roll back moved position")
    for _ in range(2):
        denied_while_unsaved(server.host, server.port, timeout,
                             names["account"], names["password"], names["character"])
    print("PASS real PostgreSQL AFTER UPDATE failure rolls back save and blocks stale relogin", flush=True)

    attempts = injection_attempts(database)
    check(attempts >= 1, "failed-save path did not execute the injected PostgreSQL trigger")
    remove_trigger(database)
    deadline = time.monotonic() + recovery_timeout
    recovered = wait_position(database, names["character"], expected, deadline)
    check(recovered[:3] == committed[:3], "PostgreSQL retry changed persistent character identity")
    recover_session(server.host, server.port, timeout, names["account"], names["password"],
                    names["character"], expected, deadline)
    print("PASS PostgreSQL retained logout snapshot retries after trigger removal and restores moved state", flush=True)


def online_shutdown(server, database, log_path, timeout, names):
    with peer(server.host, server.port, timeout) as client:
        login(client, names["account"], names["password"])
        identifier = create(client, names["character"], 0)
        initial = snapshot(client, identifier)
        baseline = wait_position(database, names["character"], initial, time.monotonic() + timeout)
        expected = move_character(client, identifier, initial)
        before = row(database, names["character"])
        check(before is not None and not near(before[5:7], expected),
              "position saved before shutdown; live-shutdown proof would be vacuous")
        process = server.process
        check(process is not None and process.poll() is None, "owned server exited before live shutdown")
        log_offset = len(log_path.read_bytes())
        # Signal delivery failure is a failed check, never a silently skipped
        # durability guarantee. Only this fixture's own child receives a signal.
        process.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
        try:
            exit_code = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired as error:
            raise AssertionError("graceful PostgreSQL shutdown exceeded deadline") from error
        check(exit_code == 0, "graceful PostgreSQL shutdown did not exit successfully")
        shutdown_log = log_path.read_bytes()[log_offset:].decode("utf-8", errors="replace")
        check("[SHUTDOWN] saved" in shutdown_log and "SAVE FAILED" not in shutdown_log,
              "server did not confirm a successful PostgreSQL shutdown save")
        durable = row(database, names["character"])
        check(durable is not None and durable[:3] == baseline[:3] and near(durable[5:7], expected),
              "PostgreSQL shutdown lost the live character's latest position")
        server.process = None
        # No Logout packet or socket close preceded the confirmed commit/exit.
    server.start()
    with peer(server.host, server.port, timeout) as restored:
        login(restored, names["account"], names["password"])
        identifier = create(restored, names["character"], 0)
        check(near(snapshot(restored, identifier), expected),
              "process restart lost the PostgreSQL online-shutdown snapshot")
        restarted = row(database, names["character"])
        check(restarted is not None and restarted[:3] == baseline[:3],
              "process restart recreated the PostgreSQL character")
        logout(restored)
    print("PASS live socket graceful shutdown commits to PostgreSQL and process restart restores it", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True, metavar="SERVER_EXE")
    parser.add_argument("--port", type=int, help="default: choose an available local port")
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--recovery-timeout", type=float, default=30)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    if args.port is not None and not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    if not 1 <= args.timeout <= 30 or not 1 <= args.recovery_timeout <= 60:
        parser.error("timeout must be 1..30 seconds; recovery timeout must be 1..60")
    suffix = uuid.uuid4().hex[:10]
    names = {"account": "pgdurable_" + suffix, "password": "secret_" + suffix,
             "character": "pdc" + suffix}
    try:
        # The schema context exits only AFTER the owned child has stopped. All
        # credentials come from libpq's environment/passfile, never this output.
        with PostgresFixture(args.db_url, args.psql, prefix="mmo_pg_durable") as database:
            with tempfile.TemporaryDirectory(prefix="mmogame_pg_durability_") as temporary:
                work = Path(temporary)
                log_path = work / "server.log"
                server = None
                with log_path.open("wb") as log:
                    try:
                        server = OwnedServer(args.spawn.resolve(strict=True), work / "cwd-anchor.db",
                                             "127.0.0.1", args.port or free_port(), args.timeout, log,
                                             db_url=database.db_url)
                        server.start()
                        failure_recovery(server, database, log_path, args.timeout, args.recovery_timeout, names)
                        online_shutdown(server, database, log_path, args.timeout, names)
                    finally:
                        # The main case removes its injection before recovery.
                        # If it failed earlier, release any failing save trigger
                        # before asking only our server to drain and shut down.
                        try:
                            if server is not None and server.process is not None:
                                exists = database.scalar("SELECT to_regclass('characters') IS NOT NULL")
                                if exists == "t":
                                    remove_trigger(database)
                        finally:
                            if server is not None:
                                server.stop()
        return 0
    except PostgresNotConfigured:
        print("SKIP PostgreSQL durability: no PostgreSQL test connection configured", flush=True)
        return 77
    except (OSError, EOFError, AssertionError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        # Avoid printing exception command arguments/connection diagnostics: a
        # caller may accidentally supply a credential-bearing URL. Assertions
        # and our timeouts contain only controlled descriptions, never URLs.
        detail = str(error) if isinstance(error, (AssertionError, TimeoutError)) else type(error).__name__
        print("FAIL PostgreSQL durability: " + detail, file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
