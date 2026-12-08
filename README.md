# matchbook

A limit order book matching engine in C++20. It takes limit, market, cancel and replace orders and matches them by price-time priority, single-threaded.

| | |
|---|---|
| Latency | p99 83 ns per operation |
| Throughput | 28M operations/s on one thread |
| Hot-path heap allocations | 0, counted |
| Real data | A full NASDAQ ITCH 5.0 session (268.7M messages) rebuilt with every execution reconciled |

Measured on Apple M-series, clang `-O3`, and confirmed on Linux/gcc. Raw runs are in `bench/results/`.

## Build

Needs CMake 3.25+, Ninja and a C++20 compiler.

```sh
cmake --preset debug && cmake --build --preset debug && ctest --preset debug   # tests, with ASan/UBSan
cmake --preset release && cmake --build --preset release
./build/release/bench/lob_bench --book pooled
```

The real-data and fault-injection runs are in [docs/WRITEUP.md](docs/WRITEUP.md).

## Architecture

```
orders ──► MatchingEngine<Book, Handler> ──► events (Accept, Fill, Cancel, Reject) ──► Handler
                    │
                    ▼
                  Book     stores resting orders only; the engine does the matching
```

| Path | What it is |
|---|---|
| `include/engine.hpp` | Matching: price-time priority, FIFO per level, fills at the maker's price, IOC market orders. |
| `include/book.hpp`, `ladder.hpp` | Three book implementations, v1 to v3 (below). |
| `include/pool.hpp`, `idmap.hpp` | The object pool and order-id map behind v3. |
| `itch/` | NASDAQ ITCH 5.0 parser and order-by-order book rebuild. |
| `fault/` | Fault-injection harness: actions, targets and stop conditions. |
| `tests/` | Unit, differential, property, replay and fault tests. |
| `bench/` | Benchmark, methodology and the CI latency gate. |

The three books are kept on purpose: the same engine and tests run on each, so every speed-up is measured against a version known to behave identically.

| Book | Structure | p99 | Allocations per 1M ops |
|---|---|---|---|
| v1 `MapBook` | `std::map` of price levels, `std::deque` per level | 792 ns | 983,689 |
| v2 `LadderBookHeap` | Array of price levels, linked list per level, bitmap to find the next best price | 167 ns | 716,073 |
| v3 `IntrusiveLadderBook` | v2 plus an object pool and an open-addressing id map | 83 ns | 0 |

## Design decisions

- **The book stores orders; the engine matches.** Books expose only add, cancel, best price and front of queue. One engine then drives all three books, and the tests can compare them event for event.
- **Events go to a compile-time handler** (`MatchingEngine<Book, Handler>`, a C++20 concept), not a virtual interface: no indirect call per event. The same engine plugs into the benchmark, the tests and the fault harness.
- **Prices are integer ticks.** No floating point near matching.
- **Price levels in an array, not a tree.** A liquid instrument's prices sit close together, so indexing by `price - base` is O(1) with no pointer chasing. Tradeoff: memory for every tick in the window, and a slow path to regrow it when a price falls outside.
- **Pooled nodes that never move.** Slabs are never freed or relocated, so pointers to resting orders stay valid and cancel is O(1). Tradeoff: memory is never returned to the OS.
- **Id map with backward-shift deletion**, not tombstones, so heavy cancelling does not slow later lookups.
- **Replace follows exchange rules.** A price change loses time priority; a smaller quantity keeps it; a larger quantity goes to the back of the level.
- **Single-threaded, no networking or persistence.** A small core that is proven correct and measured, rather than a larger one that is neither.

## How it is tested

- **Differential:** a separately written reference engine, sharing no matching code, processes the same random orders; the events must match exactly. 18M operations across the three books.
- **Properties:** under random order storms, the book is never crossed, quantity is conserved, priority holds and no order is lost or duplicated.
- **Replay:** the same input gives byte-identical event and book hashes, run to run and across all three books.
- **Real data:** the ITCH rebuild's executions match the feed's own, 5,822,741 executions and 711,223,674 shares, with zero unknown or over-filled orders.
- **Fault injection:** latency, dropped, reordered and duplicated messages, feed gaps, clock skew and malformed input, replayed against 500,000 real AAPL orders. All 9 experiments keep the book correct; latency faults trip the p99 stop condition and recover.
- **CI** runs the tests under sanitizers, fails if p99 regresses past `bench/baseline.json` or the hot path allocates, and runs a fault experiment on every push.

More: [design notes](docs/DESIGN.md), [write-up](docs/WRITEUP.md), [benchmark methodology](bench/METHODOLOGY.md).

## License

MIT
