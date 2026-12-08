#!/usr/bin/env python3
"""Map Social flags must reject partial/invalid configuration without echoing values."""
import argparse
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    args = parser.parse_args()
    marker = "PRIVATE_MAP_SOCIAL_MARKER"
    fields = [("--social-ip", "127.0.0.1"), ("--social-port", "19009"),
              ("--social-node-id", "3"), ("--social-boot-id", "300"),
              ("--social-ca", marker+"_ca"), ("--social-cert", marker+"_cert"),
              ("--social-key", marker+"_key"), ("--social-world-id", "1")]
    cases = []
    for field in fields:
        cases.append(list(field))
    for omitted in range(len(fields)):
        cases.append([value for index, pair in enumerate(fields) if index != omitted for value in pair])
    all_flags = [value for pair in fields for value in pair]
    cases.append(all_flags)  # registered mode is mandatory
    for name, invalid in (("--social-ip", marker), ("--social-port", "0"), ("--social-port", "65536"),
                          ("--social-node-id", "0"), ("--social-boot-id", "0"), ("--social-world-id", "0"),
                          ("--social-world-id", "9223372036854775808"), ("--social-ca", ""),
                          ("--social-cert", ""), ("--social-key", "")):
        cases.append([value for flag, original in fields for value in (flag, invalid if flag == name else original)])
    for index, case in enumerate(cases):
        result = subprocess.run([str(args.exe.resolve(strict=True)), *case], capture_output=True, timeout=5)
        if result.returncode != 2 or marker.encode() in result.stdout+result.stderr:
            raise AssertionError("Map Social parser/privacy case %d failed" % index)
    print("PASS Map Social parser/privacy %d cases" % len(cases))


if __name__ == "__main__":
    main()
