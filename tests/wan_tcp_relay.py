"""Loopback TCP byte-stream delay relay for MMOGame process tests.

This is not packet-level netem: it delays read chunks, preserves byte order,
and models neither packet loss nor TCP retransmission. TLS bytes pass through
unchanged. Queues, read buffers and write buffers are bounded per connection;
backpressure can affect timing when a peer stops reading. Kernel TCP buffers
are outside the configured application queue budget. Delay is sampled per read
chunk, so timing depends on stream chunking rather than game-frame boundaries.

Example: python tests/wan_tcp_relay.py --upstream-port 9000 --up-delay-ms 50
         --down-delay-ms 50 --jitter-ms 10
The ready JSON line contains the dynamically assigned loopback listener port.
"""

import argparse
import asyncio
import ipaddress
import json
import math
import random
import signal


class DelayRelay:
    CONNECT_TIMEOUT_SECONDS = 5

    def __init__(self, upstream_host, upstream_port, *, listen_host="127.0.0.1",
                 listen_port=0, up_delay_ms=0, down_delay_ms=0, jitter_ms=0,
                 buffer_bytes=65536, chunk_bytes=4096, max_connections=64,
                 seed=1):
        if not ipaddress.ip_address(listen_host).is_loopback:
            raise ValueError("listen_host must be a loopback IP address")
        if not 1 <= upstream_port <= 65535 or not 0 <= listen_port <= 65535:
            raise ValueError("invalid port")
        if any(not math.isfinite(v) or v < 0 for v in
               (up_delay_ms, down_delay_ms, jitter_ms)):
            raise ValueError("delays must be finite and nonnegative")
        if not 1 <= chunk_bytes <= buffer_bytes or max_connections < 1:
            raise ValueError("invalid buffer or connection bound")
        self.upstream = (upstream_host, upstream_port)
        self.listen = (listen_host, listen_port)
        self.delays = (up_delay_ms / 1000, down_delay_ms / 1000)
        self.jitter = jitter_ms / 1000
        self.chunk_bytes = chunk_bytes
        self.queue_chunks = buffer_bytes // chunk_bytes
        self.max_connections = max_connections
        self.random = random.Random(seed)
        self.server = None
        self.connections = set()
        self.closing = False
        self.errors = 0

    async def start(self):
        if self.server is not None or self.closing:
            raise RuntimeError("relay cannot be started twice or after close")
        self.server = await asyncio.start_server(
            self._accept, *self.listen, limit=self.chunk_bytes)
        return self.server.sockets[0].getsockname()[1]

    def _accept(self, reader, writer):
        if self.closing or len(self.connections) >= self.max_connections:
            writer.close()
            return
        task = asyncio.create_task(self._connection(reader, writer))
        self.connections.add(task)
        task.add_done_callback(self.connections.discard)

    async def _pipe(self, reader, writer, delay):
        queue = asyncio.Queue(self.queue_chunks)
        writer.transport.set_write_buffer_limits(
            high=self.chunk_bytes, low=self.chunk_bytes // 2)

        async def receive():
            previous_due = 0.0
            while True:
                data = await reader.read(self.chunk_bytes)
                if not data:
                    await queue.put(None)
                    return
                due = max(previous_due, asyncio.get_running_loop().time() +
                          max(0.0, delay + self.random.uniform(-self.jitter, self.jitter)))
                previous_due = due
                await queue.put((due, data))

        async def send():
            while True:
                item = await queue.get()
                if item is None:
                    if writer.can_write_eof():
                        writer.write_eof()
                        await writer.drain()
                    return
                due, data = item
                await asyncio.sleep(max(0.0, due - asyncio.get_running_loop().time()))
                writer.write(data)
                await writer.drain()

        tasks = [asyncio.create_task(receive()), asyncio.create_task(send())]
        try:
            await asyncio.gather(*tasks)
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    async def _connection(self, reader, writer):
        upstream_writer = None
        pipes = []
        try:
            upstream_reader, upstream_writer = await asyncio.wait_for(
                asyncio.open_connection(*self.upstream, limit=self.chunk_bytes),
                self.CONNECT_TIMEOUT_SECONDS)
            pipes = [asyncio.create_task(self._pipe(reader, upstream_writer, self.delays[0])),
                     asyncio.create_task(self._pipe(upstream_reader, writer, self.delays[1]))]
            await asyncio.gather(*pipes)
        except (OSError, asyncio.TimeoutError):
            self.errors += 1
        finally:
            for task in pipes:
                task.cancel()
            await asyncio.gather(*pipes, return_exceptions=True)
            writers = [writer] + ([upstream_writer] if upstream_writer else [])
            for item in writers:
                item.close()
            # A stalled peer must not prevent relay shutdown.
            for item in writers:
                try:
                    await asyncio.wait_for(item.wait_closed(), 1)
                except (OSError, asyncio.TimeoutError):
                    item.transport.abort()

    async def close(self):
        self.closing = True
        if self.server:
            self.server.close()
        tasks = list(self.connections)
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        if self.server:
            # Python 3.13+ waits for accepted transports too: cancel/close them first.
            await self.server.wait_closed()


async def run(args):
    relay = DelayRelay(args.upstream_host, args.upstream_port,
                       listen_host=args.listen_host, listen_port=args.listen_port,
                       up_delay_ms=args.up_delay_ms, down_delay_ms=args.down_delay_ms,
                       jitter_ms=args.jitter_ms, buffer_bytes=args.buffer_bytes,
                       chunk_bytes=args.chunk_bytes, max_connections=args.max_connections,
                       seed=args.seed)
    port = await relay.start()
    print(json.dumps({"event": "ready", "host": args.listen_host, "port": port,
                      "model": "ordered TCP read-chunk delay; no packet loss"}), flush=True)
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, stop.set)
        except NotImplementedError:  # Windows asyncio supports Ctrl-C via asyncio.run.
            pass
    try:
        await stop.wait()
    finally:
        await relay.close()
        print(json.dumps({"event": "stopped", "connection_errors": relay.errors}), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--upstream-host", default="127.0.0.1")
    parser.add_argument("--upstream-port", type=int, required=True)
    parser.add_argument("--listen-host", default="127.0.0.1")
    parser.add_argument("--listen-port", type=int, default=0)
    parser.add_argument("--up-delay-ms", type=float, default=0)
    parser.add_argument("--down-delay-ms", type=float, default=0)
    parser.add_argument("--jitter-ms", type=float, default=0)
    parser.add_argument("--buffer-bytes", type=int, default=65536)
    parser.add_argument("--chunk-bytes", type=int, default=4096)
    parser.add_argument("--max-connections", type=int, default=64)
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()
    try:
        asyncio.run(run(args))
    except ValueError as error:
        parser.error(str(error))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
