#!/usr/bin/env python3
"""Map ingress parser regressions; no TLS, listener or database is started."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    executable = parser.parse_args().exe.resolve(strict=True)
    marker = "MAP_GATEWAY_PRIVATE_MARKER"
    invalid = "invalid or duplicate --gateway-peer"
    cases = []
    for value in (marker, "1@" + marker, "0@1", "1@0", "-1@2", "1@+2",
                  "1@2@3", "1", "1 @2", "1@2 ", "18446744073709551616@1"):
        cases.append((["--gateway-peer", value], invalid))
    for second in ("3@300", "3@301"):
        cases.append((["--gateway-peer", "3@300", "--gateway-peer", second], invalid))
    # Valid peers reach completeness checks; duplicate nodes fail in the parser
    # consistently with the network layer's one-boot-per-node contract.
    cases.extend(((["--gateway-peer", "3@300"], None),
                  (["--gateway-peer", "3@300", "--gateway-peer", "4@400"], None),
                  (["--gateway-ca", marker], None),
                  (["--gateway-peer"], "Usage:")))
    with tempfile.TemporaryDirectory(prefix="mmo_map_cli_") as directory:
        database = Path(directory) / "unopened.db"
        for index, (arguments, expected) in enumerate(cases):
            result = subprocess.run([str(executable), "--db", str(database), *arguments],
                                    capture_output=True, timeout=5, check=False)
            output = result.stdout + result.stderr
            assert result.returncode == 2, "Map parser case %d did not exit 2" % index
            assert marker.encode() not in output, "Map parser disclosed private rejected input"
            assert not database.exists(), "Map parser unexpectedly opened the database"
            if expected:
                assert expected.encode() in output, "Map parser returned the wrong diagnostic"
            else:
                assert invalid.encode() not in output, "Valid peer was rejected as malformed"
    print("map_gateway_cli_tests: %d parser/privacy checks PASS" % len(cases))


if __name__ == "__main__":
    main()
