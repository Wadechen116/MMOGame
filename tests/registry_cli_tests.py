#!/usr/bin/env python3
"""Parser-only Registry CLI checks: no SQL or server listener is started."""

import argparse
import os
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--registry", type=Path, required=True, metavar="MMO_REGISTRY_EXE")
    args = parser.parse_args()
    try:
        executable = args.registry.resolve(strict=True)
        marker = "REGISTRY_CLI_PRIVATE_MARKER"
        base = ["--db", "sqlite::memory:", "--listen", "127.0.0.1", "--port", "9443",
                "--node-id", "1", "--boot-id", "100", "--ca", "fixture-not-read-ca",
                "--cert", "fixture-not-read-cert", "--key", "fixture-not-read-key", "--peer", "2:Map"]
        def changed(flag, value):
            result = list(base)
            result[result.index(flag) + 1] = value
            return result
        cases = [
            ("help", ["--help"], 0),
            ("missing required configuration", [], 2),
            ("zero port", changed("--port", "0"), 2),
            ("port overflow", changed("--port", "65536"), 2),
            ("zero node", changed("--node-id", "0"), 2),
            ("node overflow", changed("--node-id", "18446744073709551616"), 2),
            ("zero boot", changed("--boot-id", "0"), 2),
            ("boot outside operator 63-bit range", changed("--boot-id", "9223372036854775808"), 2),
            ("signed boot", changed("--boot-id", "+100"), 2),
            ("hostname instead of numeric listen address", changed("--listen", "localhost"), 2),
            ("unknown role", changed("--peer", "2:Administrator"), 2),
            ("zero peer identity", changed("--peer", "0:Map"), 2),
            ("duplicate peer", base + ["--peer", "2:Gateway"], 2),
            ("duplicate option", base + ["--port", "9444"], 2),
            ("unknown option", base + ["--unexpected", "1"], 2),
            ("zero I/O timeout", base + ["--timeout-ms", "0"], 2),
            ("excessive workers", base + ["--max-workers", "17"], 2),
            ("excessive queued channels", base + ["--max-queued", "257"], 2),
            ("excessive connection request limit", base + ["--max-requests", "4097"], 2),
            ("unknown database scheme", changed("--db", "mysql:test"), 2),
            ("password keyword rejected privately", changed("--db", "postgres:host=127.0.0.1 password=" + marker), 2),
            ("URI credentials rejected privately", changed("--db", "postgres:postgresql://user:" + marker + "@127.0.0.1/db"), 2),
            ("database options conflict", base + ["--db-env", "MMO_REGISTRY_CLI_TEST_UNSET"], 2),
        ]
        environment = os.environ.copy()
        environment.pop("MMO_REGISTRY_CLI_TEST_UNSET", None)
        missing_env = changed("--db", "MMO_REGISTRY_CLI_TEST_UNSET")
        missing_env[missing_env.index("--db")] = "--db-env"
        cases.append(("missing database environment", missing_env, 2))
        for label, arguments, expected in cases:
            result = subprocess.run([str(executable), *arguments], stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, timeout=3, env=environment, check=False)
            if result.returncode != expected:
                raise AssertionError(label + " returned unexpected exit code " + str(result.returncode))
            if marker.encode("ascii") in result.stdout + result.stderr:
                raise AssertionError("CLI diagnostic disclosed rejected private configuration")
        print("PASS %d Registry CLI parser/privacy checks (no SQL/listeners)" % len(cases), flush=True)
        return 0
    except (OSError, AssertionError, subprocess.SubprocessError) as error:
        # Never print subprocess command/arguments or captured output.
        detail = str(error) if isinstance(error, AssertionError) else type(error).__name__
        print("FAIL Registry CLI parser: " + detail, file=sys.stderr, flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
