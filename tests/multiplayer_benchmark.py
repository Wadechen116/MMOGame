#!/usr/bin/env python3
"""Measure crowded safe-zone movement synchronization over the actual game protocol.

This workload creates authenticated world players and sends movement inputs.
It measures generator-to-self/observer application latency, not one-way network
latency, combat capacity, or server tick time. The private fixture deliberately
uses PBKDF2-1000 for load setup; production authentication tests remain separate.
"""

import argparse
from array import array
import asyncio
from collections import deque
from contextlib import closing
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import sqlite3
import struct
import sys
import tempfile
import time

from durability_smoke import free_port
from benchmark_common import describe_binary
from persistence_smoke import OwnedServer
from server_smoke import (
    HEADER, LOGIN, CREATE, MOVE, HEARTBEAT, LOGOUT, LOGIN_RESULT_TYPE,
    LOGIN_RESULT, CREATED, ENTER, LEAVE, MOVED, HEARTBEAT_ACK,
    PLAYER_ENTER, PLAYER_MOVE, packet, text32,
)

SAMPLE_CAP = 50000
PASSWORD = "isolated_benchmark_password"


class Samples:
    def __init__(self):
        self.count = 0
        self.values = []
        self.random = random.Random(0)

    def add(self, value):
        self.count += 1
        if len(self.values) < SAMPLE_CAP:
            self.values.append(value)
        else:
            index = self.random.randrange(self.count)
            if index < SAMPLE_CAP:
                self.values[index] = value

    def result(self):
        values = sorted(self.values)
        def percentile(p):
            if not values:
                return None
            place = (len(values) - 1) * p
            low = int(place)
            high = min(low + 1, len(values) - 1)
            return values[low] + (values[high] - values[low]) * (place - low)
        return {"p50": percentile(.50), "p95": percentile(.95), "p99": percentile(.99),
                "observations": self.count, "reservoir_samples": len(values), "sample_cap": SAMPLE_CAP}


