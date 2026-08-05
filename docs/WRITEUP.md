# Building a fault-injectable limit order book

*A C++20 matching engine that is fast, provably correct, validated on 268
million real NASDAQ messages — and, the part I care most about, designed to
be fault-injected like a production system.*

## Why this project

Matching engines are the classic systems-programming exercise: a small,
brutally measurable core where data-structure choices show up directly in
tail latency. Most portfolio implementations stop at "it matches orders and
here's a microbenchmark." I wanted to push on the two places real trading
systems actually earn their keep: **provable correctness** and **behaviour
under adversity**. My day job is fault injection at AWS (this project uses
only the publicly documented FIS concepts), and the thesis here is that the
discipline of *declarative fault experiments with stop-conditions*
transfers beautifully from cloud infrastructure to a microsecond-scale
trading stack.

## Correctness before speed

The engine (`MatchingEngine<Book, Handler>`) implements price-time priority
with the replace semantics reviewers actually probe: price change loses
time priority and may cross; quantity decrease keeps priority; quantity
increase re-queues at the level tail. Everything is event-sourced through a
compile-time handler concept — no virtual dispatch, and every consumer
(tests, benchmark, hashing, fault monitors) binds to the same engine.

Speed claims are worthless if the fast structure is subtly wrong, so
correctness is layered:

- **Differential testing.** A deliberately naive reference engine, written
  independently, consumes the same seeded op stream; event streams are
  compared *op by op*. 18M ops across three book implementations and three
  seeds in release, plus sanitizer runs.
- **Property testing.** A lifecycle model rebuilt from the engine's own
  events checks the global invariants — book never crossed, quantity
  conserved (a fill consumes taker *and* maker quantity — the conservation
  equation needs `2×filled`, which the first version of the test got wrong
  and the harness immediately caught), FIFO stamps monotone per level, no
  order lost or duplicated. 60M assertions over 3M ops.
- **Deterministic replay.** The same serialized stream replayed on a fresh
  engine must produce byte-identical FNV-1a hashes of both the event stream
  and a canonical book snapshot; all three books converge to the same
  state hash.

## The performance story: v1 → v2 → v3

Same workload, same engine, three books (measured numbers, macOS/arm64,
`-O3`, median of 3; the timer ticks at ~41.7ns so sub-tick values are
bounds — full caveats in `bench/METHODOLOGY.md`):

| Version | Book | p99 | p99.9 | max | Throughput | Allocs in loop |
|---|---|---|---|---|---|---|
| v1 | `std::map` + `std::deque` | 792 ns | 1458 ns | 175 µs | 11.1 M ops/s | 983,689 |
| v2 | flat ladder + intrusive FIFOs + bitmaps | 167 ns | 250 ns | 178 µs | 17.6 M ops/s | 716,073 |
| v3 | v2 + object pool + open-addressing id-map | **83 ns** | **125 ns** | **10 µs** | **28.1 M ops/s** | **0** |

Two lessons in that table:

1. **v1→v2 is a structure win.** Replacing tree walks with array indexing
   plus bitmap scans (`countl_zero`/`countr_zero` to find the next
   occupied level) cut p99 by ~79%. Prices cluster; exploit it.
2. **v2→v3 is an allocator win, and it shows up in the *max*.** With a slab
   pool (stable node addresses, intrusive free-list) and an open-addressing
   id-map with backward-shift deletion, the timed loop performs literally
   zero heap allocations — counted, not asserted, by instrumenting global
   `operator new`. p99 halves again, and max latency collapses ~17×
   because the allocator's worst days are gone.

The zero-alloc property is now a CI invariant: the latency gate fails the
build if the hot path allocates even once.

**The "why" evidence, without a PMU.** My dev box is Apple Silicon and
Linux VMs on it expose no hardware performance counters (verified:
`perf stat -e cycles` → `<not supported>`), so instead of fabricating
counter numbers I took two honest routes. First, a **Linux cross-check**
(Ubuntu 24.04 arm64, gcc 13): same shape — 917 → 125 → 84 ns p99. Second,
**cachegrind's deterministic cache/branch simulation** over the identical
workload:

