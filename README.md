# matchbook

A C++20 limit-order-book matching engine that is **fast** (p99 83 ns,
28M ops/s single-threaded, zero-allocation hot path — measured, not
asserted), **correct** (differential + property tested, deterministic
replay, validated against 268.7M real NASDAQ messages with exact execution
reconciliation), and — the differentiator — **designed to be
fault-injected**: a harness modeled on the public AWS FIS concepts proves
it holds latency SLOs and never corrupts the book under adversarial market
conditions, on every commit.

Full story: [docs/WRITEUP.md](docs/WRITEUP.md) · design rationale:
[docs/DESIGN.md](docs/DESIGN.md)

## Results

Per-op latency across engine generations — same seeded workload (1M measured
ops, 55/5/30/10 limit/market/cancel/replace, 100k-op warmup discarded), exact
percentiles from raw samples. Median of 3 runs; raw output in
`bench/results/`.

**Environment: macOS 26.5 / Apple M-series (arm64), Apple clang 21, `-O3` —
INDICATIVE ONLY.** `steady_clock` ticks at ~41.7 ns, so sub-tick values print
as 0 and are reported as "≤ 1 tick". Cross-checked on Linux and explained
with cachegrind simulation below; a bare-metal Linux x86-64 run with real
`perf` hardware counters and an isolated core remains the gold standard and
is documented as future work — nothing here is fabricated.

| Version | Book | p50 | p99 | p99.9 | max | Throughput | Allocs in timed loop |
|---|---|---|---|---|---|---|---|
| v1 | `std::map` levels + `std::deque` FIFOs | 42 ns¹ | 792 ns | 1458 ns | 175 µs | 11.1 M ops/s | 983,689 |
| v2 | array price-ladder + heap nodes + `unordered_map` | 42 ns¹ | 167 ns | 250 ns | 178 µs | 17.6 M ops/s | 716,073 |
| v3 | ladder + object pool + open-addressing id-map | ≤ 1 tick¹ | 83 ns | 125 ns | 10 µs | 28.1 M ops/s | **0** |

¹ at or below the macOS timer tick (~41.7 ns) — treat as an upper bound.

**Linux confirmation (Ubuntu 24.04 arm64 VM, gcc 13, `-O3`; raw runs in
`bench/results/linux-arm64-vm-all-books.txt`):** same shape — map p99
875–917 ns, ladder 125 ns, pooled **84 ns (84/84/125 across 3 runs — VM
noise shown, not hidden)**, max 209 µs → 16–18 µs, allocations
988,599 → 715,905 → **0**.

**Why it got faster — cachegrind cache/branch simulation** (deterministic
valgrind model, identical seeded workload; *not* hardware PMU counters —
the VM exposes no PMU, verified `<not supported>`; a bare-metal
`perf stat` run remains future work). Whole-process counts, 200k ops:

| Version | Instructions | Data refs | D1 miss rate | Branches | Mispredict rate |
|---|---|---|---|---|---|
| v1 map | 351.3 M | 157.3 M | 3.0% | 50.1 M | 6.7% |
| v2 ladder | 288.4 M | 130.1 M | 2.2% | 37.4 M | 6.6% |
| v3 pooled | 253.4 M | 113.1 M | 2.0% | 30.2 M | 6.3% |

v1→v3: **−28% instructions, −28% data references, D1 miss rate 3.0%→2.0%,
−40% branches** — the ladder removes tree-walk pointer chasing and its
compare-branch storm; the pool+id-map remove allocator work. Raw logs:
`bench/results/cachegrind-*.txt`. Flame graph (cpu-clock sampling, Linux):
`docs/flamegraphs/v3-pooled-linux-arm64-vm.svg` — notable: at v3 the
engine is cheap enough that the benchmark's own op generator and clock
calls dominate the profile.

v1→v2: O(1) array-indexed level lookup + bitmap best-price scans replace tree
walks (p99 −79%). v2→v3: object pool + open-addressing id-map remove every
hot-path allocation (measured 0 `new` calls in 1M ops) — p99 −50% again and
max latency drops ~17× because there are no allocator stalls left.

## Architecture

Three book generations behind one templated engine (`MatchingEngine<Book,
Handler>` — compile-time event handler, no virtual dispatch):

- **v1 `MapBook`** — `std::map<Price, std::deque<Order>>` per side. The
  measured baseline; every level touch is a red-black-tree walk and every
  resting order a potential allocation.
- **v2 `LadderBookHeap`** — flat array of price levels indexed by
  `price - base` (O(1) lookup), intrusive doubly-linked FIFO per level (O(1)
  cancel from anywhere), per-side occupancy bitmaps + cached best indices so
  "next best level" is a couple of `countl_zero`/`countr_zero` word scans.
  Nodes still heap-allocated, ids in `std::unordered_map`.
- **v3 `IntrusiveLadderBook`** — same ladder, plus a slab **object pool**
  with intrusive free-list (nodes never move, never freed to the OS) and an
  **open-addressing id-map** (linear probing, backward-shift deletion) for
  `order_id → node`. Zero heap allocations on the hot path — measured, not
  asserted: the benchmark counts global `operator new` calls in the timed
  loop.

## Correctness

Four independent lines of defense, all seeded/deterministic:

- **Unit tests** — every documented matching semantic (price-time priority,
  FIFO, IOC markets, cancel, all three replace priority rules, edge cases).
