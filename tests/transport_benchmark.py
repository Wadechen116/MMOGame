#!/usr/bin/env python3
"""Compare transports with concurrent, unauthenticated TCP heartbeat round trips.

A release Hello is completed before measurement, without account authentication.
This is a transport microbenchmark, not an MMORPG player-capacity measurement.
Each connected client keeps at most one heartbeat outstanding. Run the same
arguments against each server binary; use --label and --output to retain results.
"""

import argparse
import asyncio
import json
import math
from pathlib import Path
import platform
import random
import socket
import struct
import sys
import tempfile
import time

from client_release import async_hello
from durability_smoke import free_port
from benchmark_common import describe_binary
from persistence_smoke import OwnedServer
from server_smoke import HEADER, HEARTBEAT, HEARTBEAT_ACK, packet

REQUEST = packet(HEARTBEAT, b"\1")
SAMPLE_LIMIT = 100000


class Measurements:
    def __init__(self):
        self.connected = 0
        self.connection_failures = 0
        self.response_failures = 0
        self.warmup_responses = 0
        self.completed = 0
        self.trailing_responses = 0
        self.samples = []
        self.errors = []
        self.random = random.Random(0)

    def fail(self, client_id, stage, error):
        if stage == "connect":
            self.connection_failures += 1
        else:
            self.response_failures += 1
        if len(self.errors) < 16:
            self.errors.append({"client": client_id, "stage": stage,
                                "error": type(error).__name__ + ": " + str(error)})

    def record(self, latency_ms):
        self.completed += 1
        # Uniform reservoir sampling bounds memory independently of throughput.
        if len(self.samples) < SAMPLE_LIMIT:
            self.samples.append(latency_ms)
        else:
            index = self.random.randrange(self.completed)
            if index < SAMPLE_LIMIT:
                self.samples[index] = latency_ms


def percentile(sorted_values, probability):
    if not sorted_values:
        return None
    location = (len(sorted_values) - 1) * probability
    lower = int(location)
    upper = min(lower + 1, len(sorted_values) - 1)
    return sorted_values[lower] + (sorted_values[upper] - sorted_values[lower]) * (location - lower)


async def exchange(reader, writer):
    writer.write(REQUEST)
    await writer.drain()
    header = await reader.readexactly(HEADER.size)
    opcode, body_size = HEADER.unpack(header)
    if opcode != HEARTBEAT_ACK or body_size != 1:
        raise ValueError("expected one-byte heartbeat acknowledgement, got opcode=%d size=%d" % (opcode, body_size))
    if await reader.readexactly(1) != b"\1":
        raise ValueError("unexpected heartbeat acknowledgement payload")


async def close_writer(writer):
    writer.close()
    try:
        await asyncio.wait_for(writer.wait_closed(), timeout=1)
    except (OSError, asyncio.TimeoutError):
        pass


async def workload(host, port, args, measurements):
    connections = []
    clock = asyncio.get_running_loop().time
    began = clock()

    async def connect(client_id):
        writer = None
        try:
            reader, writer = await asyncio.wait_for(
                asyncio.open_connection(host, port, limit=4096), args.connect_timeout)
            transport_socket = writer.get_extra_info("socket")
            if transport_socket is not None:
                transport_socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            await async_hello(reader, writer, args.connect_timeout)
            connections.append((client_id, reader, writer))
            measurements.connected += 1
        except (OSError, EOFError, AssertionError, asyncio.IncompleteReadError, asyncio.TimeoutError) as error:
            if writer is not None:
                writer.close()
            measurements.fail(client_id, "connect", error)

    try:
        await asyncio.gather(*(connect(index) for index in range(args.clients)))
        connect_finished = clock()
        measure_from = connect_finished + args.warmup
        stop_at = measure_from + args.duration

        async def client_loop(client_id, reader, writer):
            while clock() < stop_at:
                started = clock()
                try:
                    await asyncio.wait_for(exchange(reader, writer), args.response_timeout)
                except (OSError, EOFError, ValueError, asyncio.IncompleteReadError, asyncio.TimeoutError) as error:
                    measurements.fail(client_id, "response", error)
                    return
                finished = clock()
                if started < measure_from:
                    measurements.warmup_responses += 1
                elif finished <= stop_at:
                    measurements.record((finished - started) * 1000)
                else:
                    measurements.trailing_responses += 1
                if args.interval:
                    # The optional interval is between request starts, not an
                    # added delay after each response. There is still one in flight.
                    delay = min(started + args.interval, stop_at) - clock()
                    if delay > 0:
                        await asyncio.sleep(delay)

        await asyncio.gather(*(client_loop(*connection) for connection in connections))
        # Preserve the same measurement window even when every connection fails.
        if clock() < stop_at:
            await asyncio.sleep(stop_at - clock())
        return {"connect_phase_seconds": connect_finished - began,
                "measurement_window_seconds": args.duration,
                "wall_seconds_before_teardown": clock() - began}
    finally:
        await asyncio.gather(*(close_writer(writer) for _, _, writer in connections))


