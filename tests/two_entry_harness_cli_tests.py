#!/usr/bin/env python3
"""Check sanitized invalid-input failures without starting PG or game services."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--script", type=Path,
                        default=Path(__file__).resolve().parent / "persistence/acceptance_two_entry.py")
    args = parser.parse_args()
    script = args.script.resolve(strict=True)
    environment = os.environ.copy()
    for name in ("MMO_PG_CONNINFO", "MMO_TEST_DB_URL", "PGPASSWORD", "ACCEPT_TRACE"):
        environment.pop(name, None)
    marker = "MMO_PRIVATE_CLI_REVIEW_MARKER"
    with tempfile.TemporaryDirectory(prefix="mmogame_cli_") as directory:
        missing = Path(directory) / marker
        command = [sys.executable, str(script)]
        for name in ("spawn", "registry", "gateway", "mmoctl", "fixture"):
            command += ["--" + name, str(missing)]
        cases = [("unknown-value", ["--unknown", marker], (2,)),
                 ("unknown-flag", ["--" + marker], (2,)),
                 ("missing-executable", [], (1, 77))]
        for label, extra, expected in cases:
            result = subprocess.run(command + extra, env=environment,
                                    capture_output=True, text=True, timeout=10, check=False)
            if result.returncode not in expected or marker in result.stdout + result.stderr:
                print("FAIL two-entry CLI privacy: " + label, file=sys.stderr)
                return 1
    print("PASS two-entry CLI privacy: 3 cases; no services started")
    return 0


if __name__ == "__main__":
    sys.exit(main())
