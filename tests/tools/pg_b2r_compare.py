#!/usr/bin/env python3
"""Read-only PostgreSQL backup-to-restore (B2R) content comparison.

Compares one schema of a SOURCE database with the same schema of a RESTORED
database, table by table:
  * table list and per-table column signature (name, type, nullability, order);
  * row count;
  * deterministic content hash: each row rendered in PostgreSQL's canonical
    record text form (row::text) under pinned output settings, hashed with
    SHA-256, then the per-row hashes concatenated in primary-key order
    (tables without a primary key: ordered by the row text itself) and hashed
    again with SHA-256;
  * every sequence's last_value / is_called;
  * mmo_schema_version (optionally against --expected-schema-version).

Each database is read inside ONE `BEGIN ISOLATION LEVEL REPEATABLE READ READ
ONLY` transaction (a single consistent snapshot); the tool never writes.  The
catalog seen in the content pass is re-checked against the catalog pass.

Exit codes: 0 MATCH, 1 MISMATCH, 2 usage / connection / query error.
The machine-readable JSON report goes to --report (or stdout with '-').
"""
import argparse
import datetime
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

SEP = "\x1f"
SETTINGS = (
    "SET extra_float_digits = 1;\n"
    "SET DateStyle = 'ISO, YMD';\n"
    "SET IntervalStyle = 'postgres';\n"
    "SET TimeZone = 'UTC';\n"
    "SET bytea_output = 'hex';\n"
    "SET client_encoding = 'UTF8';\n"
    "SET statement_timeout = 0;\n"
)
BEGIN = "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;\n"


class ToolError(Exception):
    pass


def find_psql(explicit):
    if explicit:
        return explicit
    bundled = Path(__file__).resolve().parents[2] / "third_party" / "pgsql" / "bin" / "psql.exe"
    if bundled.exists():
        return str(bundled)
    found = shutil.which("psql")
    if not found:
        raise ToolError("psql not found; pass --psql")
    return found


def sql_lit(s):
    return "'" + s.replace("'", "''") + "'"


def run_psql(psql, conninfo, script, timeout):
    env = dict(os.environ)
    env["PGCLIENTENCODING"] = "UTF8"
    p = subprocess.run([psql, "-w", "-X", "-q", "-A", "-t", "-F", SEP, "-v", "ON_ERROR_STOP=1",
                        "-d", conninfo, "-f", "-"],
                       input=script.encode("utf-8"), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       env=env, timeout=timeout)
    err = p.stderr.decode("utf-8", "replace")
    # The Windows psql.exe run from WSL prints this harmless line; drop it.
    err = "\n".join(l for l in err.splitlines() if 'could not find a "psql' not in l)
    if p.returncode != 0:
        raise ToolError("psql exit %d: %s" % (p.returncode, err.strip()))
    return [l for l in p.stdout.decode("utf-8").split("\n") if l != ""]


def catalog_sql(schema):
    s = sql_lit(schema)
    return f"""
SELECT 'T', c.relname, quote_ident(c.relname),
       coalesce((SELECT string_agg(quote_ident(a.attname), ',' ORDER BY k.ord)
                 FROM pg_index i
                 CROSS JOIN LATERAL unnest(i.indkey) WITH ORDINALITY AS k(attnum, ord)
                 JOIN pg_attribute a ON a.attrelid = i.indrelid AND a.attnum = k.attnum
                 WHERE i.indrelid = c.oid AND i.indisprimary), ''),
       (SELECT string_agg(a.attname || ' ' || format_type(a.atttypid, a.atttypmod)
                          || CASE WHEN a.attnotnull THEN ' NOT NULL' ELSE '' END, ', ' ORDER BY a.attnum)
        FROM pg_attribute a WHERE a.attrelid = c.oid AND a.attnum > 0 AND NOT a.attisdropped)
FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
WHERE n.nspname = {s} AND c.relkind IN ('r', 'p')
ORDER BY c.relname;
SELECT 'S', c.relname, quote_ident(c.relname), '', ''
FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
WHERE n.nspname = {s} AND c.relkind = 'S'
ORDER BY c.relname;
"""


def parse_catalog(lines):
    tables, seqs = {}, {}
    for l in lines:
        f = l.split(SEP)
        if len(f) != 5 or f[0] not in ("T", "S"):
            continue
        if f[0] == "T":
            tables[f[1]] = {"qname": f[2], "pk": f[3], "columns": f[4]}
        else:
            seqs[f[1]] = {"qname": f[2]}
    return tables, seqs


def content_sql(schema, tables, seqs):
    parts = [SETTINGS, BEGIN, catalog_sql(schema)]
    for name, t in sorted(tables.items()):
        q = '%s.%s' % (quote_ident_py(schema), t["qname"])
        order = ", ".join("t.%s" % c for c in t["pk"].split(",")) if t["pk"] else "t::text COLLATE \"C\""
        parts.append(
            f"SELECT 'R', {sql_lit(name)}, count(*)::text, "
            f"encode(sha256(convert_to(coalesce(string_agg(encode(sha256(convert_to(t::text, 'UTF8')), 'hex'), '' "
            f"ORDER BY {order}), ''), 'UTF8')), 'hex'), '' FROM {q} AS t;\n")
    for name, s in sorted(seqs.items()):
        q = '%s.%s' % (quote_ident_py(schema), s["qname"])
        parts.append(f"SELECT 'Q', {sql_lit(name)}, last_value::text, is_called::text, '' FROM {q};\n")
    if "mmo_schema_version" in tables:
        parts.append(f"SELECT 'V', 'mmo_schema_version', coalesce(string_agg(version::text, ',' ORDER BY version), ''), '', '' "
                     f"FROM {quote_ident_py(schema)}.mmo_schema_version;\n")
    parts.append("COMMIT;\n")
    return "".join(parts)


