"""Owned moving player for the adaptive Qt smoke's remote-snapshot input.

The server remains authoritative. This peer uses the real register/login/
character/Motion v1 wire and consumes replies throughout the test. One thread
owns all peer I/O during movement; setup and logout run only outside that phase.
"""

from contextlib import contextmanager
import math
import socket
import struct
import threading
import time

from persistence_smoke import credentials, create, login, logout
from server_smoke import ENTER, HEARTBEAT, PLAYER_ENTER, Peer, REGISTER, packet


MOTION_CAPABILITIES = 26
MOVE_INPUT = 27
MOTION_READY = 1030
SELF_ACK = 1031
READY = struct.Struct("<HHII")
INPUT = struct.Struct("<IffBH")
ACK = struct.Struct("<IIffB")


def _accept_ack(body, stats, sent, last_ack, low_x, high_x, origin=None):
    if len(body) != ACK.size:
        raise ValueError("invalid remote fixture acknowledgement")
    sequence, _tick, x, y, flags = ACK.unpack(body)
    if not sequence or sequence > sent or flags > 3 or not math.isfinite(x) or not math.isfinite(y):
        raise ValueError("invalid remote fixture acknowledgement")
    if sequence <= last_ack:
        return last_ack, low_x, high_x
    stats["ack_count"] += 1
    if flags & 2:
        stats["rejected_acks"] += 1
        raise ValueError("remote fixture movement was rejected")
    if flags & 1:
        stats["clamped_acks"] += 1
    low_x, high_x = min(low_x, x), max(high_x, x)
    stats["movement_range"] = high_x - low_x
    if origin is not None:
        stats["max_distance"] = max(stats["max_distance"], math.hypot(x - origin[0], y - origin[1]))
    return sequence, low_x, high_x


@contextmanager
def moving_remote(port, password):
    """Yield public movement statistics for one fresh loopback fixture player.

    The caller must supply an owned, isolated server/database. This adds one
    account and one character. A successful scope needs at least three real
    acknowledgements and 0.05 tile of observed movement, and formally logs out.
    """
    if type(port) is not int or not 0 < port < 65536:
        raise ValueError("invalid owned fixture port")
    stats = {"ack_count": 0, "moves_sent": 0, "movement_range": 0.0, "max_distance": 0.0,
             "rejected_acks": 0, "clamped_acks": 0, "tick_hz": 0}
    client = None
    selected = False
    worker = None
    stop = threading.Event()
    failure = []
    body_failed = False
    try:
        client = Peer("127.0.0.1", port, 3)
        success, _account, _message = credentials(client, REGISTER, "qt_remote_fixture", password)
        if success != 1:
            raise RuntimeError("remote fixture registration failed")
        login(client, "qt_remote_fixture", password)
        identifier = create(client, "QtRemote", 0)
        selected = True
        entered = client.wait(ENTER, lambda body: len(body) == PLAYER_ENTER.size and
                              struct.unpack_from("<I", body)[0] == identifier)
        values = PLAYER_ENTER.unpack(entered)
        origin_x, origin_y = values[4:6]
        if not math.isfinite(origin_x) or not math.isfinite(origin_y):
            raise RuntimeError("remote fixture spawn was invalid")
        client.send(packet(MOTION_CAPABILITIES, struct.pack("<H", 1)))
        ready = client.wait(MOTION_READY)
        if len(ready) != READY.size:
            raise RuntimeError("remote fixture motion negotiation failed")
        version, tick_hz, _tick, _server_time = READY.unpack(ready)
        if version != 1 or not 1 <= tick_hz <= 120:
            raise RuntimeError("remote fixture motion negotiation failed")
        stats["tick_hz"] = tick_hz

        def run():
            # A slow, bounded one-tile triangle stays well inside the server's
            # movement budget and within the owned smoke's shared AOI.
            sequence = 0
            acknowledged = 0
            low_x = high_x = origin_x
            next_move = time.monotonic()
            next_heartbeat = next_move + 2
            try:
                while not stop.is_set():
                    now = time.monotonic()
                    if now >= next_move:
                        sequence += 1
                        phase = sequence % 50
                        offset = (phase if phase <= 25 else 50 - phase) * 0.04
                        direction = 3 if phase and phase <= 25 else 2
                        client.send(packet(MOVE_INPUT, INPUT.pack(sequence, origin_x + offset,
                            origin_y, direction, int(now * 1000) & 0xffff)))
                        stats["moves_sent"] = sequence
                        # Avoid a burst if the load generator itself was late.
                        next_move = max(next_move + 1 / 30, now + 1 / 30)
                    if now >= next_heartbeat:
                        client.send(packet(HEARTBEAT, b"\1"))
                        next_heartbeat = now + 2
                    try:
                        opcode, body = client.receive(min(next_move, next_heartbeat))
                    except (TimeoutError, socket.timeout):
                        continue
                    if opcode == SELF_ACK:
                        acknowledged, low_x, high_x = _accept_ack(
                            body, stats, sequence, acknowledged, low_x, high_x, (origin_x, origin_y))
            except Exception:
                # Do not publish exception strings, account secrets or payloads.
                failure.append("remote fixture worker failed")
                stop.set()

        worker = threading.Thread(target=run, name="owned-qt-remote", daemon=True)
        worker.start()
        try:
            yield stats
        except BaseException:
            body_failed = True
            raise
        finally:
            stop.set()
            worker.join(timeout=4)
            if worker.is_alive():
                # Only an already-failed bounded worker gets an abortive close.
                try:
                    client.socket.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                worker.join(timeout=1)
                failure.append("remote fixture worker did not stop")
            if not worker.is_alive() and not failure:
                try:
                    logout(client)
                    selected = False
                except Exception:
                    failure.append("remote fixture logout failed")
            if not body_failed:
                if failure:
                    raise RuntimeError(failure[0])
                if stats["ack_count"] < 3 or stats["max_distance"] <= 0.05:
                    raise RuntimeError("remote fixture did not demonstrate authoritative movement")
    except (RuntimeError, ValueError):
        raise
    except Exception:
        raise RuntimeError("remote fixture setup or cleanup failed") from None
    finally:
        stop.set()
        if client is not None:
            # Setup failures and failed workers release their owned connection.
            if selected and worker is None:
                try:
                    logout(client)
                except Exception:
                    pass
            client.close()
