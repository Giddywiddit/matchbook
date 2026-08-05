# Design notes

## Goals and non-goals

Goals, in priority order: (1) provable correctness, (2) a reproducible
nanosecond-scale latency story, (3) resilience under injected faults as a
first-class, tested property. Non-goals (so far): concurrency, networking,
persistence — a single-threaded core kept honest is worth more than a
sprawling half-measured system.

## Core types (`include/order.hpp`, `events.hpp`)

- `Price` is `int64` integer ticks (ITCH uses $0.0001 ticks; the engine is
  tick-agnostic). No floating point anywhere near matching.
- `Quantity`/`OrderId` are `uint64`. A sanity cap (`kMaxQuantity = 1e9`)
  rejects overflow-adjacent input at the boundary.
- Events (`Accept`, `Fill`, `Cancel`, `Reject`) go to a compile-time
  handler: the engine is `MatchingEngine<Book, Handler>` with a C++20
  concept for the handler — zero virtual dispatch on the hot path, and the
  same engine binds to a benchmark counter, a hashing handler, a test
  recorder, or the fault harness's invariant alarm.

## Matching semantics (`include/engine.hpp`)

Price-time priority; FIFO within a level; fills execute at the maker's
price. Market orders are IOC and never rest. Replace semantics carry the
signal-bearing subtleties:

| Change | Effect |
|---|---|
| price change | cancel + new: loses time priority, may cross immediately |
| quantity decrease | in place: keeps time priority |
| quantity increase | re-queued at level tail: loses intra-level priority |

Edge policy (documented, tested): zero/oversized quantity rejected; a
duplicate id is rejected while the original id is live; unknown
cancel/replace ids are rejected; self-trading is permitted (the MVP has no
participant identity).

The engine, not the book, owns crossing: books only store resting orders
and expose O(1) best-price/front/pop/add/cancel primitives. That is what
lets one engine drive three book generations and the differential harness
compare them event-for-event.

## The three books

**v1 `MapBook`** (`book.hpp`): `std::map<Price, deque<Order>>` per side.
Correct, obvious, measured as the baseline. Its costs: every level touch is
a red-black-tree walk (pointer chasing, cache-hostile), every resting order
a container mutation with potential allocation, and cancels re-scan level
queues.

**v2 `LadderBookHeap`** (`ladder.hpp`): prices in a liquid instrument
cluster tightly, so levels live in a flat array indexed by `price - base`
(O(1) lookup, no rebalancing; the window regrows on the cold path if a
price falls outside it). Each level is an intrusive doubly-linked FIFO —
O(1) tail-append, O(1) unlink from anywhere given the node pointer. Per-side
occupancy bitmaps (1 bit/level) plus cached best indices make "next best
level after this one emptied" a couple of `countl_zero`/`countr_zero` word
scans. Nodes are still `new`/`delete` and the id index is
`std::unordered_map` — deliberately, so v2 isolates the *structural* win.

**v3 `IntrusiveLadderBook`**: same ladder; allocation removed.
`Pool<OrderNode>` (`pool.hpp`) is a slab allocator with an intrusive
free-list — slabs never move (outstanding node pointers stay valid across
growth), release is a two-pointer push, and steady-state acquire/release
touch no allocator. `IdMap` (`idmap.hpp`) is open-addressing linear probing
with a splitmix64-mixed hash and backward-shift deletion (no tombstones, so
cancel-heavy flow never degrades probe chains). Result: **zero heap
allocations in the timed loop, measured** by counting global `operator new`
calls in the benchmark.

v1 → v2 → v3 stays in the repo on purpose: the optimization table is the
story, and the differential harness pins all three to identical behaviour.

## Correctness strategy

Layered, all deterministic/seeded:

1. **Unit tests** pin each documented semantic.
2. **Differential**: an independently written reference engine (naive maps,
   no shared matching code) consumes the same op stream; event streams are
   compared op-by-op — a bug must be written twice, in two shapes, to pass.
3. **Property tests**: an order-lifecycle model rebuilt from the engine's
   own events checks global invariants under random storms — never-crossed
   book, quantity conservation (a fill consumes taker AND maker), stamp-
   ordered FIFO, no lost/duplicated orders — with periodic full-book audits
   via a canonical `snapshot()`.
4. **Deterministic replay**: FNV-1a hashes of the event stream and the
   canonical snapshot must be identical run-to-run and across all three
   book implementations.
5. **Real data**: a full NASDAQ ITCH 5.0 session (268.7M messages) rebuilt
   into L3 state with exact execution reconciliation and zero consistency
   errors (see `data/README.md`).

## The fault harness (`fault/`)

Modeled on the publicly documented AWS Fault Injection Service concepts —
experiment templates pairing **actions** with **targets**, guarded by
**stop-conditions** (FIS stops an experiment when a bound CloudWatch alarm
fires; here, when a rolling-p99 SLO monitor or a book-invariant alarm
trips, the fault halts and the run continues clean so the report can
document recovery).

Design decisions worth defending in review:

- The invariant alarm is a *second* lifecycle model (after the property
  tests') fed by engine events and audited against snapshots — corruption
  cannot hide behind the event stream.
- `ClockSkew` corrupts the *monitoring samples*, not the engine: the
  stop-condition fires on garbage input and must recover when the skew
  clears — monitors are part of the system under test.
- Experiments are deterministic (seeded), so a failing experiment is a
  reproducible artifact: same experiment → same final state hash.
- The CI gate enforces two regressions-as-failures: p99 above the
  committed baseline, and *any* heap allocation inside the timed loop.

## Measurement rules (`bench/METHODOLOGY.md`)

Every number in the repo comes from a pasted run. macOS/arm64 numbers are
labelled indicative (41.7ns timer tick; no isolation, no counters). The
optimization story is cross-checked on Linux (Ubuntu 24.04 arm64 VM,
gcc 13) and explained with cachegrind's deterministic cache/branch
simulation — always labelled as simulation, never passed off as hardware
counters (the VM's PMU absence is verified and documented). A bare-metal
Linux x86-64 `perf` run with an isolated core remains the gold standard
and is listed as future work rather than invented.
