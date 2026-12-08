#!/usr/bin/env python3
"""Exercise trusted-operator argument/config rejection without opening a DB.

Every syntactically valid boundary case uses an unsupported backend scheme, so
the factory refuses it before any connection/migration. Invalid CLI cases must
fail before creating their unique SQLite path. All credential markers are dummy
strings used only to prove they are absent from JSON/stderr.
"""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    executable = args.exe.resolve(strict=True)
    checks = 0
    with tempfile.TemporaryDirectory(prefix="mmogame_mmoctl_parse_") as temporary:
        database = Path(temporary) / "must_not_exist.db"
        policy = ["policy", "--db", "sqlite:" + str(database), "--node", "1", "--role", "map", "--enabled", "true"]
        admit = ["admit", "--db", "sqlite:" + str(database), "--node", "1", "--boot", "1", "--grant-id", "1",
                 "--role", "map", "--ttl-ms", "1000", "--expected-epoch", "0"]

        def changed(command, flag, value):
            result = command.copy()
            result[result.index(flag) + 1] = value
            return result

        def invoke(command, parsed=False):
            nonlocal checks
            result = subprocess.run([str(executable), *command], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    encoding="utf-8", timeout=10, check=False)
            require(result.returncode == 2, "rejected CLI/configuration must exit 2")
            body = json.loads(result.stdout)
            require(body["status"] == "InvalidConfiguration", "rejection must emit structured safe status")
            if parsed:
                require(body["message"] == "backend configuration rejected", "valid numeric boundary did not reach factory")
            require("DummyCredentialMarker" not in result.stdout + result.stderr, "credential marker leaked")
            require(not database.exists(), "rejected arguments opened a SQLite backend")
            checks += 1

        for bad in ("0", "9223372036854775808", "18446744073709551615", "18446744073709551616", "-1", "+1", "0x10", "1 "):
            invoke(changed(admit, "--boot", bad))
        for bad in ("0", "18446744073709551616", "-1", "1x"):
            invoke(changed(policy, "--node", bad))
        for bad in ("0", "9223372036854775808", "-1"):
            invoke(changed(admit, "--grant-id", bad))
        for bad in ("0", "86400001", "18446744073709551616"):
            invoke(changed(admit, "--ttl-ms", bad))
        for bad in ("-1", "9223372036854775808"):
            invoke(changed(admit, "--expected-epoch", bad))
        invoke(changed(policy, "--enabled", "1"))
        invoke(changed(policy, "--role", "Map"))
        invoke(policy + ["--node", "2"])
        invoke(policy + ["--unexpected", "DummyCredentialMarker"])
        invoke(admit[:-2])  # expected epoch is required, including first admission.
        invoke(policy[:-1])
        invoke(["unknown", "--db", "DummyCredentialMarker"])

        # Legal edges reach the factory; unsupported scheme guarantees no SQL.
        boundary = changed(admit, "--db", "unsupported2:never_open")
        boundary = changed(boundary, "--node", "18446744073709551615")
        boundary = changed(boundary, "--boot", "9223372036854775807")
        boundary = changed(boundary, "--grant-id", "9223372036854775807")
        boundary = changed(boundary, "--expected-epoch", "9223372036854775807")
        boundary = changed(boundary, "--ttl-ms", "86400000")
        invoke(boundary, parsed=True)
        invoke(changed(changed(boundary, "--expected-epoch", "0"), "--boot", "1"), parsed=True)
        invoke(changed(policy, "--db", "postgres:host=h password=DummyCredentialMarker"), parsed=True)
        invoke(changed(policy, "--db", "postgres:postgresql://u:DummyCredentialMarker@h/db"), parsed=True)
    print("mmoctl_cli_tests: %d rejection/boundary checks, PASS (no DB opened)" % checks)


if __name__ == "__main__":
    main()
