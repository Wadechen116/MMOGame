#!/usr/bin/env python3
"""Exercise the real, one-shot NodeChannel probe with owned loopback peers.

The TLS directory is the output of tools/generate_rehearsal_certs.py. These
checks do not create Registry admissions or exercise world authority.
"""

import argparse
import json
from pathlib import Path
import queue
import subprocess
import sys
import threading


def reports(text):
    return [json.loads(line) for line in text.splitlines() if line.startswith('{')]


def arguments(executable, mode, tls, *, port=0, node=4, boot=400, peer="3@300", ca="ca.crt", cert=None):
    certificate = cert or f"node{node}.crt"
    key = certificate[:-4] + ".key"
    return [str(executable), mode, "--address", "127.0.0.1", "--port", str(port),
            "--node", str(node), "--boot", str(boot), "--peer", peer,
            "--ca", str(tls / ca), "--cert", str(tls / certificate), "--key", str(tls / key),
            "--timeout-ms", "1500"]


def run_pair(executable, tls, *, client_peer="4@400", client_boot=300,
             client_ca="ca.crt", client_cert=None, success=True):
    server = subprocess.Popen(arguments(executable, "listen", tls), stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
    ready_queue = queue.Queue(maxsize=1)

    def first_line():
        ready_queue.put(server.stdout.readline())

    reader = threading.Thread(target=first_line, daemon=True)
    reader.start()
    try:
        line = ready_queue.get(timeout=8)
        ready = json.loads(line)
        assert ready.get("event") == "ready" and type(ready.get("port")) is int and ready["port"] > 0, \
            "probe listener did not publish a dynamic port"
        reader.join(timeout=1)
        client = subprocess.run(arguments(executable, "connect", tls, port=ready["port"], node=3,
                                         boot=client_boot, peer=client_peer, ca=client_ca, cert=client_cert),
                                capture_output=True, text=True, timeout=12, check=False)
        server_output = server.communicate(timeout=12)[0]
        client_reports = reports(client.stdout + client.stderr)
        server_reports = reports(server_output)
        if success:
            assert client.returncode == server.returncode == 0, "real NodeChannel pair failed"
            assert client_reports[-1] == {"event": "passed", "localNode": 3, "localBoot": 300,
                                          "peerNode": 4, "peerBoot": 400}, "client identity report mismatch"
            assert server_reports[-1] == {"event": "passed", "localNode": 4, "localBoot": 400,
                                          "peerNode": 3, "peerBoot": 300}, "listener identity report mismatch"
        else:
            assert client.returncode != 0, "negative client unexpectedly passed"
            assert not any(row.get("event") == "passed" for row in client_reports), \
                "negative control published client success"
            assert client_reports and client_reports[-1].get("event") == "failed", \
                "negative control did not publish a sanitized failure"
            # A wrong *expected server boot* is a connector-side assertion after
            # receipt. The server can already have sent its fixed reply; do not
            # claim this proves application admission or mutual rejection.
            if client_peer != "4@401":
                assert server.returncode != 0 and not any(row.get("event") == "passed" for row in server_reports), \
                    "listener accepted an invalid client transport or boot"
        return 1
    finally:
        if server.poll() is None:
            server.terminate()
            try:
                server.wait(timeout=3)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait(timeout=3)
        reader.join(timeout=1)
        if server.stdout:
            server.stdout.close()


def parser_checks(executable, tls):
    base = arguments(executable, "connect", tls, port=1, node=3, boot=300, peer="4@400")
    marker = "NODE_PROBE_PRIVATE_MARKER"
    cases = [[], [marker], ["listen"], ["connect", "--unknown", marker]]
    substitutions = {
        "--address": ("localhost", marker, "::1%" + marker),
        "--port": ("0", "65536", marker),
        "--node": ("0", "-1", "9223372036854775808", marker),
        "--boot": ("0", "+1", "1 ", marker),
        "--peer": ("4", "4@0", "0@400", "4@400@1", "4@" + marker),
        "--timeout-ms": ("0", "60001", marker),
    }
    for name, values in substitutions.items():
        for value in values:
            argv = base[1:].copy()
            argv[argv.index(name) + 1] = value
            cases.append(argv)
    cases += [base[1:] + ["--node", marker], base[1:] + ["--key"], base[1:] + ["--key", marker]]
    for index, argv in enumerate(cases):
        result = subprocess.run([str(executable), *argv], capture_output=True, text=True,
                                timeout=5, check=False)
        assert result.returncode == 2, f"invalid parser case {index} did not exit 2"
        output = result.stdout + result.stderr
        assert marker not in output and str(tls) not in output, "invalid parser input was disclosed"
        assert reports(output) == [{"event": "failed", "stage": "arguments", "channelError": None}], \
            "invalid parser response was not sanitized"
    return len(cases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--tls", type=Path, required=True)
    args = parser.parse_args()
    executable = args.exe.resolve(strict=True)
    tls = args.tls.resolve(strict=True)
    for name in ("ca.crt", "node3.crt", "node3.key", "node4.crt", "node4.key",
                 "frontend-ca.crt", "frontend.crt", "frontend.key"):
        if not (tls / name).is_file():
            parser.error("required test-only TLS fixture is incomplete")
    count = parser_checks(executable, tls)
    count += run_pair(executable, tls)
    count += run_pair(executable, tls, client_boot=301, success=False)
    count += run_pair(executable, tls, client_peer="4@401", success=False)
    count += run_pair(executable, tls, client_peer="2@200", success=False)
    count += run_pair(executable, tls, client_ca="frontend-ca.crt", success=False)
    count += run_pair(executable, tls, client_cert="frontend.crt", success=False)
    print("node_channel_probe_tests: %d parser/real-transport checks PASS" % count)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as error:
        print("node_channel_probe_tests: FAIL " + str(error), file=sys.stderr)
        sys.exit(1)
    except Exception as error:
        # TimeoutExpired carries argv including private file paths; do not echo it.
        print("node_channel_probe_tests: FAIL exception=" + type(error).__name__, file=sys.stderr)
        sys.exit(1)