def seed_fixture(db_path, count):
    fixtures = []
    with closing(sqlite3.connect(str(db_path), timeout=5, isolation_level=None)) as database:
        database.execute("PRAGMA foreign_keys=ON")
        if database.execute("PRAGMA user_version").fetchone()[0] < 1:
            raise RuntimeError("server did not migrate its private database")
        database.execute("BEGIN IMMEDIATE")
        for index in range(count):
            salt = os.urandom(16)
            digest = hashlib.pbkdf2_hmac("sha256", PASSWORD.encode("ascii"), salt, 1000, dklen=32)
            encoded = "$pbkdf2-sha256$1000$%s$%s" % (salt.hex(), digest.hex())
            username, name = "bench_%04d" % index, "bot%04d" % index
            cursor = database.execute("INSERT INTO accounts(username,password_hash) VALUES(?,?)", (username, encoded))
            # Every source stays inside the r=10 spawn safe zone. Even 1000
            # clients share this compact region; this is deliberately crowded.
            x = struct.unpack("<f", struct.pack("<f", 48 + (index % 16) * .03))[0]
            y = struct.unpack("<f", struct.pack("<f", 48 + ((index // 16) % 16) * .03))[0]
            database.execute("INSERT INTO characters(account_id,name,class_id,level,hp,mp,map_id,x,y) "
                             "VALUES(?,?,0,1,100,50,1,?,?)", (cursor.lastrowid, name, x, y))
            fixtures.append((username, name, x, y))
        database.execute("COMMIT")
    return fixtures


from client_release import async_hello


class Bot:
    def __init__(self, harness, index, fixture):
        self.harness, self.index = harness, index
        self.username, self.name, self.base_x, self.base_y = fixture
        self.session = 0
        self.reader = self.writer = self.reader_task = None
        self.login_result = self.created = self.first_position = None
        self.closed = asyncio.Event()
        self.heartbeats = deque()
        self.initial = {}
        self.x = self.y = self.visible = self.removed = self.last_sequence = None
        self.bytes_received = 0
        self.expected_close = False
        self.targets = array("f", (self.base_x + harness.step * (seq + 1) for seq in range(harness.steps)))
        self.sent = array("d", [0]) * harness.steps

    async def open(self):
        loop = asyncio.get_running_loop()
        self.login_result, self.created, self.first_position = (loop.create_future() for _ in range(3))
        self.reader, self.writer = await asyncio.wait_for(
            asyncio.open_connection("127.0.0.1", self.harness.port, limit=262144), self.harness.args.timeout)
        transport_socket = self.writer.get_extra_info("socket")
        if transport_socket:
            import socket
            transport_socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        await async_hello(self.reader, self.writer, self.harness.args.timeout)
        self.reader_task = asyncio.create_task(self.receive())
        self.writer.write(packet(LOGIN, text32(self.username) + text32(PASSWORD)))
        await self.writer.drain()
        await asyncio.wait_for(asyncio.shield(self.login_result), self.harness.args.timeout)
        self.writer.write(packet(CREATE, text32(self.name) + b"\0"))
        await self.writer.drain()
        await asyncio.wait_for(asyncio.shield(self.created), self.harness.args.timeout)
        await asyncio.wait_for(asyncio.shield(self.first_position), self.harness.args.timeout)

    def freeze(self):
        count = len(self.harness.bots)
        self.x, self.y = array("f", [math.nan]) * count, array("f", [math.nan]) * count
        self.visible, self.removed = bytearray(count), bytearray(count)
        self.last_sequence = array("i", [-1]) * count
        for identifier, position in self.initial.items():
            index = self.harness.ids.get(identifier)
            if index is not None:
                self.x[index], self.y[index] = position
                self.visible[index] = 1
        self.initial.clear()

    def position(self, identifier, x, y, entering=False):
        if not math.isfinite(x) or not math.isfinite(y):
            raise ValueError("nonfinite world position")
        if self.x is None:
            if identifier not in self.initial and len(self.initial) >= self.harness.args.clients:
                raise ValueError("initial player-state count exceeded fixture cap")
            self.initial[identifier] = (x, y)
            return
        index = self.harness.ids.get(identifier)
        if index is None:
            self.harness.unknown_player_messages += 1
            return
        if self.removed[index]:
            if entering:
                self.harness.reentered_after_leave += 1
            else:
                self.harness.moves_after_leave += 1
        self.x[index], self.y[index] = x, y
        self.visible[index] = 1

    def dispatch(self, opcode, buffer, offset, size, received):
        h = self.harness
        if opcode == LOGIN_RESULT_TYPE:
            if size != LOGIN_RESULT.size:
                raise ValueError("invalid login response size")
            success, identifier, message = LOGIN_RESULT.unpack_from(buffer, offset)
            if success != 1 or identifier == 0:
                raise RuntimeError("bot login rejected: " + message.split(b"\0", 1)[0].decode("ascii", "replace"))
            self.session = identifier
            h.ids[identifier] = self.index
            if not self.login_result.done():
                self.login_result.set_result(identifier)
        elif opcode == CREATED:
            if size != 4 or struct.unpack_from("<I", buffer, offset)[0] != self.session:
                raise ValueError("invalid CREATED identity")
            if not self.created.done():
                self.created.set_result(self.session)
        elif opcode == ENTER:
            if size != PLAYER_ENTER.size:
                raise ValueError("invalid player entry size")
            entry = PLAYER_ENTER.unpack_from(buffer, offset)
            self.position(entry[0], entry[4], entry[5], entering=True)
        elif opcode == MOVED:
            if size != PLAYER_MOVE.size:
                raise ValueError("invalid player movement size")
            identifier, x, y, _ = PLAYER_MOVE.unpack_from(buffer, offset)
            self.position(identifier, x, y)
            if identifier == self.session and not self.first_position.done():
                self.first_position.set_result((x, y))
            if self.x is not None and identifier in h.ids:
                source_index = h.ids[identifier]
                source = h.bots[source_index]
                sequence = int(round((x - source.base_x) / h.step)) - 1
                matched = (0 <= sequence < h.steps and x == source.targets[sequence]
                           and y == source.base_y and source.sent[sequence] > 0)
                if h.measure_start <= received <= h.measure_end:
                    if matched:
                        previous = self.last_sequence[source_index]
                        if sequence > previous:
                            if previous >= 0:
                                h.input_version_gaps += max(0, sequence - previous - 1)
                            self.last_sequence[source_index] = sequence
                            if source_index == self.index:
                                h.self_messages += 1
                                h.self_latency.add((received - source.sent[sequence]) * 1000)
                            else:
                                h.observer_messages += 1
                                h.observer_latency.add((received - source.sent[sequence]) * 1000)
                        else:
                            h.duplicate_or_old += 1
                    else:
                        h.unmatched_corrections += 1
        elif opcode == LEAVE:
            if size != 4:
                raise ValueError("invalid player leave size")
            identifier = struct.unpack_from("<I", buffer, offset)[0]
            index = h.ids.get(identifier)
            if self.x is None:
                self.initial.pop(identifier, None)
            elif index is not None:
                self.visible[index] = 0
                self.removed[index] = 1
                self.x[index] = self.y[index] = math.nan
        elif opcode == HEARTBEAT_ACK:
            if size != 1 or buffer[offset] != 1 or not self.heartbeats:
                raise ValueError("unexpected heartbeat acknowledgement")
            self.heartbeats.popleft().set_result(True)
        elif opcode == 1026:
            if size != 132:
                raise ValueError("invalid server error size")
            message = bytes(buffer[offset + 4:offset + 132]).split(b"\0", 1)[0]
            raise RuntimeError("server rejected bot request: " + message.decode("ascii", "replace"))

    async def receive(self):
        buffer = bytearray()
        loop = asyncio.get_running_loop()
        try:
            while True:
                chunk = await self.reader.read(262144)
                received = loop.time()
                if not chunk:
                    if buffer:
                        raise EOFError("truncated outbound packet")
                    if not self.expected_close:
                        raise EOFError("bot disconnected during workload")
                    break
                if self.harness.measure_start <= received <= self.harness.measure_end:
                    self.bytes_received += len(chunk)
                buffer.extend(chunk)
                consumed = 0
                while len(buffer) - consumed >= HEADER.size:
                    opcode, size = HEADER.unpack_from(buffer, consumed)
                    if size > 1024 * 1024:
                        raise ValueError("excessive outbound frame")
                    end = consumed + HEADER.size + size
                    if end > len(buffer):
                        break
                    self.dispatch(opcode, buffer, consumed + HEADER.size, size, received)
                    consumed = end
                if consumed:
                    del buffer[:consumed]  # One compaction per read, never per packet.
                if len(buffer) > 1024 * 1024 + HEADER.size:
                    raise ValueError("outbound buffer cap exceeded")
        except asyncio.CancelledError:
            raise
        except Exception as error:
            self.harness.fail("bot %d: %s: %s" % (self.index, type(error).__name__, error))
            for pending in (self.login_result, self.created, self.first_position, *self.heartbeats):
                if pending is not None and not pending.done():
                    pending.set_exception(RuntimeError(str(error)))
        finally:
            self.closed.set()

    async def barrier(self):
        if self.closed.is_set():
            raise EOFError("cannot barrier a closed bot")
        future = asyncio.get_running_loop().create_future()
        self.heartbeats.append(future)
        self.writer.write(packet(HEARTBEAT, b"\1"))
        await self.writer.drain()
        await asyncio.wait_for(asyncio.shield(future), self.harness.args.timeout)

    async def close(self):
        self.expected_close = True
        if self.writer is not None:
            self.writer.close()
            try:
                await asyncio.wait_for(self.writer.wait_closed(), 1)
            except (OSError, asyncio.TimeoutError):
                pass
        if self.reader_task is not None:
            self.reader_task.cancel()
            await asyncio.gather(self.reader_task, return_exceptions=True)
        for pending in (self.login_result, self.created, self.first_position, *self.heartbeats):
            if pending is not None and pending.done() and not pending.cancelled():
                pending.exception()  # Consume failures from setup futures cancelled by the global deadline.


class Harness:
    def __init__(self, args, port, fixtures):
        self.args, self.port = args, port
        self.main_steps = math.ceil(args.duration * args.input_hz)
        self.steps = self.main_steps + 6
        self.step = min(.01, 1.5 / (self.steps + 1))
        self.ids = {}
        self.bots = [Bot(self, index, fixture) for index, fixture in enumerate(fixtures)]
        self.measure_start = self.measure_end = -math.inf
        self.self_latency, self.observer_latency = Samples(), Samples()
        self.loop_lag, self.generator_lag = Samples(), Samples()
        self.inputs = self.self_messages = self.observer_messages = 0
        self.input_version_gaps = self.generator_skipped_ticks = 0
        self.duplicate_or_old = self.unmatched_corrections = 0
        self.moves_after_leave = self.reentered_after_leave = self.unknown_player_messages = 0
        self.failures = []
        self.failure_count = 0
        self.initial_visibility = self.final_convergence = self.ghosts_removed = None
        self.leaving_count = 0
        self.monitor_stop = False

    def fail(self, message):
        self.failure_count += 1
        if len(self.failures) < 16:
            self.failures.append(message)

    async def wait_condition(self, predicate, description):
        deadline = asyncio.get_running_loop().time() + self.args.timeout
        while not predicate():
            if self.failure_count:
                raise RuntimeError(self.failures[0])
            if asyncio.get_running_loop().time() >= deadline:
                raise TimeoutError(description)
            await asyncio.sleep(.01)

    async def barriers(self, bots):
        await asyncio.gather(*(bot.barrier() for bot in bots))

    def converged(self, observers, sources):
        for observer in observers:
            for source in sources:
                index = source.index
                if not observer.visible[index] or not source.visible[index]:
                    return False
                if (abs(observer.x[index] - source.x[index]) > .0001 or
                        abs(observer.y[index] - source.y[index]) > .0001):
                    return False
        return True

    async def monitor(self):
        clock = asyncio.get_running_loop().time
        expected = clock() + .01
        while not self.monitor_stop:
            await asyncio.sleep(max(0, expected - clock()))
            now = clock()
            if self.measure_start <= now <= self.measure_end:
                self.loop_lag.add(max(0, now - expected) * 1000)
            expected = now + .01

    async def send_tick(self, bots, sequence, measured):
        clock = asyncio.get_running_loop().time
        for bot in bots:
            bot.sent[sequence] = clock()
            bot.writer.write(packet(MOVE, struct.pack("<ffB", bot.targets[sequence], bot.base_y, 3)))
            if measured:
                self.inputs += 1
        await asyncio.gather(*(bot.writer.drain() for bot in bots))

    async def run(self):
        clock = asyncio.get_running_loop().time
        monitor = None
        try:
            await asyncio.wait_for(asyncio.gather(*(bot.open() for bot in self.bots)), self.args.setup_timeout)
            for bot in self.bots:
                bot.freeze()
            await self.barriers(self.bots)
            await self.wait_condition(lambda: all(all(bot.visible) for bot in self.bots),
                                      "not all safe-zone players became mutually visible")
            self.initial_visibility = True
            await asyncio.sleep(.1)  # Earn initial server-time movement credit.
            self.measure_start = clock()
            self.measure_end = self.measure_start + self.args.duration
            monitor = asyncio.create_task(self.monitor())
            sequence = 0
            while sequence < self.main_steps and clock() < self.measure_end:
                scheduled = self.measure_start + sequence / self.args.input_hz
                if clock() < scheduled:
                    await asyncio.sleep(scheduled - clock())
                now = clock()
                if now >= self.measure_end:
                    break
                # Never manufacture catch-up bursts if Python cannot sustain the
                # offered rate; report the skipped generator slots explicitly.
                latest = min(self.main_steps - 1, int((now - self.measure_start) * self.args.input_hz))
                if latest > sequence:
                    self.generator_skipped_ticks += latest - sequence
                    sequence = latest
                    scheduled = self.measure_start + sequence / self.args.input_hz
                self.generator_lag.add(max(0, now - scheduled) * 1000)
                await self.send_tick(self.bots, sequence, True)
                sequence += 1
            if clock() < self.measure_end:
                await asyncio.sleep(self.measure_end - clock())
            self.monitor_stop = True
            await monitor
            monitor = None
            # First barrier processes every source's final input. Second barrier
            # drains observer queues after all those inputs have been processed.
            await self.barriers(self.bots)
            await self.barriers(self.bots)
            await self.wait_condition(lambda: self.converged(self.bots, self.bots), "final world positions did not converge")
            self.final_convergence = True

            self.leaving_count = max(1, len(self.bots) // 5) if len(self.bots) > 1 else 0
            leaving, remaining = self.bots[:self.leaving_count], self.bots[self.leaving_count:]
            for bot in leaving:
                bot.expected_close = True
                bot.writer.write(packet(LOGOUT))
            if leaving:
                await asyncio.gather(*(bot.writer.drain() for bot in leaving))
                await asyncio.wait_for(asyncio.gather(*(bot.closed.wait() for bot in leaving)), self.args.timeout)
                await self.wait_condition(lambda: all(all(bot.removed[source.index] and not bot.visible[source.index]
                                                           for source in leaving) for bot in remaining),
                                          "departed players left ghost entities")
                # Keep real movement flowing after departures, then drain queues.
                # Any move/entry arriving after an observed LEAVE is a failure.
                for extra in range(6):
                    await asyncio.sleep(1 / self.args.input_hz)
                    await self.send_tick(remaining, self.main_steps + extra, False)
                await self.barriers(remaining)
                await self.barriers(remaining)
                await self.wait_condition(lambda: self.converged(remaining, remaining),
                                          "remaining world positions did not converge after departures")
            self.ghosts_removed = all(all(not bot.visible[source.index] for source in leaving) for bot in remaining)
            if self.moves_after_leave or self.reentered_after_leave:
                raise AssertionError("departed entity received a later move or entry")
            if not self.inputs or not self.self_messages or (len(self.bots) > 1 and not self.observer_messages):
                raise AssertionError("no matched movement samples; workload did not demonstrate synchronization")
            if self.failure_count:
                raise RuntimeError(self.failures[0])
        finally:
            self.monitor_stop = True
            if monitor is not None:
                monitor.cancel()
                await asyncio.gather(monitor, return_exceptions=True)
            await asyncio.gather(*(bot.close() for bot in self.bots), return_exceptions=True)

    def result(self):
        received = [bot.bytes_received for bot in self.bots]
        rates = [amount / self.args.duration for amount in received]
        return {
            "label": self.args.label,
            "scope": "authenticated crowded safe-zone movement and synchronization; no combat workload",
            "environment": {"python": platform.python_version(), "os": platform.platform()},
            "workload": {"clients": self.args.clients, "duration_seconds": self.args.duration,
                         "input_hz_per_source_requested": self.args.input_hz, "position_step_tiles": self.step,
                         "setup_password_pbkdf2_iterations": 1000, "server_extra_args": ["--kdf-iterations", "1000"],
                         "max_source_displacement_tiles": 1.5, "retained_receive_buffer_cap_bytes": 1048582,
                         "read_chunk_cap_bytes": 262144,
                         "state_storage": "dense O(clients squared) float/visibility arrays; fixed-length input timestamp arrays",
                         "memory_bounds": {"max_clients": 1000, "max_input_hz": 60, "max_duration_seconds": 10}},
            "packed_bot_array_bytes": sum(sum(len(value) * value.itemsize for value in
                                              (bot.targets, bot.sent, bot.x, bot.y, bot.last_sequence) if value is not None)
                                          + (len(bot.visible) + len(bot.removed) if bot.visible is not None else 0)
                                          for bot in self.bots),
            "connections_entered_world": sum(bot.session != 0 and bot.created is not None and bot.created.done()
                                              and not bot.created.cancelled() and bot.created.exception() is None for bot in self.bots),
            "inputs_sent_in_window": self.inputs,
            "actual_inputs_per_second": self.inputs / self.args.duration,
            "self_authoritative_fresh_messages": self.self_messages,
            "observer_fresh_messages": self.observer_messages,
            "observer_fanout_if_every_input_delivered": self.inputs * (self.args.clients - 1),
            "observer_fresh_delivery_fraction": (self.observer_messages / (self.inputs * (self.args.clients - 1))
                                                 if self.inputs and self.args.clients > 1 else None),
            "unmatched_authoritative_corrections": self.unmatched_corrections,
            "duplicate_or_old_matched_messages": self.duplicate_or_old,
            "matched_input_version_gaps": self.input_version_gaps,
            "generator_skipped_input_ticks": self.generator_skipped_ticks,
            "correlation": "source session ID plus exact float32 requested x/y; no protocol input sequence. Version gaps may reflect superseded snapshots or generator skips, not proven packet loss/coalescing.",
            "latency_ms": {"input_to_self_authority": self.self_latency.result(),
                           "input_to_observer": self.observer_latency.result(),
                           "generator_schedule_lag": self.generator_lag.result(), "event_loop_lag": self.loop_lag.result()},
            "latency_clock": "one load-generator monotonic clock, stamped immediately before each source write; observer receipt timestamp per parsed read batch",
            "received_bytes_in_window": sum(received),
            "received_bytes_per_second_total": sum(rates),
            "received_bytes_per_second_per_client": rates,
            "initial_all_peer_visibility": self.initial_visibility,
            "final_all_peer_position_convergence": self.final_convergence,
            "departed_clients": self.leaving_count,
            "departed_ghosts_removed": self.ghosts_removed,
            "moves_after_observed_leave": self.moves_after_leave,
            "entries_after_observed_leave": self.reentered_after_leave,
            "unknown_player_messages": self.unknown_player_messages,
            "failure_count": self.failure_count, "first_failures": self.failures,
        }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spawn", type=Path, required=True, metavar="SERVER_EXE")
    parser.add_argument("--clients", type=int, default=32)
    parser.add_argument("--duration", type=float, default=3)
    parser.add_argument("--input-hz", type=float, default=20)
    parser.add_argument("--timeout", type=float, default=10)
    parser.add_argument("--setup-timeout", type=float, default=20)
    parser.add_argument("--port", type=int)
    parser.add_argument("--label", default="unlabeled")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not 1 <= args.clients <= 1000 or not .1 <= args.duration <= 10 or not 1 <= args.input_hz <= 60:
        parser.error("clients must be 1..1000, duration .1..10 seconds, input-hz 1..60")
    if not 1 <= args.timeout <= 15 or not 1 <= args.setup_timeout <= 20:
        parser.error("timeout must be 1..15 seconds and setup-timeout 1..20")
    if args.port is not None and not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    server = harness = None
    result = None
    binary = None
    exit_code = 1
    with tempfile.TemporaryDirectory(prefix="mmogame_multiplayer_") as temporary:
        work = Path(temporary)
        log_path = work / "server.log"
        with log_path.open("wb") as log:
            try:
                executable = args.spawn.resolve(strict=True)
                binary = describe_binary(executable)
                server = OwnedServer(executable, work / "crowd.db", "127.0.0.1",
                                     args.port or free_port(), 10, log, extra_args=("--kdf-iterations", "1000"))
                server.start()  # Let the actual server own schema migration.
                server.stop()
                fixtures = seed_fixture(server.db_path, args.clients)
                server.start()
                harness = Harness(args, server.port, fixtures)
                async def bounded_run():
                    await asyncio.wait_for(harness.run(), args.setup_timeout + args.duration + args.timeout * 3 + 8)
                started = time.perf_counter()
                asyncio.run(bounded_run())
                result = harness.result()
                result["total_workload_wall_seconds"] = time.perf_counter() - started
                result["status"] = "passed"
                exit_code = 0
            except (OSError, EOFError, RuntimeError, ValueError, AssertionError, sqlite3.Error, asyncio.TimeoutError) as error:
                if harness is not None:
                    harness.fail("%s: %s" % (type(error).__name__, error))
                    result = harness.result()
                else:
                    result = {"label": args.label, "scope": "crowded movement synchronization",
                              "error": "%s: %s" % (type(error).__name__, error)}
                result["status"] = "failed"
                print(log_path.read_text(encoding="utf-8", errors="replace")[-8000:], file=sys.stderr)
            finally:
                if server is not None:
                    server.stop()
        metrics = []
        for line in log_path.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("[METRICS]"):
                try:
                    metrics.append(json.loads(line[len("[METRICS]"):].strip()))
                    if len(metrics) > 100:
                        del metrics[0]
                except ValueError:
                    pass
        result["server_metrics_emitted"] = metrics
        if binary is not None:
            result.update(binary)
        encoded = json.dumps(result, indent=2, sort_keys=True, allow_nan=False)
        if args.output:
            args.output.write_text(encoded + "\n", encoding="utf-8")
        print(encoded, flush=True)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
