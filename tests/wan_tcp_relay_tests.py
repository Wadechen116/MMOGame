"""Real loopback checks for the byte-stream delay relay (no MMOGame processes)."""

import asyncio
import contextlib
import json
import os
from pathlib import Path
import signal
import sys
import unittest

from wan_tcp_relay import DelayRelay


class RelayTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tasks = set()
        self.writers = []
        self.servers = []
        self.relays = []

    async def asyncTearDown(self):
        for writer in self.writers:
            writer.close()
        for relay in self.relays:
            await asyncio.wait_for(relay.close(), 3)
        for server in self.servers:
            server.close()
        tasks = list(self.tasks)
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        for server in self.servers:
            await server.wait_closed()
        for writer in self.writers:
            with contextlib.suppress(OSError, asyncio.TimeoutError):
                await asyncio.wait_for(writer.wait_closed(), 1)

    async def upstream(self, handler):
        async def tracked(reader, writer):
            task = asyncio.current_task()
            self.tasks.add(task)
            try:
                await handler(reader, writer)
            finally:
                writer.close()
                with contextlib.suppress(OSError):
                    await writer.wait_closed()
                self.tasks.discard(task)

        server = await asyncio.start_server(tracked, '127.0.0.1', 0)
        self.servers.append(server)
        return server.sockets[0].getsockname()[1]

    async def connect(self, upstream_port, **kwargs):
        relay = DelayRelay('127.0.0.1', upstream_port, **kwargs)
        self.relays.append(relay)
        port = await relay.start()
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
        self.writers.append(writer)
        return relay, reader, writer

    async def test_full_duplex_bytes_and_half_close(self):
        self.assertTrue(asyncio.get_running_loop().get_debug())
        payload = bytes(range(256)) * 4096
        greeting = b'upstream-first\x00\xff'

        async def handler(reader, writer):
            writer.write(greeting)
            await writer.drain()
            received = await reader.read()
            writer.write(received[::-1])
            await writer.drain()
            writer.write_eof()

        port = await self.upstream(handler)
        relay, reader, writer = await self.connect(
            port, buffer_bytes=16384, chunk_bytes=4096)
        self.assertEqual(await asyncio.wait_for(reader.readexactly(len(greeting)), 2), greeting)

        async def transfer():
            writer.write(payload)
            await writer.drain()
            writer.write_eof()
            response = await reader.read()
            await relay.close()
            return response

        # Integrity budget, not a relay latency SLA: 1 MiB in each direction
        # passes through at least 512 4-KiB chunks and four queued chunks per
        # direction. Asyncio debug captures source/traceback context on those
        # scheduling paths; drvfs plus concurrent builds can exceed five seconds.
        # One 15-second budget includes drain, half-close, EOF read and cleanup;
        # the CTest suite's 30-second limit remains the outer bound.
        self.assertEqual(await asyncio.wait_for(transfer(), 15), payload[::-1])
        self.assertFalse(relay.connections)
        self.assertEqual(relay.errors, 0)

    async def test_each_direction_delay_and_jitter_preserve_order(self):
        loop = asyncio.get_running_loop()
        received_at = loop.create_future()

        async def handler(reader, writer):
            data = await reader.readexactly(16)
            received_at.set_result(loop.time())
            writer.write(data)
            await writer.drain()

        port = await self.upstream(handler)
        relay, reader, writer = await self.connect(
            port, up_delay_ms=90, down_delay_ms=110, jitter_ms=10,
            chunk_bytes=4, buffer_bytes=16)
        start = loop.time()
        writer.write(b'0123456789abcdef')
        await writer.drain()
        self.assertEqual(await asyncio.wait_for(reader.readexactly(16), 3), b'0123456789abcdef')
        end = loop.time()
        # Lower bounds allow timer resolution variance; no fragile upper latency SLA.
        self.assertGreaterEqual(received_at.result() - start, 0.070)
        self.assertGreaterEqual(end - received_at.result(), 0.090)
        self.assertEqual(relay.errors, 0)

    async def test_close_cancels_stalled_connections_and_refuses_new_ones(self):
        accepted = asyncio.Event()

        async def handler(reader, writer):
            accepted.set()
            await asyncio.Event().wait()

        port = await self.upstream(handler)
        relay, reader, writer = await self.connect(port, up_delay_ms=60000)
        listen_port = relay.server.sockets[0].getsockname()[1]
        await asyncio.wait_for(accepted.wait(), 2)
        writer.write(b'pending')
        await writer.drain()
        await asyncio.wait_for(relay.close(), 2)
        await relay.close()  # Idempotent cleanup.
        self.assertFalse(relay.connections)
        self.assertEqual(await asyncio.wait_for(reader.read(), 2), b'')
        with self.assertRaises(OSError):
            await asyncio.open_connection('127.0.0.1', listen_port)

    async def test_connection_limit_rejects_excess(self):
        accepted = asyncio.Event()

        async def handler(reader, writer):
            accepted.set()
            await reader.read()

        port = await self.upstream(handler)
        relay, _, _ = await self.connect(port, max_connections=1)
        await asyncio.wait_for(accepted.wait(), 2)
        listen_port = relay.server.sockets[0].getsockname()[1]
        reader, writer = await asyncio.open_connection('127.0.0.1', listen_port)
        self.writers.append(writer)
        self.assertEqual(await asyncio.wait_for(reader.read(), 2), b'')
        self.assertEqual(len(relay.connections), 1)

    async def test_listener_cannot_be_started_twice_or_after_close(self):
        relay = DelayRelay("127.0.0.1", 12345)
        self.relays.append(relay)
        await relay.start()
        with self.assertRaises(RuntimeError):
            await relay.start()
        await relay.close()
        with self.assertRaises(RuntimeError):
            await relay.start()

    async def test_upstream_failure_closes_client(self):
        server = await asyncio.start_server(lambda r, w: w.close(), '127.0.0.1', 0)
        port = server.sockets[0].getsockname()[1]
        server.close()
        await server.wait_closed()
        relay, reader, _ = await self.connect(port)
        # Windows may retry a refused SYN. The relay itself caps connect at five
        # seconds; allow that declared budget plus one second of scheduler margin.
        self.assertEqual(await asyncio.wait_for(
            reader.read(), relay.CONNECT_TIMEOUT_SECONDS + 1), b'')
        await relay.close()
        self.assertEqual(relay.errors, 1)

    @unittest.skipIf(os.name == 'nt', 'POSIX SIGTERM lifecycle; Windows Ctrl-C is manual')
    async def test_cli_ready_and_signal_shutdown(self):
        probe = b'relay-owned-connection'

        async def handler(reader, writer):
            self.assertEqual(await reader.readexactly(len(probe)), probe)
            writer.write(probe)
            await writer.drain()
            await reader.read()

        upstream_port = await self.upstream(handler)
        proc = await asyncio.create_subprocess_exec(
            sys.executable, str(Path(__file__).with_name('wan_tcp_relay.py')),
            '--upstream-port', str(upstream_port), stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE)
        try:
            ready = json.loads(await asyncio.wait_for(proc.stdout.readline(), 3))
            self.assertEqual(ready['event'], 'ready')
            self.assertEqual(ready['host'], '127.0.0.1')
            self.assertGreater(ready['port'], 0)
            reader, writer = await asyncio.open_connection('127.0.0.1', ready['port'])
            self.writers.append(writer)
            # TCP connect can finish while still queued in the child's listener.
            # Prove the child owns and relays this socket before testing shutdown.
            writer.write(probe)
            await writer.drain()
            self.assertEqual(await asyncio.wait_for(reader.readexactly(len(probe)), 2), probe)
            proc.send_signal(signal.SIGTERM)
            stdout, stderr = await asyncio.wait_for(proc.communicate(), 3)
            self.assertEqual(proc.returncode, 0, stderr.decode())
            self.assertEqual(json.loads(stdout)['event'], 'stopped')
            self.assertEqual(await asyncio.wait_for(reader.read(), 2), b'')
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.wait()


class ValidationTests(unittest.TestCase):
    def test_refuses_public_listener_and_invalid_limits(self):
        for kwargs in [
            {'listen_host': '0.0.0.0'}, {'listen_host': '192.0.2.1'},
            {'listen_port': -1}, {'up_delay_ms': float('nan')},
            {'down_delay_ms': float('inf')}, {'jitter_ms': -1},
            {'buffer_bytes': 0}, {'chunk_bytes': 0},
            {'buffer_bytes': 1, 'chunk_bytes': 2}, {'max_connections': 0},
        ]:
            with self.subTest(kwargs=kwargs), self.assertRaises(ValueError):
                DelayRelay('127.0.0.1', 12345, **kwargs)
        for port in (0, -1, 65536):
            with self.subTest(port=port), self.assertRaises(ValueError):
                DelayRelay('127.0.0.1', port)


if __name__ == '__main__':
    unittest.main()