| Version | Instructions | Data refs | D1 miss rate | Branches | Mispredicts |
|---|---|---|---|---|---|
| v1 map | 351.3 M | 157.3 M | 3.0% | 50.1 M | 6.7% |
| v2 ladder | 288.4 M | 130.1 M | 2.2% | 37.4 M | 6.6% |
| v3 pooled | 253.4 M | 113.1 M | 2.0% | 30.2 M | 6.3% |

v1→v3 is −28% instructions, −28% data references, a third off the D1 miss
rate, and −40% branches: the ladder deletes the tree walk's pointer
chasing and compare branches; the pool and id-map delete allocator work.
Simulated — labelled as such everywhere — and exactly reproducible. A
cpu-clock flame graph (`docs/flamegraphs/`) adds a satisfying punchline:
at v3 the engine is cheap enough that the benchmark's own op generator
and clock reads dominate the profile. A bare-metal `perf` run with an
isolated core remains on the list as the gold standard.

## 268 million real messages

Synthetic flow lies. The ITCH 5.0 parser (`itch/`) decodes NASDAQ's
published full-session sample (2019-12-30) and rebuilds the complete L3
state: **268,744,780 messages in 35.5s (7.6M msg/s, single thread)**, with
a reconciliation that leaves no wiggle room — the execution count and
volume derived from applying every message to our reconstructed book equal
the feed's own execution messages **exactly** (5,822,741 executions,
711,223,674 shares), with zero unknown references, zero over-executions,
zero over-cancels across the session, and zero crossed-book sightings in
3.5M in-session top-of-book checks on a five-symbol watchlist.

## The differentiator: FIS-modeled fault injection

AWS FIS structures chaos as *experiment templates*: actions applied to
targets, guarded by stop-conditions (CloudWatch alarms) that halt the
experiment when the blast radius exceeds what you signed up for. The
`fault/` harness rebuilds exactly that shape at microsecond scale:

- **Actions** — latency injection, message drop/reorder/duplicate, feed
  gaps, sequence resets, clock skew, cancel storms, malformed messages.
- **Targets** — order gateway, matching core, market data feed, order pool.
- **Stop-conditions** — a rolling-p99 latency SLO and an independent
  book-invariant alarm (crossed book, lost/duplicated order, quantity
  mismatch); a trip halts the fault, and the run continues clean so the
  report documents *recovery*, not just failure.

Results (release build, reports in `fault/results/`): **all nine
experiments pass against a replay of 500,000 real AAPL operations** —
zero invariant violations, zero crashes. The SLO held through every
gateway and feed fault; latency injection and clock skew tripped the
stop-condition *by design*, the fault halted, and the rolling p99
recovered within ~8,100 ops. Experiments are seeded and deterministic:
the same experiment produces the same final state hash, so any failure is
a reproducible artifact.

CI runs the sanitizer suite, the latency gate (p99 vs a committed
baseline + the zero-alloc check), and a fault smoke experiment on every
push. Chaos isn't a demo here; it's a regression suite.

## What's next

Definitive Linux benchmark with `perf` counters and a flame graph; then
the concurrency layer (SPSC ring into a single-writer core) — with the
fault harness extended to the queue boundary, where the interesting
failures live.

---

## Appendix: measured-numbers summary (CV form)

- Built a C++20 limit-order-book matching engine; cut per-order **p99
  latency from 792 ns to 83 ns (9.5×)** and max latency from 175 µs to
  10 µs (~17×) via an intrusive price-ladder, object pool, and
  open-addressing id-map — **zero heap allocations in the hot path,
  measured** by instrumenting `operator new`; ~28.1M ops/s single-threaded;
  speedup explained with cachegrind cache/branch evidence (−28%
  instructions, −40% branches, D1 miss rate 3.0%→2.0%) and confirmed on
  Linux/gcc.
- Reconstructed the full L3 order book from **268.7 million real NASDAQ
  ITCH 5.0 messages** at 7.6M msg/s and **reconciled derived executions
  against the feed exactly** (5,822,741 executions / 711,223,674 shares,
  zero inconsistencies).
- Built a fault-injection harness modeling AWS FIS (actions / targets /
  stop-conditions) — latency injection, feed gaps, sequence resets, clock
  skew — enforcing a **p99-latency SLO and a zero-allocation invariant as
  CI stop-conditions on every commit**; 9/9 experiments pass against
  replayed real AAPL order flow with zero invariant violations.