def report(args, executable, port, measurements, timing):
    samples = sorted(measurements.samples)
    return {
        "label": args.label,
        "scope": "unauthenticated TCP heartbeat transport microbenchmark",
        "executable": str(executable),
        "environment": {"python": platform.python_version(), "os": platform.platform(),
                        "asyncio_policy": type(asyncio.get_event_loop_policy()).__name__},
        "workload": {"clients_requested": args.clients, "duration_seconds": args.duration,
                     "warmup_seconds": args.warmup, "request_start_interval_seconds": args.interval,
                     "connect_timeout_seconds": args.connect_timeout,
                     "response_timeout_seconds": args.response_timeout,
                     "max_outstanding_per_client": 1, "tcp_nodelay": True,
                     "request_bytes": len(REQUEST), "response_bytes": HEADER.size + 1,
                     "host": "127.0.0.1", "port": port},
        "connections_established": measurements.connected,
        "connection_failures": measurements.connection_failures,
        "response_failures": measurements.response_failures,
        "completed_round_trips": measurements.completed,
        "throughput_requests_per_second": measurements.completed / args.duration,
        "warmup_round_trips_excluded": measurements.warmup_responses,
        "trailing_round_trips_excluded": measurements.trailing_responses,
        "rtt_ms": {"p50": percentile(samples, 0.50), "p95": percentile(samples, 0.95),
                   "p99": percentile(samples, 0.99), "samples": len(samples),
                   "sample_limit": SAMPLE_LIMIT, "sampling": "uniform reservoir over measured round trips"},
        "timing": timing,
        "first_errors": measurements.errors,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True, metavar="SERVER_EXE")
    parser.add_argument("--label", default="unlabeled")
    parser.add_argument("--output", type=Path, help="optional JSON result file")
    parser.add_argument("--clients", type=int, default=64)
    parser.add_argument("--duration", type=float, default=5)
    parser.add_argument("--warmup", type=float, default=0.5)
    parser.add_argument("--interval", type=float, default=0, help="seconds between request starts per client; 0=continuous")
    parser.add_argument("--connect-timeout", type=float, default=5)
    parser.add_argument("--response-timeout", type=float, default=2)
    parser.add_argument("--port", type=int, help="default: choose an available local port")
    args = parser.parse_args()
    if not 1 <= args.clients <= 1000:
        parser.error("clients must be 1..1000")
    if not all(math.isfinite(value) for value in (args.duration, args.warmup, args.interval,
                                                 args.connect_timeout, args.response_timeout)):
        parser.error("all timing arguments must be finite")
    if not 0.1 <= args.duration <= 10 or not 0 <= args.warmup <= 2 or not 0 <= args.interval <= 1:
        parser.error("duration must be 0.1..10, warmup 0..2 and interval 0..1 seconds")
    if not 0.1 <= args.connect_timeout <= 8 or not 0.1 <= args.response_timeout <= 3:
        parser.error("connect timeout must be 0.1..8 and response timeout 0.1..3 seconds")
    if args.port is not None and not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    # At most 8s connect + 2s warmup + 10s workload + 3s final reply + 2s
    # teardown + 1s scheduling margin: below the 30s unauthenticated deadline.
    global_timeout = args.connect_timeout + args.warmup + args.duration + args.response_timeout + 3
    measurements = Measurements()
    server = None
    with tempfile.TemporaryDirectory(prefix="mmogame_transport_") as temporary:
        work = Path(temporary)
        log_path = work / "server.log"
        with log_path.open("wb") as log:
            try:
                executable = args.spawn.resolve(strict=True)
                binary = describe_binary(executable)
                port = args.port or free_port()
                server = OwnedServer(executable, work / "benchmark.db", "127.0.0.1", port, 10, log)
                server.start()
                async def bounded_workload():
                    return await asyncio.wait_for(workload("127.0.0.1", port, args, measurements),
                                                  timeout=global_timeout)
                began = time.perf_counter()
                timing = asyncio.run(bounded_workload())
                timing["total_wall_seconds_with_teardown"] = time.perf_counter() - began
                result = report(args, executable, port, measurements, timing)
                result.update(binary)
                serialized = json.dumps(result, indent=2, sort_keys=True)
                if args.output:
                    args.output.write_text(serialized + "\n", encoding="utf-8")
                print(serialized, flush=True)
                return 1 if measurements.connection_failures or measurements.response_failures or not measurements.completed else 0
            except (OSError, EOFError, RuntimeError, ValueError, asyncio.TimeoutError) as error:
                print("FAIL: %s: %s" % (type(error).__name__, error), file=sys.stderr, flush=True)
                print(log_path.read_text(encoding="utf-8", errors="replace")[-8000:], file=sys.stderr)
                return 1
            finally:
                if server is not None:
                    server.stop()


if __name__ == "__main__":
    sys.exit(main())