def quote_ident_py(ident):
    return '"' + ident.replace('"', '""') + '"'


def snapshot(psql, conninfo, schema, timeout):
    tables, seqs = parse_catalog(run_psql(psql, conninfo, SETTINGS + BEGIN + catalog_sql(schema) + "COMMIT;\n", timeout))
    if not tables:
        raise ToolError("schema %r has no tables (wrong database/schema?)" % schema)
    lines = run_psql(psql, conninfo, content_sql(schema, tables, seqs), timeout)
    t2, s2 = parse_catalog(lines)
    if t2 != tables or s2 != seqs:
        raise ToolError("catalog changed between catalog pass and content pass; source not quiescent")
    out = {"tables": {}, "sequences": {}, "schema_version": None}
    for name, t in tables.items():
        out["tables"][name] = {"columns": t["columns"], "order_by": ("primary_key(" + t["pk"] + ")") if t["pk"] else "row_text"}
    for l in lines:
        f = l.split(SEP)
        if f[0] == "R":
            out["tables"][f[1]].update({"rows": int(f[2]), "sha256": f[3]})
        elif f[0] == "Q":
            out["sequences"][f[1]] = {"last_value": int(f[2]), "is_called": f[3] == "true"}
        elif f[0] == "V":
            out["schema_version"] = f[2]
    return out


def compare(src, dst, expected_version):
    mismatches = []
    tables = []
    for name in sorted(set(src["tables"]) | set(dst["tables"])):
        a, b = src["tables"].get(name), dst["tables"].get(name)
        e = {"table": name, "source": a, "restored": b}
        if a is None or b is None:
            e["result"] = "MISSING_IN_" + ("SOURCE" if a is None else "RESTORED")
        else:
            bad = [k for k in ("columns", "order_by", "rows", "sha256") if a.get(k) != b.get(k)]
            e["result"] = "MATCH" if not bad else "MISMATCH"
            if bad:
                e["differs"] = bad
        if e["result"] != "MATCH":
            mismatches.append("table %s: %s" % (name, e.get("differs", e["result"])))
        tables.append(e)
    seqs = []
    for name in sorted(set(src["sequences"]) | set(dst["sequences"])):
        a, b = src["sequences"].get(name), dst["sequences"].get(name)
        r = "MATCH" if a == b else ("MISSING" if a is None or b is None else "MISMATCH")
        if r != "MATCH":
            mismatches.append("sequence %s: %s -> %s" % (name, a, b))
        seqs.append({"sequence": name, "source": a, "restored": b, "result": r})
    ver = {"source": src["schema_version"], "restored": dst["schema_version"], "expected": expected_version}
    if src["schema_version"] is None or src["schema_version"] != dst["schema_version"]:
        mismatches.append("schema_version %s -> %s" % (src["schema_version"], dst["schema_version"]))
    if expected_version is not None and src["schema_version"] != str(expected_version):
        mismatches.append("schema_version %s != expected %s" % (src["schema_version"], expected_version))
    ver["result"] = "MATCH" if not any(m.startswith("schema_version") for m in mismatches) else "MISMATCH"
    return tables, seqs, ver, mismatches


def redact(conninfo):
    return " ".join(kv for kv in conninfo.split() if not kv.lower().startswith("password="))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--source", required=True, help="libpq conninfo of the stopped source database")
    ap.add_argument("--restored", required=True, help="libpq conninfo of the scratch restored database")
    ap.add_argument("--schema", required=True)
    ap.add_argument("--restored-schema", help="schema name in the restored database (default: --schema)")
    ap.add_argument("--expected-schema-version", type=int)
    ap.add_argument("--psql")
    ap.add_argument("--timeout", type=int, default=3600)
    ap.add_argument("--report", default="-", help="JSON report path, '-' for stdout")
    a = ap.parse_args(argv)
    report = {"tool": "pg_b2r_compare", "format": 1,
              "time_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
              "source": redact(a.source), "restored": redact(a.restored),
              "schema": a.schema, "restored_schema": a.restored_schema or a.schema,
              "hash": "sha256(concat(sha256(row::text) ORDER BY pk))",
              "settings": SETTINGS.strip().splitlines()}
    code = 2
    try:
        psql = find_psql(a.psql)
        src = snapshot(psql, a.source, a.schema, a.timeout)
        dst = snapshot(psql, a.restored, a.restored_schema or a.schema, a.timeout)
        tables, seqs, ver, mm = compare(src, dst, a.expected_schema_version)
        report.update({"verdict": "MATCH" if not mm else "MISMATCH", "mismatches": mm,
                       "schema_version": ver, "table_count": len(tables), "sequence_count": len(seqs),
                       "tables": tables, "sequences": seqs})
        code = 0 if not mm else 1
    except (ToolError, subprocess.TimeoutExpired, OSError) as e:
        report.update({"verdict": "ERROR", "error": str(e)})
    text = json.dumps(report, indent=2, ensure_ascii=False, sort_keys=False) + "\n"
    if a.report == "-":
        sys.stdout.write(text)
    else:
        Path(a.report).write_text(text, encoding="utf-8")
    sys.stderr.write("pg_b2r_compare: %s (exit %d)%s\n" % (report["verdict"], code,
                     "".join("\n  " + m for m in report.get("mismatches", [])) or
                     ("\n  " + report["error"] if "error" in report else "")))
    return code


if __name__ == "__main__":
    sys.exit(main())
