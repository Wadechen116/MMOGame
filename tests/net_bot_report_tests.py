#!/usr/bin/env python3
"""Regression checks for misleading or malformed benchmark reports."""
import copy
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "summarize_net_bot_load.py"
SPEC = importlib.util.spec_from_file_location("net_bot_report", SCRIPT)
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)


def fixture():
    dist = {"n": 20, "p50": 1000, "p95": 2000, "p99": 3000, "max": 4000}
    return {"tool": "net_bot_load", "scenarios": [{
        "mode": "crowd", "bots": 50, "ready": 50, "ok": True, "error": "",
        "server_died": False, "setup_failures": 0, "disconnects": 0, "measured_s": 15,
        "snapshot_interval": 1,
        "impair": {"label": "none", "rtt_ms": 0, "jitter_ms": 0, "loss_pct": 0},
        "input_to_ack_us": dict(dist), "snapshot_interarrival_us": dict(dist),
        "bot_send_lateness_us": dict(dist)}]}


class ReportTests(unittest.TestCase):
    def test_valid_and_no_mutation(self):
        report = fixture()
        before = copy.deepcopy(report)
        text, errors = REPORT.summarize_report(report, 1)
        self.assertEqual(errors, [])
        self.assertIn("**VALID**", text)
        self.assertIn("2.000 | 3.000", text)
        self.assertIn("no performance SLA", text)
        self.assertEqual(report, before)

    def test_incomplete_setup_even_when_ok(self):
        report = fixture()
        report["scenarios"][0]["ready"] = 49
        text, errors = REPORT.summarize_report(report)
        self.assertTrue(errors)
        self.assertIn("**INVALID**", text)
        self.assertNotIn("| Mode |", text)

    def test_bad_flags_and_counts(self):
        for key, value in [("ok", 1), ("server_died", 0), ("setup_failures", False),
                           ("disconnects", 1), ("bots", True), ("ready", "50"),
                           ("error", "server exited")]:
            with self.subTest(key=key):
                report = fixture()
                report["scenarios"][0][key] = value
                self.assertTrue(REPORT.validate_report(report))

    def test_missing_required_fields(self):
        for key in fixture()["scenarios"][0]:
            with self.subTest(key=key):
                report = fixture()
                del report["scenarios"][0][key]
                self.assertTrue(REPORT.validate_report(report))

    def test_empty_samples(self):
        for key in ("input_to_ack_us", "snapshot_interarrival_us", "bot_send_lateness_us"):
            report = fixture()
            report["scenarios"][0][key] = {"n": 0, "p50": -1, "p95": -1, "p99": -1, "max": -1}
            self.assertTrue(REPORT.validate_report(report))

    def test_bad_quantiles(self):
        for value in [float("nan"), True, "3", -1, 9000, 10**400]:
            report = fixture()
            report["scenarios"][0]["input_to_ack_us"]["p95"] = value
            self.assertTrue(REPORT.validate_report(report))

    def test_nonfinite_anywhere(self):
        for value in [float("inf"), float("nan"), float("-inf")]:
            report = fixture()
            report["extra"] = {"nested": [value]}
            self.assertTrue(REPORT.validate_report(report))

    def test_bad_duration(self):
        for value in [0, -1, True, "15", float("inf"), 10**400]:
            report = fixture()
            report["scenarios"][0]["measured_s"] = value
            self.assertTrue(REPORT.validate_report(report))

    def test_bad_impairment(self):
        for key, value in [("rtt_ms", -1), ("jitter_ms", False), ("loss_pct", 101), ("label", "")]:
            report = fixture()
            report["scenarios"][0]["impair"][key] = value
            self.assertTrue(REPORT.validate_report(report))

    def test_empty_or_bad_roots(self):
        for report in [None, [], {}, {"tool": "other", "scenarios": []},
                       {"tool": "net_bot_load", "scenarios": [None]}]:
            self.assertTrue(REPORT.validate_report(report))

    def test_expected_matrix_size(self):
        self.assertTrue(REPORT.validate_report(fixture(), 12))

    def test_duplicate_scenarios_cannot_fill_expected_matrix(self):
        report = fixture()
        report["scenarios"] *= 12
        errors = REPORT.validate_report(report, 12)
        self.assertEqual(len(errors), 11)
        self.assertTrue(all("duplicate scenario identity" in error for error in errors))

    def test_same_label_does_not_hide_different_profiles(self):
        report = fixture()
        second = copy.deepcopy(report["scenarios"][0])
        second["impair"]["rtt_ms"] = 100
        report["scenarios"].append(second)
        self.assertEqual(REPORT.validate_report(report, 2), [])

    def test_huge_impairment_integer_is_rejected_without_exception(self):
        report = fixture()
        report["scenarios"][0]["impair"]["rtt_ms"] = 10**400
        self.assertTrue(REPORT.validate_report(report))

    def test_cli_exit_status_and_output(self):
        with tempfile.TemporaryDirectory() as directory:
            source, out = Path(directory) / "input.json", Path(directory) / "out.md"
            source.write_text(json.dumps(fixture()))
            command = [sys.executable, str(SCRIPT), str(source), "--out", str(out)]
            good = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(good.returncode, 0, good.stderr)
            self.assertIn("**VALID**", out.read_text())
            bad = subprocess.run(command + ["--expect-scenarios", "12"], capture_output=True, text=True)
            self.assertEqual(bad.returncode, 1, bad.stderr)
            self.assertIn("**INVALID**", out.read_text())

    def test_cli_rejects_duplicate_keys_and_truncated_json(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "input.json"
            for text in ['{"tool":"net_bot_load","tool":"other"}', '{"tool":']:
                source.write_text(text)
                result = subprocess.run([sys.executable, str(SCRIPT), str(source)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 2)
                self.assertIn("Invalid report", result.stderr)

    def test_model_limitations_are_explicit(self):
        text, _ = REPORT.summarize_report(fixture())
        for term in ["not packet-level netem", "not Qt UI acceptance", "render-clock crossing proxy",
                     "multipart", "PlayerLeave"]:
            self.assertIn(term, text)


if __name__ == "__main__":
    unittest.main()
