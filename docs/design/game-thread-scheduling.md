# Game-thread scheduling (R-67 deployment rule)

Status: implemented 2026-12-31 (lane r67). Risk: R-67 in PROJECT_BLUEPRINT.md §14.6.

## Problem
Under host CPU saturation (other processes at normal priority), the single game/tick thread (the thread that runs
`GameServer::Run()`) is preempted: ticks start up to 130 ms late although the server uses only 0.1–0.2 core, and
Buy p99 at 100 bots rose from 45.7 ms (quiet) to 568 ms (contended). Evidence: build-reports/townload/RESULT.md.

## Controls (opt-in; defaults unchanged)
| flag | values | effect (Windows) | non-Windows |
|---|---|---|---|
| `--game-thread-priority` | `normal` \| `above` \| `high` | `SetThreadPriority` on the game thread only: NORMAL / ABOVE_NORMAL / HIGHEST | logged as ignored (raising needs CAP_SYS_NICE; not requested) |
| `--game-thread-affinity` | `0`–`63` | `SetThreadAffinityMask` to one logical CPU (processor group 0) | logged as ignored |

- No flag → no OS call at all (`IsNoop`), startup logs `[SCHED] game thread: OS default`.
- Any other value (e.g. `realtime`, `HIGH`, `64`) → usage + exit 2.
- Never used: `THREAD_PRIORITY_TIME_CRITICAL`, `REALTIME_PRIORITY_CLASS`, process priority class changes. Worker, IO
  (Asio) and persistence threads keep their OS default.
- Both calls are user-level: a process may raise its own thread up to HIGHEST inside the NORMAL priority class without
  any privilege (no SeIncreaseBasePriorityPrivilege needed; that is only for REALTIME class). Failures are logged, not fatal.
- Code: Server/Core/GameThreadPriority.{h,cpp}; applied in Server/main.cpp right before `server.Run()`.
  Unit test: tests/game_thread_priority_tests.cpp.

## Deployment rule (necessary, not sufficient: see Measurements)
See "Measurements" in build-reports/r67/RESULT.md for the numbers behind it.
1. Production map servers on shared hosts run with `--game-thread-priority high`.
2. Do not co-locate builds / batch jobs with map servers; priority mitigates, it is not a substitute for capacity.
3. Affinity is NOT recommended by default: pinning to a core that another busy thread also uses can make lateness worse;
   use it only with a matching OS-level reservation (other processes kept off that CPU).

Why this is safe: the game thread sleeps between 33 ms ticks and uses ~1 ms per tick at 100 bots, so HIGHEST does not
starve the IO threads it depends on; a runaway game thread at HIGHEST is still below the REALTIME band and stays
preemptible by the OS and other high-priority work.

## Measurements (2026-12-31, build-reports/r67)
16 logical CPUs, 24 normal-priority busy loops (host LoadPercentage 100 % in every sample), 100 bots on map 3, 150 s.
| run | game thread | probe | tick_late p99 (median window / worst) | sim ticks/10 s min | move p99 | Buy p50 / p99 |
|---|---|---|---|---|---|---|
| d2, d3 | default | normal | 39 / 110, 113 / 130 ms | 21, 29 | 1373, 769 ms | 315/1105, 176/500 ms |
| h2, h3 | high | normal | 1 / 63, 2 / 18 ms | 303, 275 | 553, 450 ms | 182/730, 108/681 ms |
| d4 | default | AboveNormal | 114 / 130 ms | 27 | 716 ms | 102 / 363 ms |
| h4 | high | AboveNormal | 4 / 69 ms | 297 | 61 ms | 4.8 / 142 ms |

Result: `high` removes game-tick starvation (the R-67 cause on the server side). Under this saturation the Buy p99
still misses 50 ms (142 ms), so the rule is necessary but not sufficient; the remaining tail is attributed to normal-priority
IO/persistence threads and the probe's own starvation (not yet proven; next step: measure before raising any other thread).
Until then: keep map servers off hosts that run builds/batch jobs (rule 2) — that alone gives 45.7 ms p99 (townload).
