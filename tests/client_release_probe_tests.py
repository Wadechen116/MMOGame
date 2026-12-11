"""Real loopback checks for test-probe admission; no game DB is needed."""
import socket
import asyncio
import struct
import threading
import unittest

from client_release import BUILD, RELEASE, async_hello, check_result, hello_body
from server_smoke import HEADER, Peer, packet


def exact(sock, count):
    value = bytearray()
    while len(value) < count:
        part = sock.recv(count - len(value))
        if not part:
            raise EOFError("truncated frame")
        value.extend(part)
    return bytes(value)


class ProbeTests(unittest.TestCase):
    def exercise(self, result_type, result, accepted=False, fragmented=False):
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(3)
        observed, failures = [], []

        def serve():
            try:
                with listener.accept()[0] as conn:
                    conn.settimeout(3)
                    opcode, size = HEADER.unpack(exact(conn, HEADER.size))
                    observed.append((opcode, exact(conn, size)))
                    wire = packet(result_type, result)
                    if fragmented:
                        for byte in wire:
                            conn.sendall(bytes((byte,)))
                    else:
                        conn.sendall(wire)
                    if accepted:
                        opcode, size = HEADER.unpack(exact(conn, HEADER.size))
                        observed.append((opcode, exact(conn, size)))
                    else:
                        # Refusal must close without sending any credentials.
                        observed.append(conn.recv(1))
            except BaseException as exc:
                failures.append(exc)

        thread = threading.Thread(target=serve)
        thread.start()
        try:
            if accepted:
                client = Peer("127.0.0.1", listener.getsockname()[1], 2)
                try:
                    client.send(packet(1, b"x" * 64))
                finally:
                    client.close()
            else:
                with self.assertRaises((AssertionError, EOFError)):
                    Peer("127.0.0.1", listener.getsockname()[1], 2)
        finally:
            thread.join(4)
            listener.close()
        self.assertFalse(thread.is_alive())
        self.assertEqual(failures, [])
        self.assertEqual(observed[0], (44, hello_body()))
        self.assertEqual(observed[1], (1, b"x" * 64) if accepted else b"")

    def test_accept_fragmented(self):
        self.exercise(1048, struct.pack("<BII", 0, RELEASE, BUILD), True, True)

    def test_refusals(self):
        for code, release, build in [(1, RELEASE, BUILD + 1), (2, RELEASE, BUILD),
                                     (0, RELEASE + 1, BUILD), (0, RELEASE, BUILD + 1),
                                     (0, 0, BUILD), (3, RELEASE, BUILD)]:
            with self.subTest(code=code, release=release, build=build):
                self.exercise(1048, struct.pack("<BII", code, release, build))

    def test_early_game_packet(self):
        self.exercise(1001, b"x" * 69)

    def test_wrong_length(self):
        for size in (0, 8, 10):
            with self.subTest(size=size):
                self.exercise(1048, b"x" * size)

    def test_exact_codec(self):
        self.assertEqual(len(hello_body()), 12)
        check_result(struct.pack("<BII", 0, RELEASE, BUILD))


class AsyncProbeTests(unittest.IsolatedAsyncioTestCase):
    async def exchange(self, response, accepted):
        observations = []
        finished = asyncio.get_running_loop().create_future()

        async def serve(reader, writer):
            try:
                opcode, size = HEADER.unpack(await reader.readexactly(HEADER.size))
                observations.append((opcode, await reader.readexactly(size)))
                writer.write(packet(1048, response))
                await writer.drain()
                observations.append(await reader.read())
                finished.set_result(None)
            except BaseException as exc:
                finished.set_exception(exc)
            finally:
                writer.close()
                await writer.wait_closed()

        server = await asyncio.start_server(serve, "127.0.0.1", 0)
        async with server:
            reader, writer = await asyncio.open_connection("127.0.0.1", server.sockets[0].getsockname()[1])
            try:
                if accepted:
                    await async_hello(reader, writer, 1)
                else:
                    with self.assertRaises(AssertionError):
                        await async_hello(reader, writer, 1)
            finally:
                writer.close()
                await writer.wait_closed()
            await asyncio.wait_for(finished, 2)
        self.assertEqual(observations, [(44, hello_body()), b""])

    async def test_async_exact(self):
        await self.exchange(struct.pack("<BII", 0, RELEASE, BUILD), True)

    async def test_async_build_refusal(self):
        await self.exchange(struct.pack("<BII", 0, RELEASE, BUILD + 1), False)

    async def test_async_wrong_length(self):
        await self.exchange(b"x" * 10, False)


if __name__ == "__main__":
    unittest.main()
