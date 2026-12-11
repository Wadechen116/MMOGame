#!/usr/bin/env python3
"""Run configured Qt CTest suites with fresh, owned RSA TLS fixtures."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests"))
from qt_tls_fixture import generate


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ctest", required=True)
    parser.add_argument("--openssl", required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--configuration")
    parser.add_argument("--tests-regex", help="Run only suites matching this CTest regular expression")
    parser.add_argument("--scratch-root", type=Path,
                        default=Path(__file__).resolve().parents[1] / "build-reports")
    args = parser.parse_args()
    build = args.build_dir.resolve(strict=True)
    args.scratch_root.mkdir(parents=True, exist_ok=True)
    args.log.parent.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="qt-tls-run-", dir=args.scratch_root) as scratch:
            fixture = Path(scratch).resolve() / "fixtures"
            manifest = generate(args.openssl, fixture)
            args.log.with_suffix(".fixtures.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
            environment = os.environ.copy()
            environment["MMO_QT_TLS_FIXTURE_DIR"] = str(fixture)
            command = [args.ctest, "--test-dir", str(build), "--output-on-failure", "--verbose", "--timeout", "90"]
            if args.tests_regex:
                command += ["-R", args.tests_regex]
            if args.configuration:
                command += ["-C", args.configuration]
            with args.log.open("w", encoding="utf-8") as output:
                result = subprocess.run(command, env=environment, stdout=output, stderr=subprocess.STDOUT, check=False)
        print("Qt CTest exit %s; owned TLS fixture removed." % result.returncode)
        return result.returncode
    except Exception:
        # Do not surface commands, environment values or private fixture paths.
        print("Qt fixture setup or test execution failed; inspect the owned test log.", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
