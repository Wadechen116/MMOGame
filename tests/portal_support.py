"""Bounded TLS Gateway peers; never log credentials or handoff tokens."""
import contextlib
import secrets
import socket
import ssl
import struct
import time

from server_smoke import Peer, check, packet

SELECTION = struct.Struct('<4sHHQIQI')
ROUTE_RESULT = struct.Struct('<4sHHI')
TRANSFER = struct.Struct('<H16sQIQ32sI')
RESULT = struct.Struct('<H16s16sII')
HINT = struct.Struct('<QIQ')


def exact(stream, size, deadline):
    output = bytearray()
    while len(output) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('Gateway selection deadline')
        stream.settimeout(remaining)
        chunk = stream.recv(size - len(output))
        if not chunk:
            raise EOFError('Gateway selection closed')
        output.extend(chunk)
    return bytes(output)


class GatewayPeer(Peer):
    """Explicit socket initialization, without replacing any global Peer factory."""
    def __init__(self, port, ca, destination, timeout, *, release_handshake=True):
        self.timeout = timeout
        self.buffer = bytearray()
        self.created, self.hints = [], []
        context = ssl.create_default_context(cafile=str(ca))
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError('Gateway route unavailable')
            raw = socket.create_connection(('127.0.0.1', port), timeout=remaining)
            try:
                self.socket = context.wrap_socket(raw, server_hostname='node3.mmo.internal')
                self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                world, map_id, region = destination
                self.socket.sendall(SELECTION.pack(b'MMRG', 1, 0, world, map_id, region, 0))
                magic, version, status, delay = ROUTE_RESULT.unpack(exact(self.socket, 12, deadline))
                check(magic == b'MMRR' and version == 1, 'invalid Gateway route result')
                if status == 0:
                    check(delay == 0, 'successful route carried retry delay')
                    if release_handshake:
                        self.release_hello()
                    return
                check(status in (1, 2, 4) and delay <= 60000, 'Gateway refused fixture destination')
                if status in (1, 4):
                    check(delay > 0, 'Gateway retry omitted backoff')
            except BaseException:
                raw.close()
                if hasattr(self, 'socket'):
                    self.socket.close()
                raise
            self.socket.close()
            time.sleep(min(max(delay / 1000, .05), max(0, deadline - time.monotonic())))

    def receive(self, deadline):
        opcode, body = super().receive(deadline)
        if opcode == 1003:
            check(len(body) == 4, 'invalid CharacterCreated')
            self.created.append(struct.unpack('<I', body)[0])
        if opcode == 1037:
            check(len(body) == HINT.size, 'invalid WrongMapHint')
            self.hints.append(HINT.unpack(body))
        return opcode, body


@contextlib.contextmanager
def gateway_peer(port, ca, destination, timeout, *, release_handshake=True):
    client = GatewayPeer(port, ca, destination, timeout, release_handshake=release_handshake)
    try:
        yield client
    finally:
        client.close()


def capabilities(client):
    client.send(packet(32, struct.pack('<H', 1)))


def barrier_until(client, deadline, forbidden=()):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise TimeoutError('owned heartbeat deadline')
    client.socket.settimeout(remaining)
    client.socket.sendall(packet(19, b'\1'))
    while True:
        opcode, body = client.receive(deadline)
        check(opcode not in forbidden, 'heartbeat barrier observed a duplicate world entry')
        if opcode == 1027:
            check(body == b'\1', 'invalid heartbeat barrier')
            return


def transfer_result(client, attempt, deadline=None):
    if deadline is None:
        deadline = time.monotonic() + client.timeout
    while True:
        opcode, body = client.receive(deadline)
        if opcode == 1038:
            break
    check(len(body) == RESULT.size, 'invalid TransferResult size')
    result = RESULT.unpack(body)
    check(result[2] == attempt and result[0] <= 6, 'TransferResult correlation mismatch')
    status, transfer_id, _, session_id, delay = result
    if status <= 1:
        check(any(transfer_id) and session_id > 0 and delay == 0, 'invalid successful transfer receipt')
    elif status == 2:
        check(session_id == 0 and 0 < delay <= 60000, 'invalid retry transfer receipt')
    else:
        check(session_id == 0 and delay == 0, 'invalid refused transfer receipt')
    return result


def claim(client, ticket, attempt, timeout):
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('transfer claim retry deadline')
        client.socket.settimeout(remaining)
        client.socket.sendall(packet(31, ticket + attempt))
        result = transfer_result(client, attempt, deadline)
        if result[0] != 2:
            return result
        check(result[3] == 0 and 0 < result[4] <= 60000, 'invalid claim retry')
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('transfer claim retry deadline')
        time.sleep(min(result[4] / 1000, remaining))


def identity(prefix):
    suffix = secrets.token_hex(3)
    return {'account': prefix.lower() + suffix, 'character': prefix + suffix,
            'password': secrets.token_hex(12)}
