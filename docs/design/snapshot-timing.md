# Optional remote snapshot timing

`ClientCore/SnapshotTiming.h` supplies a pure, bounded presentation policy.
Qt enables it through `--adaptive-interpolation`; the default uses its existing
fixed 100ms delay. This changes presentation only, with no server wire change,
movement permission, collision decision or authoritative state update.

## Inputs and policy

MotionReady supplies tick rate, not snapshot interval. After three repeated
short tick gaps, the helper estimates cadence between one and four ticks.
It can revise the estimate downward after three smaller repeated gaps. Larger
gaps do not immediately become a slower cadence because the server suppresses
empty deltas. Suppression and a genuinely slower cadence cannot always be
distinguished from the available wire data.

Qt observes the helper only after SnapshotAssembler completes a batch. A batch
must contain a remote sample accepted using existing enter/spawn metadata to
contribute jitter. An empty batch breaks the pair; a server gap above four
ticks breaks cadence confirmation. Sparse nonempty keyframes are therefore
not treated as one-second network jitter. Actual head-of-line delay between
otherwise consecutive server ticks remains a jitter sample.

The helper retains 64 samples without heap allocation. For the estimated
cadence, it adds the p95 excess arrival delay to a two-frame floor. The floor
is `min(250, ceil(2000 * cadence / tickHz))`, and the final target is at most
250ms. The floor itself can exceed the cap before clipping: interval four at
30Hz would require 266.7ms. Low-rate streams cannot guarantee both two frames
of buffering and the cap. Unknown cadence retains a 100ms fallback, raised to
the clipped one-tick floor when necessary for low tick rates.

## Timeline and lifetime

The first accepted complete tick maps to time zero, matching Qt's track time
origin. Tick extension handles uint32 wrap and ignores duplicate/older ticks.
Elapsed time since the last snapshot is capped at 200ms, matching the existing
presentation estimate. Checked/saturating integer arithmetic keeps boundary
inputs defined. Repeated entity queries at the same time do not advance the
clock.

The render clock never rewinds within one timeline. Raising delay can briefly
freeze it until the estimate catches up. A stalled or sparse source can have
render-clock age above 250ms; the delay target is not a latency guarantee.
Login, MotionReady, portal relocation and respawn reset the track timeline and
helper together. Terminal connection paths invalidate motion/track state when
resetting timing, preventing old tracks from using a new zero origin.

## Evidence and limits

The pure helper passes 7,820 strict ASan/UBSan checks, including all valid tick
rates, cadence one through four, bounds, sparse/empty frames, wrap, out-of-order
input, ring expiry, resets and monotonic render time. Qt fixtures additionally
check opt-in preservation through the login form, complete multipart sampling,
learned two-tick cadence, sparse/empty gaps and unchanged default delay.

The deterministic manual replay in `build-reports/adaptive-timing-replay.cpp`
uses the same received feed and known synthetic authoritative truth for both
policies. Its JSON reports render-clock age, not input-to-visible-action
latency. Example p95 diagnostics:

| Model | Fixed/adaptive clock age (ms) | Fixed/adaptive position error (tiles) |
| --- | ---: | ---: |
| steady interval one | 150 / 118 | 0.00764 / 0.00764 |
| jitter and head-of-line stalls, interval one | 164 / 138 | 0.01165 / 0.02613 |
| sparse snapshots and stalls, interval two | 708 / 755 | 0.02039 / 0.01366 |

Those results establish a tradeoff, not a general quality improvement. They
are not Qt GUI acceptance, a real WAN, multiple physical PCs or a capacity
test. Real-server smoke and Qt CTest results must be recorded separately for
the exact executable and source snapshot used.

Final Windows Qt validation passed 8/8 configured suites in 51.86 seconds.
The four Qt JUnit reports contain 27 baseline/UI-state, 32 TLS, 18 portal and
3 portal-UI cases, all with zero failures, errors or skips. TLS and portal
test setup now rejects expired/not-yet-valid fixtures immediately. The owned
runner generates a fresh RSA fixture and removes it after CTest, preserving
only public metadata.

The opt-in real-server smoke initially remained on the correct unknown-cadence
fallback with a static monster's sparse keyframes. Its final fixture adds a
second real registered player, negotiates Motion v1 and sends bounded movement
while consuming authoritative acknowledgements. In the passing run that peer
received 31 ACKs, moved one tile, had zero rejected ACKs and one clamped ACK.
Qt received 13 snapshots, learned cadence and chose 101ms, then both players
logged out with exactly two durable accounts/characters. The relay used local
RTT100/jitter15. This is a functional learning/cleanup check, not evidence of
improved WAN or GUI quality. The ordinary fixed-default smoke also passed.
