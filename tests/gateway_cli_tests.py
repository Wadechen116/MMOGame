#!/usr/bin/env python3
"""Invalid Gateway CLI inputs must exit before opening a socket or reading TLS files."""
import argparse
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    executable = args.exe.resolve(strict=True)
    marker = "GATEWAY_PRIVATE_TEST_MARKER"
    base = ["--listen", "127.0.0.1", "--port", "19444", "--advertise-ip", "127.0.0.1",
        "--node-id", "3", "--boot-id", "300", "--registry", "127.0.0.1:19443",
        "--registry-node-id", "1", "--registry-ca", "test-only-missing-ca",
        "--registry-cert", "test-only-missing-cert", "--registry-key", "test-only-missing-key",
        "--world-id", "1", "--map-id", "701", "--region-id", "1",
        "--allow-upstream", "2@127.0.0.1:19445",
        "--upstream-ca", "test-only-missing-upstream-ca",
        "--upstream-cert", "test-only-missing-upstream-cert",
        "--upstream-key", "test-only-missing-upstream-key"]
    cases = [([], 2), (["--help"], 0)]

    def changed(flag, value):
        result = list(base)
        result[result.index(flag) + 1] = value
        return result

    def removed(flags):
        result = list(base)
        for flag in flags:
            index = result.index(flag)
            del result[index:index + 2]
        return result

    for flag in ("--node-id", "--registry-node-id", "--world-id", "--map-id", "--region-id"):
        for bad in ("0", "-1", "+1", "1 ", "0x10", "18446744073709551616"):
            cases.append((changed(flag, bad), 2))
    for bad in ("0", "9223372036854775808", "-1", "+300"):
        cases.append((changed("--boot-id", bad), 2))
    for bad in ("localhost", "127.0.0.1:0", "0.0.0.0:9443", "224.0.0.1:9443", "https://" + marker):
        cases.append((changed("--registry", bad), 2))
    for bad in ("0.0.0.0", "::", "localhost", "224.0.0.1", "::ffff:127.0.0.1", "fe80::1%1"):
        cases.append((changed("--advertise-ip", bad), 2))
    for bad in ("0@127.0.0.1:9000", "2@127.0.0.1:0", "2@localhost:9000", "2@0.0.0.0:9000", marker):
        cases.append((changed("--allow-upstream", bad), 2))
    for bad in ("0", "65536", "1x"):
        cases.append((changed("--port", bad), 2))
    for flag, bad in (("--max-clients", "4097"), ("--max-connecting", "257"),
                      ("--registry-wait-ms", "999"), ("--registry-wait-ms", "600001"),
                      ("--connect-timeout-ms", "0"), ("--write-timeout-ms", "60001"),
                      ("--idle-timeout-ms", "0"), ("--drain-timeout-ms", "0")):
        cases.append((base + [flag, bad], 2))
    cases += [(base + ["--port", "19446"], 2),
              (base + ["--allow-upstream", "2@127.0.0.1:19445"], 2),
              (base + ["--db", marker], 2), (base + ["--unknown", marker], 2),
              (changed("--registry-key", marker) + ["--unknown", marker], 2),
              (changed("--upstream-key", marker) + ["--unknown", marker], 2),
              (changed("--node-id", "1"), 2),
              (base + ["--max-clients", "1", "--max-connecting", "2"], 2)]
    for flag in ("--registry-ca", "--world-id", "--advertise-ip", "--listen"):
        cases.append((removed([flag]), 2))
    # Default mode requires all TLS material; no omitted/partial configuration
    # silently restores the historical raw TCP transport. Raw is explicit only.
    upstream_flags = ("--upstream-ca", "--upstream-cert", "--upstream-key")
    raw_base = removed(upstream_flags)
    for combination in range(8):
        partial = list(raw_base)
        for bit, flag in enumerate(upstream_flags):
            if combination & (1 << bit):
                partial += [flag, marker]
        if combination != 7:
            cases.append((partial, 2))
        if combination:
            cases.append((partial + ["--allow-raw-upstream"], 2))
    for flag in upstream_flags:
        cases.append((changed(flag, ""), 2))
        cases.append((base + [flag, marker], 2))
    cases += [(raw_base + ["--allow-raw-upstream", "--allow-raw-upstream"], 2),
              (raw_base + ["--allow-raw-upstream", "true"], 2),
              (raw_base + ["--allow-raw-upstream", "--help"], 0),
              (base + ["--help"], 0)]
    # Legal parser boundaries end at --help, before transport or TLS construction.
    for flag, value in (("--node-id", "18446744073709551615"),
                        ("--boot-id", "9223372036854775807"),
                        ("--registry", "[::1]:19443"),
                        ("--allow-upstream", "18446744073709551615@[::1]:19445"),
                        ("--advertise-ip", "::1"), ("--listen", "0.0.0.0")):
        cases.append((changed(flag, value) + ["--help"], 0))
    for flag in ("--frontend-cert", "--frontend-key"):
        cases.append((base + [flag, marker], 2))
        cases.append((base + [flag, ""], 2))
    frontend = base + ["--frontend-cert", "test-only-frontend-cert", "--frontend-key", "test-only-frontend-key"]
    cases += [(frontend + ["--frontend-key", marker], 2),
              (frontend + ["--frontend-cert", marker], 2),
              (raw_base + ["--frontend-cert", marker, "--frontend-key", marker], 2),
              (base + ["--route-preface"], 2),
              (frontend + ["--route-preface", "--route-preface"], 2),
              (frontend + ["--route-preface", "true"], 2),
              (base + ["--allow-region", "1:702:1"], 2),
              (frontend + ["--route-preface", "--allow-region", "1:702:1", "--allow-region", "1:702:1"], 2),
              (frontend + ["--route-preface", "--max-regions", "1", "--allow-region", "1:702:1"], 2)]
    for value in ("0", "1025", "-1", "+1", "1 ", marker):
        cases.append((frontend + ["--route-preface", "--max-regions", value], 2))
    for value in ("0:1:1", "1:0:1", "1:1:0", "1:65536:1", "9223372036854775808:1:1",
                  "1:1:9223372036854775808", "1:2", "1:2:3:4", "1:+2:3", "1:2:3 ", marker):
        cases.append((frontend + ["--route-preface", "--allow-region", value], 2))
    for flag,value in (("--map-id","65536"),("--world-id","9223372036854775808"),
                       ("--region-id","9223372036854775808")):
        cases.append((changed(flag,value),2))
    # Exercise final default-region insertion/capacity checks, not --help's early return.
    many = frontend + ["--route-preface", "--max-regions", "64"]
    for region in range(2,66):
        many += ["--allow-region", "1:701:" + str(region)]
    cases.append((many,2))
    cases.append((many + ["--allow-region", "1:702:1"],2))
    cases.append((frontend + ["--route-preface", "--allow-region", "1:701:1", "--allow-region", "1:701:1"],2))
    try:
        for arguments, expected in cases:
            result = subprocess.run([str(executable), *arguments], stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, timeout=5, check=False)
            if result.returncode != expected:
                raise AssertionError("Gateway parser returned an unexpected exit code")
            if marker.encode("ascii") in result.stdout + result.stderr:
                raise AssertionError("Gateway parser echoed rejected private input")
        print("gateway_cli_tests: %d parser/privacy checks PASS (no network/storage started)" % len(cases))
        return 0
    except (OSError, subprocess.SubprocessError, AssertionError):
        print("gateway_cli_tests: FAIL (private command/output withheld)", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
