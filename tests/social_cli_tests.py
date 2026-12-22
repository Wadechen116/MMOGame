#!/usr/bin/env python3
"""Social startup parser boundaries; never creates storage or starts services."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    executable = parser.parse_args().exe.resolve(strict=True)
    marker = "SOCIAL_PRIVATE_MARKER"
    with tempfile.TemporaryDirectory(prefix="mmo_social_cli_") as temporary:
        database = Path(temporary) / "unopened.db"
        base = ["--db", "sqlite:"+str(database), "--world-id", "1", "--node-id", "3", "--boot-id", "300",
                "--listen", "127.0.0.1", "--advertise-ip", "127.0.0.1", "--port", "19002",
                "--ca", marker, "--cert", marker, "--key", marker, "--peer", "2",
                "--registry-ip", "127.0.0.1", "--registry-port", "19443", "--registry-node-id", "1",
                "--registry-ca", marker, "--registry-cert", marker, "--registry-key", marker]
        def changed(flag, value):
            arguments = base.copy()
            arguments[arguments.index(flag)+1] = value
            return arguments
        cases = [([],2),(["--help"],0),(base+["--help"],0)]
        for index in range(0,len(base),2):
            cases.append((base[:index]+base[index+2:],2))
        for flag in ("--world-id","--node-id","--boot-id","--port","--registry-node-id","--registry-port"):
            for value in ("0","-1","+1","1 ","18446744073709551616"):
                cases.append((changed(flag,value),2))
        for flag in ("--listen","--advertise-ip","--registry-ip"):
            cases.append((changed(flag,"not-an-address"),2))
        for flag in ("--ca","--cert","--key","--registry-ca","--registry-cert","--registry-key"):
            cases.append((changed(flag,""),2))
        for flag in ("--max-workers","--max-queued","--max-requests","--timeout-ms","--startup-ms"):
            cases.append((base+[flag,"0"],2))
            cases.append((base+[flag,"18446744073709551616"],2))
        cases.extend(((base+["--peer","2"],2),(base+["--peer","3"],2),
                      (base+["--peer","4","--help"],0),
                      (base+["--world-id","1"],2),
                      (changed("--db","postgres:host=127.0.0.1 password="+marker),2),
                      (changed("--db","postgres:postgresql://u:"+marker+"@localhost/db"),2),
                      (base+["--unknown",marker],2),(base+["--db-env","MMO_SOCIAL_SECRET_TEST"],2)))
        cases.extend(((base+["--exp-profile","invalid"],2),
                      (base+["--exp-profile","legacy","--help"],0),
                      (base+["--exp-profile","exp16"],2),
                      (base+["--exp-profile","exp16","--db-instance-id","schema16_trusted_id","--help"],0),
                      (base+["--exp-profile","exp16","--db-instance-id",marker+"!"],2),
                      (base+["--db-instance-id","x"],2),
                      (base+["--exp-profile","legacy","--exp-profile","exp16"],2)))
        environment = os.environ.copy()
        environment["MMO_SOCIAL_SECRET_TEST"] = "postgres:password="+marker
        for index,(arguments,expected) in enumerate(cases):
            result = subprocess.run([str(executable),*arguments],capture_output=True,timeout=5,env=environment,check=False)
            assert result.returncode == expected, "Social parser case %d had wrong exit" % index
            assert marker.encode() not in result.stdout+result.stderr, "Social parser disclosed rejected input"
            assert not database.exists(), "Social parser opened storage"
        print("social_cli_tests: %d parser/privacy checks PASS" % len(cases))


if __name__ == "__main__":
    main()
