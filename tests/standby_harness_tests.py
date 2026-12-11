#!/usr/bin/env python3
"""Local-only regressions for standby readiness ordering and one-shot reconnect."""
from contextlib import contextmanager
import socket
import struct
import threading
import unittest
from unittest.mock import patch

import standby_process_smoke as harness
from client_release import RELEASE, BUILD, hello_body
from server_smoke import HEADER, LOGIN_RESULT, PLAYER_MOVE, packet


class LeaseOracle:
    def __init__(self):
        self.expiry_queries = 0
        self.expired = False
        self.owner_queries = 0

    def scalar(self, sql):
        if "owner_node=" in sql:
            self.owner_queries += 1
            return "1"
        self.expiry_queries += 1
        self.expired = self.expiry_queries >= 2
        return "0" if self.expired else "1"


@contextmanager
def owned_player_server(ready, abort_at=None):
    """A protocol peer only; no MMO executables, database or external services."""
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    listener.settimeout(2)
    state = {"accepted": 0, "packets": [], "error": None}

    def read_exact(connection, size):
        result = bytearray()
        while len(result) < size:
            data = connection.recv(size - len(result))
            if not data:
                raise AssertionError("local player stream closed before its expected request")
            result.extend(data)
        return bytes(result)

    def request(connection, expected):
        opcode, size = HEADER.unpack(read_exact(connection, HEADER.size))
        if opcode != expected or size > 1024:
            raise AssertionError("unexpected local player request")
        body = read_exact(connection, size)
        state["packets"].append(opcode)
        return body

    def serve():
        try:
            with listener.accept()[0] as connection:
                state["accepted"] += 1
                if not ready.is_set():
                    raise AssertionError("player connection opened before the readiness sample")
                connection.settimeout(2)
                if request(connection, 44) != hello_body():
                    raise AssertionError("wrong release Hello")
                if abort_at == "hello":
                    return
                connection.sendall(packet(1048, struct.pack("<BII", 0, RELEASE, BUILD)))
                if len(request(connection, 1)) != 64:
                    raise AssertionError("wrong login payload")
                if abort_at == "login":
                    return
                connection.sendall(packet(1001, LOGIN_RESULT.pack(1, 42, b"OK")))
                if len(request(connection, 3)) != 33:
                    raise AssertionError("wrong character selection payload")
                if abort_at == "select":
                    return
                connection.sendall(packet(1003, struct.pack("<I", 42)) +
                                   packet(1007, PLAYER_MOVE.pack(42, 61, 50, 3)))
                if request(connection, 19) != b"\1":
                    raise AssertionError("wrong heartbeat payload")
                connection.sendall(packet(1027, b"\1"))
                if request(connection, 20):
                    raise AssertionError("logout was not empty")
        except BaseException as error:
            state["error"] = error
        finally:
            listener.close()

    port = listener.getsockname()[1]
    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        yield port, state
    finally:
        thread.join(3)
        listener.close()
        if thread.is_alive():
            raise AssertionError("owned local protocol thread did not finish")
        if state["error"] is not None:
            raise state["error"]


class ReconnectTests(unittest.TestCase):
    identity = {"account": "fixture_account", "password": "fixture_password", "character": "FixtureHero"}

    def test_lease_expiry_then_fresh_ready_then_exactly_one_admission(self):
        oracle = LeaseOracle()
        ready = threading.Event()
        samples = []

        def sample():
            self.assertTrue(oracle.expired, "readiness was sampled before character lease expiry")
            samples.append(True)
            if len(samples) == 2:
                ready.set()
            return ready.is_set()

        with owned_player_server(ready) as (port, state):
            harness.reconnect_after_takeover(oracle, self.identity, 7, 4, 400, port, 1, 1, sample)
        self.assertEqual(oracle.expiry_queries, 2)
        self.assertEqual(oracle.owner_queries, 1)
        self.assertEqual(len(samples), 2)
        self.assertEqual(state["accepted"], 1)
        self.assertEqual(state["packets"], [44, 1, 3, 19, 20])

    def test_readiness_failure_never_opens_a_gameplay_stream(self):
        oracle = LeaseOracle()
        with patch.object(harness, "peer", side_effect=AssertionError("unexpected player stream")) as opened:
            with self.assertRaises(harness.StandbyStageFailure) as failure:
                harness.reconnect_after_takeover(oracle, self.identity, 7, 4, 400, 1, 0.01, 1, lambda: False)
        self.assertEqual(failure.exception.phase, "gateway_ready_after_character_expiry")
        self.assertIsInstance(failure.exception.original, TimeoutError)
        opened.assert_not_called()

    def test_hello_transport_failure_is_not_retried(self):
        self.assert_not_retried("hello", "gateway_reconnect_open", [44])

    def test_login_transport_failure_is_not_retried(self):
        self.assert_not_retried("login", "gateway_reconnect_login", [44, 1])

    def test_selection_transport_failure_is_not_retried(self):
        self.assert_not_retried("select", "gateway_reconnect_select", [44, 1, 3])

    def assert_not_retried(self, abort_at, phase, expected_packets):
        oracle = LeaseOracle()
        ready = threading.Event()

        def sample():
            self.assertTrue(oracle.expired)
            ready.set()
            return True

        with owned_player_server(ready, abort_at) as (port, state):
            with self.assertRaises(harness.StandbyStageFailure) as failure:
                harness.reconnect_after_takeover(oracle, self.identity, 7, 4, 400, port, 1, 1, sample)
        self.assertEqual(failure.exception.phase, phase)
        self.assertIsInstance(failure.exception.original, EOFError)
        self.assertEqual(state["accepted"], 1)
        self.assertEqual(state["packets"], expected_packets)
        self.assertEqual(oracle.owner_queries, 0)

    def test_nested_phase_keeps_original_error_without_exposing_its_text(self):
        with self.assertRaises(harness.StandbyStageFailure) as failure:
            with harness.stage("outer"):
                with harness.stage("inner"):
                    raise ConnectionAbortedError("PRIVATE_TEST_MARKER")
        self.assertEqual(failure.exception.phase, "inner")
        self.assertIsInstance(failure.exception.original, ConnectionAbortedError)
        self.assertNotIn("PRIVATE_TEST_MARKER", str(failure.exception))


if __name__ == "__main__":
    unittest.main()
