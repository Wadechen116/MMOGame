"""Isolated PostgreSQL smoke fixtures using psql and Python's standard library.

Credentials come only from inherited libpq environment/pgpass. Never print the
connection string, subprocess command, SQL errors, or captured server logs in PG
mode. Each fixture creates/drops its own random schema; it never manages the PG
server process or cleans another test's state.
"""

import csv
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import uuid


class PostgresNotConfigured(RuntimeError):
    """An explicitly selected PG test has no connection configuration (exit 77)."""


def add_postgres_arguments(parser):
    parser.add_argument(
        "--db-url", nargs="?", const="postgres:",
        default=os.environ.get("MMO_TEST_DB_URL") or None,
        help="isolated PG test: postgres:<keyword conninfo>; bare flag uses MMO_PG_CONNINFO")
    parser.add_argument(
        "--psql", default=os.environ.get("MMO_PG_PSQL") or None,
        help="psql executable (default: MMO_PG_PSQL, portable project bundle, or PATH)")


def sql_literal(value):
    """Quote one text value independently of standard_conforming_strings."""
    text = str(value)
    if "\x00" in text:
        raise ValueError("SQL literal must not contain a zero byte")
    return "E'" + text.replace("\\", "\\\\").replace("'", "''") + "'"


def _keyword_value(value):
    # libpq keyword conninfo escaping is distinct from SQL literal escaping.
    return "'" + value.replace("\\", "\\\\").replace("'", "\\'") + "'"


def _find_psql(explicit):
    if explicit:
        selected = shutil.which(str(explicit))
        if not selected and Path(explicit).is_file():
            selected = str(Path(explicit).resolve())
        if not selected:
            raise RuntimeError("configured psql executable was not found")
        return selected
    bundled = Path(__file__).resolve().parents[1] / "third_party" / "pgsql" / "bin" / "psql.exe"
    # WSL must use a native Linux psql when running a Linux test process. Windows
    # subprocesses otherwise receive untranslated /mnt/c paths in connection env.
    if os.name == "nt" and bundled.is_file():
        return str(bundled)
    selected = shutil.which("psql")
    if not selected:
        raise RuntimeError("psql was not found; set --psql or MMO_PG_PSQL")
    return selected


class PostgresFixture:
    def __init__(self, db_url=None, psql=None, prefix="mmogame_pg_smoke", timeout=20):
        selected = db_url if db_url is not None else os.environ.get("MMO_TEST_DB_URL") or "postgres:"
        if selected.startswith("postgres:"):
            base = selected[len("postgres:"):].strip()
        elif "://" not in selected and "=" in selected:
            base = selected.strip()  # direct keyword conninfo is convenient for fixture callers
        else:
            raise ValueError("PG tests require postgres:<keyword conninfo>")
        if not base:
            base = (os.environ.get("MMO_PG_CONNINFO") or "").strip()
        if not base:
            raise PostgresNotConfigured("PostgreSQL test not run: connection configuration is unset")
        # Match the server factory's deliberately conservative rule. No URI or
        # password-bearing conninfo is ever sent on a process command line.
        if "://" in base or "password" in base.lower():
            raise ValueError("PG conninfo must omit credentials; use inherited libpq environment or pgpass")
        if not re.fullmatch(r"[a-z][a-z0-9_]{0,20}", prefix):
            raise ValueError("invalid PostgreSQL fixture schema prefix")
        if not 1 <= timeout <= 120:
            raise ValueError("invalid PostgreSQL fixture subprocess timeout")
        self.schema = prefix + "_" + uuid.uuid4().hex
        self.psql = _find_psql(psql or os.environ.get("MMO_PG_PSQL"))
        self.timeout = timeout
        self._admin = base + " connect_timeout=5 options=" + _keyword_value(
            "-cstatement_timeout=10000 -clock_timeout=5000")
        self._connection = base + " connect_timeout=5 options=" + _keyword_value(
            "-csearch_path=" + self.schema + " -cstatement_timeout=10000 -clock_timeout=5000")
        self.db_url = "postgres:" + self._connection
        self._created = False
        self._active = False

    def _run(self, connection, sql):
        environment = os.environ.copy()
        environment["PGCLIENTENCODING"] = "UTF8"
        environment["LC_MESSAGES"] = "C"
        command = [self.psql, "-X", "-w", "--quiet", "--csv", "--tuples-only",
                   "-P", "pager=off", "-v", "ON_ERROR_STOP=1", "--dbname", connection, "--file", "-"]
        try:
            result = subprocess.run(command, input=sql, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    encoding="utf-8", errors="replace", env=environment,
                                    timeout=self.timeout, check=False)
        except (OSError, subprocess.TimeoutExpired, UnicodeError):
            raise RuntimeError("PostgreSQL fixture command could not complete") from None
        if result.returncode != 0:
            raise RuntimeError("PostgreSQL fixture command failed (connection or SQL rejected)")
        try:
            return [tuple(row) for row in csv.reader(io.StringIO(result.stdout))]
        except csv.Error:
            raise RuntimeError("PostgreSQL fixture returned invalid result data") from None

    def __enter__(self):
        if self._created:
            raise RuntimeError("PostgreSQL fixture was already opened")
        # Even a timed-out CREATE may have committed; cleanup remains scoped to
        # our uniquely generated name and treats unsuccessful cleanup as failure.
        self._created = True
        try:
            self._run(self._admin, "CREATE SCHEMA " + self.schema + ";")
        except Exception:
            try:
                self._drop_owned_schema()
            except Exception:
                raise RuntimeError("PostgreSQL fixture setup failed and own-schema cleanup failed") from None
            raise
        self._active = True
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self._active = False
        if self._created:
            self._drop_owned_schema()
        return False

    def _drop_owned_schema(self):
        self._run(self._admin, "DROP SCHEMA IF EXISTS " + self.schema + " CASCADE;")
        # A localized NOTICE on stderr must neither poison decoding nor serve as
        # evidence of cleanup. Verify the actual namespace with an ASCII result.
        absent = self._run(self._admin,
                           "SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspname=" +
                           sql_literal(self.schema) + ";")
        if absent != [("0",)]:
            raise RuntimeError("PostgreSQL own-schema cleanup could not be verified")
        self._created = False

    def query(self, sql):
        if not self._active:
            raise RuntimeError("PostgreSQL fixture is not active")
        return self._run(self._connection, sql)

    def execute(self, sql):
        self.query(sql)

    def scalar(self, sql):
        rows = self.query(sql)
        if len(rows) != 1 or len(rows[0]) != 1:
            raise RuntimeError("PostgreSQL scalar query must return exactly one value")
        return rows[0][0]
