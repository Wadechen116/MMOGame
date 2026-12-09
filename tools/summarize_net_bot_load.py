#!/usr/bin/env python3
"""Validate a net_bot_load JSON report and print a scoped Markdown summary.

No performance SLA is implied by a valid measurement. Only stdlib is required.
"""
import argparse
import json
import math
from pathlib import Path
import sys


def _integer(value):
    return type(value) is int


def _number(value):
    if type(value) not in (int, float):
        return False
    try:
        return math.isfinite(value)
    except OverflowError:
        return False


def validate_report(report, expected_scenarios=None):
    """Return all observed validity errors; do not mutate the report."""
    errors = []

    def finite_tree(value, path):
        if type(value) is float and not math.isfinite(value):
            errors.append(f"{path}: non-finite number")
        elif isinstance(value, dict):
            for key, child in value.items():
                finite_tree(child, f"{path}.{key}")
        elif isinstance(value, list):
            for index, child in enumerate(value):
                finite_tree(child, f"{path}[{index}]")

    finite_tree(report, "report")
    if not isinstance(report, dict):
        return errors + ["report: expected object"]
    if report.get("tool") != "net_bot_load":
        errors.append("tool: expected net_bot_load")
    scenarios = report.get("scenarios")
    if not isinstance(scenarios, list) or not scenarios:
        return errors + ["scenarios: expected non-empty array"]
    if expected_scenarios is not None and len(scenarios) != expected_scenarios:
        errors.append(f"scenarios: expected {expected_scenarios}, got {len(scenarios)}")

    def distribution(row, key, path):
        value = row.get(key)
        if not isinstance(value, dict):
            errors.append(f"{path}.{key}: expected distribution object")
            return
        count = value.get("n")
        if not _integer(count) or count <= 0:
            errors.append(f"{path}.{key}.n: expected positive integer sample count")
        quantiles = [value.get(k) for k in ("p50", "p95", "p99", "max")]
        if not all(_integer(v) and 0 <= v <= (1 << 63) - 1 for v in quantiles):
            errors.append(f"{path}.{key}: quantiles must be non-negative int64 values")
        elif quantiles != sorted(quantiles):
            errors.append(f"{path}.{key}: quantiles must satisfy p50 <= p95 <= p99 <= max")

    identities = set()
    for index, row in enumerate(scenarios):
        path = f"scenarios[{index}]"
        if not isinstance(row, dict):
            errors.append(f"{path}: expected object")
            continue
        if row.get("mode") not in ("spread", "crowd"):
            errors.append(f"{path}.mode: expected spread or crowd")
        bots, ready = row.get("bots"), row.get("ready")
        if not _integer(bots) or bots <= 0:
            errors.append(f"{path}.bots: expected positive integer")
        if not _integer(ready) or ready != bots:
            errors.append(f"{path}.ready: must equal bots")
        if row.get("ok") is not True:
            errors.append(f"{path}.ok: expected true")
        if row.get("server_died") is not False:
            errors.append(f"{path}.server_died: expected false")
        if row.get("error") != "":
            errors.append(f"{path}.error: expected empty string")
        for key in ("setup_failures", "disconnects"):
            if not _integer(row.get(key)) or row[key] != 0:
                errors.append(f"{path}.{key}: expected zero integer")
        duration = row.get("measured_s")
        if not _number(duration) or duration <= 0:
            errors.append(f"{path}.measured_s: expected positive finite number")
        interval = row.get("snapshot_interval")
        if not _integer(interval) or interval <= 0:
            errors.append(f"{path}.snapshot_interval: expected positive integer")
        impairment = row.get("impair")
        if not isinstance(impairment, dict):
            errors.append(f"{path}.impair: expected object")
        else:
            label = impairment.get("label")
            if not isinstance(label, str) or not label:
                errors.append(f"{path}.impair.label: expected non-empty string")
            for key in ("rtt_ms", "jitter_ms", "loss_pct"):
                value = impairment.get(key)
                if not _number(value) or value < 0 or (key == "loss_pct" and value > 100):
                    errors.append(f"{path}.impair.{key}: expected finite non-negative number" +
                                  (" <= 100" if key == "loss_pct" else ""))
            values = [impairment.get(key) for key in ("rtt_ms", "jitter_ms", "loss_pct")]
            if (row.get("mode") in ("spread", "crowd") and _integer(bots) and bots > 0
                    and _integer(interval) and interval > 0 and all(_number(v) for v in values)):
                identity = (row["mode"], bots, interval, *values)
                if identity in identities:
                    errors.append(f"{path}: duplicate scenario identity (mode, bots, interval, rtt, jitter, loss)")
                identities.add(identity)
        for key in ("input_to_ack_us", "snapshot_interarrival_us", "bot_send_lateness_us"):
            distribution(row, key, path)
    return errors


def _cell(value):
    return str(value).replace("|", "\\|").replace("\r", " ").replace("\n", " ")


def summarize_report(report, expected_scenarios=None):
    """Return (Markdown, errors). Invalid reports never receive a metric table."""
    errors = validate_report(report, expected_scenarios)
    lines = ["# net_bot_load measurement summary", ""]
    if errors:
        lines += ["Measurement validity: **INVALID**. Metrics are withheld.", ""]
        lines += [f"- {_cell(error)}" for error in errors]
    else:
        lines += [f"Measurement validity: **VALID** ({len(report['scenarios'])} scenarios).", "",
                  "Validity checks complete setup and non-empty samples; no performance SLA is configured.", "",
                  "| Mode | Bots | Snapshot interval (ticks) | Impairment | Ack p95 (ms) | Ack p99 (ms) | Bot lateness p99 (ms) |",
                  "| --- | ---: | ---: | --- | ---: | ---: | ---: |"]
        for row in report["scenarios"]:
            ack, late = row["input_to_ack_us"], row["bot_send_lateness_us"]
            lines.append(f"| {row['mode']} | {row['bots']} | {row['snapshot_interval']} | "
                         f"{_cell(row['impair']['label'])} | {ack['p95']/1000:.3f} | "
                         f"{ack['p99']/1000:.3f} | {late['p99']/1000:.3f} |")
    lines += ["", "Scope: bots and server share one machine. Impairment is an application-level TCP "
              "FIFO delay/retransmit-stall model, not packet-level netem or a real WAN. This tool's "
              "load path excludes Gateway/TLS.", "",
              "Remote rendering metrics are preliminary bot-model results, not Qt UI acceptance: "
              "truth may extend beyond the subject's last received acknowledgement; observer delay "
              "is a render-clock crossing proxy; snapshot multipart assembly and PlayerLeave handling "
              "differ from Qt. These metrics are intentionally omitted from the table.", ""]
    return "\n".join(lines), errors


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--out", type=Path, help="write Markdown here instead of stdout")
    parser.add_argument("--expect-scenarios", type=int, help="reject incomplete scenario matrices")
    args = parser.parse_args(argv)
    if args.expect_scenarios is not None and args.expect_scenarios <= 0:
        parser.error("--expect-scenarios must be positive")
    try:
        report = json.loads(args.report.read_text(encoding="utf-8"), object_pairs_hook=_unique_object)
        markdown, errors = summarize_report(report, args.expect_scenarios)
        if args.out:
            args.out.write_text(markdown, encoding="utf-8")
        else:
            print(markdown, end="")
    except (OSError, ValueError, RecursionError) as exc:
        print(f"Invalid report: {exc}", file=sys.stderr)
        return 2
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
