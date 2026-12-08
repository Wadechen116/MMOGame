#!/usr/bin/env python3
"""MMORegistry parser boundaries, without real TLS keys, sockets or a database.

Valid boundaries end in --help; invalid cases must exit 2 before startup.
Captured commands and raw output are never printed, including on failure.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def run(executable):
    marker = "DummyRegistryCredentialMarker_" + uuid.uuid4().hex
    absent_env = "MMO_REGISTRY_CLI_MISSING_" + uuid.uuid4().hex.upper()
    secret_env = "MMO_REGISTRY_CLI_SECRET_" + uuid.uuid4().hex.upper()
    checks = 0
    with tempfile.TemporaryDirectory(prefix="mmogame_registry_cli_") as temporary:
        work = Path(temporary)
        database = work / "must_not_be_opened.db"
        base = ["--db", "sqlite:" + str(database), "--listen", "127.0.0.1", "--port", "49173",
                "--node-id", "1", "--boot-id", "2", "--ca", str(work / "nonexistent-ca.crt"),
                "--cert", str(work / "nonexistent-cert.crt"), "--key", str(work / "nonexistent-key.pem"),
                "--peer", "42:Map"]
        environment = os.environ.copy()
        environment.pop(absent_env, None)
        environment[secret_env] = "postgres:host=127.0.0.1 password=" + marker

        def changed(command, flag, value):
            result = command.copy()
            result[result.index(flag) + 1] = value
            return result

        def without(command, flag):
            result = command.copy()
            index = result.index(flag)
            del result[index:index + 2]
            return result

        def probe(command, expected=2):
            nonlocal checks
            try:
                result = subprocess.run([str(executable), *command], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                        encoding="utf-8", errors="replace", timeout=10,
                                        check=False, env=environment)
            except (OSError, subprocess.SubprocessError):
                raise RuntimeError("Registry CLI probe could not complete") from None
            require(result.returncode == expected,
                    "probe %d expected exit %d, received %d" % (checks + 1, expected, result.returncode))
            require(marker not in result.stdout + result.stderr, "Registry CLI echoed a credential marker")
            require(not database.exists(), "Registry CLI parser probe opened a database")
            if expected == 0:
                require("Usage: MMORegistry" in result.stdout, "help did not emit the documented usage")
            checks += 1

        probe(["--help"], 0)
        probe([])
        for flag in ("--db", "--listen", "--port", "--node-id", "--boot-id", "--ca", "--cert", "--key", "--peer"):
            probe(without(base, flag))
        for flag in ("--db", "--listen", "--port", "--node-id", "--boot-id", "--ca", "--timeout-ms"):
            command = base + ([flag, "5000"] if flag == "--timeout-ms" else [flag, base[base.index(flag) + 1]])
            if flag == "--timeout-ms":
                command += [flag, "5001"]
            probe(command)
        for flag in ("--node-id", "--boot-id"):
            for value in ("0", "-1", "+1", "0x10", "1 ", "18446744073709551616"):
                probe(changed(base, flag, value))
        for value in ("9223372036854775808", "18446744073709551615"):
            probe(changed(base, "--boot-id", value))
        for value in ("map", "MAP", "42", "Unknown"):
            probe(changed(base, "--peer", "42:" + value))
        for value in ("0:Map", "-1:Map", "18446744073709551616:Map", "42", "42:Map:Social"):
            probe(changed(base, "--peer", value))
        probe(base + ["--peer", "42:Map"])
        probe(base + ["--peer", "42:Gateway"])
        for value in ("localhost", "not-an-address", "127.0.0.999", "[::1]", ""):
            probe(changed(base, "--listen", value))
        for flag, values in (("--port", ("0", "65536", "-1")),
                             ("--timeout-ms", ("0", "60001", "-1")),
                             ("--max-workers", ("0", "17")),
                             ("--max-queued", ("0", "257")),
                             ("--max-requests", ("0", "4097"))):
            for value in values:
                probe(changed(base, flag, value) if flag in base else base + [flag, value])
        probe(base[:-1])
        probe(base + ["--unknown", marker])
        probe(base + ["--db-env", absent_env])
        env_only = ["--db-env", absent_env, *base[2:]]
        probe(env_only)
        probe(changed(env_only, "--db-env", "not-a-valid-env-name"))
        probe(changed(env_only, "--db-env", secret_env))
        probe(changed(base, "--db", ""))
        probe(changed(base, "--db", "postgres:host=127.0.0.1 password=" + marker))
        probe(changed(base, "--db", "postgres:postgresql://user:" + marker + "@127.0.0.1/db"))
        probe(changed(base, "--db", "mysql:unsupported"))
        # Help is immediate; malformed arguments BEFORE it still fail.
        probe(["--help", "--unknown", marker], 0)
        probe(["--unknown", marker, "--help"])
        probe(["--db", "sqlite:" + str(database), "--help"], 0)
        probe([*base, "--help"], 0)
        probe([*changed(base, "--node-id", "18446744073709551615"), "--help"], 0)
        probe([*changed(base, "--boot-id", "9223372036854775807"), "--help"], 0)
        for role in ("Registry", "Gateway", "Map", "Social"):
            probe([*changed(base, "--peer", "42:" + role), "--help"], 0)
    print("registry_cli_boundary_tests: %d parser/safety checks, PASS (no DB/TLS/listener setup)" % checks)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    try:
        run(args.exe.resolve(strict=True))
        return 0
    except AssertionError as error:
        print("FAIL registry_cli_boundary_tests: " + str(error), file=sys.stderr)
        return 1
    except Exception:
        print("FAIL registry_cli_boundary_tests: parser/safety contract was not satisfied", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
