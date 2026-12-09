# WAN model validation

The local tools provide repeatable network-delay diagnostics. They do not
establish real WAN capacity, multiple-PC behavior, packet-loss tolerance or a
performance SLA. Keep the tool version and build configuration with each run.

## TCP relay

`tests/wan_tcp_relay.py` is a Python standard-library asyncio relay. It listens
only on loopback, selects an ephemeral port by default and prints a JSON
`ready` record containing that port. For example:

```sh
python tests/wan_tcp_relay.py --upstream-port 9000 \
  --up-delay-ms 50 --down-delay-ms 50 --jitter-ms 15
```

It delays ordered read chunks independently in each direction, forwards bytes
unchanged and supports TCP half-close. It can carry TLS bytes without
terminating TLS. Per-connection queues and user-space read/write buffers are
bounded; kernel socket buffers are outside that budget. Backpressure affects
timing. Jitter is uniform, delay cannot become negative and later chunks cannot
overtake earlier chunks. There is no simulated packet loss or retransmission.

The relay caps concurrent connections and bounds upstream connection setup at
five seconds. Closing the relay cancels accepted connections before waiting
for listener shutdown. On POSIX, SIGTERM requests cleanup. Windows process
termination relies on OS socket cleanup and need not emit a stopped record.

`tests/qt_client_smoke.py --relay-rtt-ms 100 --relay-jitter-ms 15` integrates
the relay with the real packaged Qt client and an owned SQLite server. It
checks login, chat, heartbeat and logout persistence; `--require-motion` also
requires snapshots, move acknowledgements and an action result. This smoke
uses the direct server endpoint, independently of Gateway and portal tests.

## Bot report checks

```sh
python tools/summarize_net_bot_load.py REPORT.json \
  --expect-scenarios 12 --out SUMMARY.md
```

The checker requires complete setup, positive measurement duration, nonempty
ack/snapshot/lateness distributions, zero setup failures or disconnects, a
live server, finite numbers and unique scenario identities. An invalid report
returns nonzero and withholds the metric table. A valid report has sufficient
basic measurement data; it does not mean that latency meets a target.

The bot tool's impairment model is separate from the relay. It queues complete
protocol frames and models loss as a head-of-line retransmission stall. Neither
tool implements packet-level netem. Bots and server share the same machine;
report generator scheduling lateness alongside input acknowledgement latency.

## 2026-12-09 pre-fix baseline

The Windows Debug run used 50/200 bots, spread/crowd placement, snapshot interval
one tick, three seconds of warmup and fifteen seconds of measurement per
scenario. Profiles were none, RTT100/jitter15 and RTT180/jitter30 with 0.5%
per-frame stall probability. All twelve scenarios had complete setup, no
disconnects and nonempty samples, confirmed by the independent report checker.

Evidence is under `build-reports/wan-20261209-windows.{json,log}` and
`wan-20261209-summary.md`. These files came from the executable built before
Claude's bot-harness fixes. Later source edits must not be attributed to this
run. This is a short diagnostic matrix, not a soak test.

With 200 spread bots, input-to-ack p99 was 55.174 ms without impairment,
203.058 ms for RTT100/jitter15, and 696.585 ms for RTT180/jitter30/stalls.
With 200 crowd bots, corresponding p99 values were 357.209, 875.098 and
892.385 ms. Crowd generator lateness p99 was 349.223, 299.883 and 242.223 ms;
those runs cannot isolate a server capacity bottleneck.

The pre-fix render metrics are excluded from conclusions: acknowledgement
truth extended beyond its final received sample, observer delay used render
clock crossings, and multipart assembly/PlayerLeave handling differed from
Qt. Claude owns the corrective bot changes and subsequent measurements;
their evidence must be reported separately.

## Integrated client validation

After Claude's item-visibility/chat Core handoff, the native server and combat
tests were rebuilt together. The combat suite passed 150 checks (CTest 1/1,
2.90 seconds). Windows Qt passed all seven configured suites in 48.26 seconds;
the packet stream passed 18,990 strict ASan/UBSan checks separately on Linux.
The final packaged Qt client also passed the real-server RTT100/jitter15 smoke
with acknowledged motion, two snapshots, an action result, chat, heartbeat
and one durable account/character after logout.

An initial Qt timeout exposed a missed protocol integration: PacketStream
rejected ItemLeave 1040 because its accepted server range ended at Respawn
1039. The fix extends the range to ItemLeave, retains rejection of 1041, and
adds every-split framing coverage. Qt tests require visible-item removal,
unchanged inventory, repeated leaves, re-entry and malformed-body rejection.
Initial failure logs remain alongside the final passing evidence.

These scoped checks do not constitute a new full server/PG suite. The MFC
handler is updated but has not been built in this batch. Claude's corrected
WAN-v2 Release matrices and planned motion backlog work have separate evidence.