- **Differential testing** — an independently-written reference engine
  (plain `std::map` + `std::deque`, no shared matching code) consumes the
  same random op stream; event streams are compared op-by-op. Verified over
  18M ops in release (3 books × 3 seeds × 2M) and under ASan/UBSan.
- **Property tests** — invariants under randomized storms, checked against
  an order-lifecycle model built from the engine's own event stream: book
  never crossed, quantity conserved, price-time priority preserved, no order
  lost or duplicated, fills respect the taker's limit and execute at maker
  price. Verified over 3M ops (release) with periodic full-book audits.
- **Deterministic replay** — the same serialized op stream replayed on a
  fresh engine produces byte-identical event and book-state hashes (FNV-1a
  over the canonical snapshot); all three book implementations converge to
  the same state hash.

## Real market data

A NASDAQ TotalView-ITCH 5.0 parser (`itch/parser.hpp`) and L3 book builder
(`itch/book_builder.hpp`) rebuild the order-by-order book from a **real full
session**: 2019-12-30, **268,744,780 messages** (8.25 GB raw), parsed and
applied in 35.5 s (~7.6M msg/s, single thread, macOS/arm64).

What was validated (precisely):

- **Execution reconciliation — exact match.** The volume and count of
  displayable executions derived by applying every message to our
  reconstructed book equals the feed's own E/C execution messages:
  5,822,741 executions / 711,223,674 shares, both sides identical.
- **L3 consistency — zero errors.** Every execute/cancel/delete/replace
  referenced an order our book knew, with sufficient shares: 0 unknown refs,
  0 over-executions, 0 over-cancels, 0 duplicate refs across 268.7M messages.
- **Book shape.** On an AAPL/MSFT/SPY/TSLA/AMD watchlist, 3,503,177
  in-session top-of-book checks with **zero crossed-book sightings**.
- Not validated: hidden (non-displayed) order flow and crosses are counted
  (149.4M / 114.2M shares) but have no order-level book state by design.

Data source and reproduction steps: `data/README.md`.

## Resilience (FIS-modeled fault injection)

The headline: this engine is **designed to be fault-injected**, using a
harness that rebuilds the publicly documented AWS Fault Injection Service
model — declarative experiments of **actions × targets** with
**stop-conditions** — at microsecond scale. (I work on fault injection at
AWS; this applies that discipline to a trading system. The harness uses
only public FIS concepts.)

- **Actions:** `inject-latency`, `drop-message`, `reorder-messages`,
  `duplicate-message`, `feed-gap`, `sequence-reset`, `clock-skew`,
  `cancel-storm`, `malformed-message`.
- **Targets:** `order-gateway`, `matching-core`, `market-data-feed`,
  `order-pool`.
- **Stop-conditions:** rolling-p99 latency SLO, invariant violation
  (crossed book / lost order / quantity mismatch, audited against a
  lifecycle model), crash/abort. When one trips, the fault halts — like a
  FIS experiment stopped by a CloudWatch alarm — and the report documents
  the failure mode and recovery.

Measured results (macOS/arm64, release; full report in
`fault/results/`): **all 9 experiments pass against a replay of 500,000
real AAPL ops** from the 2019-12-30 ITCH session — zero invariant
violations, zero crashes; the SLO held through every gateway/feed fault,
and where the stop-condition fired by design (latency injection, clock
skew), the fault was halted and the rolling p99 recovered within ~8k ops.
Identical experiments produce identical final state hashes.

CI runs the sanitizer test suite, a **latency-regression gate** (fails the
build if p99 exceeds `bench/baseline.json` × (1+ε), or if the hot path
allocates), and a fault smoke experiment on every push.

## Write-up

[docs/WRITEUP.md](docs/WRITEUP.md) — the design, the v1→v3 optimization
story, the real-data validation, and the FIS-modeled resilience results in
narrative form. Design decisions and their rationale:
[docs/DESIGN.md](docs/DESIGN.md).

## Build & reproduce

```sh
cmake --preset debug         # Debug + ASan/UBSan
cmake --build --preset debug
ctest --preset debug         # 41 tests: unit, differential, property, replay, fault

cmake --preset release       # -O3 benchmark build
cmake --build --preset release

# Reproduce the optimization table (bench/results/ holds committed runs):
./build/release/bench/lob_bench --book map
./build/release/bench/lob_bench --book ladder
./build/release/bench/lob_bench --book pooled

# Rebuild the L3 book from the real session (download: data/README.md):
./build/release/itch/itch_rebuild data/12302019.NASDAQ_ITCH50.gz

# Run the resilience suite against real AAPL flow:
./build/release/fault/fault_runner --itch data/12302019.NASDAQ_ITCH50.gz \
    --symbol AAPL --ops 500000 --slo 50000

# CI latency gate, exactly as CI runs it:
python3 bench/latency_gate.py build/release/bench/lob_bench
```

Layout: `include/` engine + books · `itch/` feed parser + L3 builder ·
`fault/` FIS-modeled harness · `bench/` harness, methodology, committed
results · `tests/` unit / differential / property / replay / fault ·
`docs/` design + write-up · `data/` sources (large files gitignored).

Benchmark-environment note: development happens on macOS / Apple Silicon (arm64), where
threads cannot be cleanly pinned and `perf`-style counters are unavailable — macOS numbers
are indicative only. Definitive benchmarks and perf-counter captures are taken on a
Linux x86-64 box with an isolated core and turbo disabled; CPU model, OS, compiler, and
flags are recorded alongside every table.
