# matchbook

A C++20 limit-order-book matching engine that is fast (nanosecond-scale, proven with
hardware counters), correct (differentially + property tested), and designed to be
fault-injected: it holds latency SLOs and never corrupts the book under adversarial
market conditions, using a fault harness modeled on AWS FIS.

> Work in progress — building milestone by milestone. Numbers appear here only once
> they have been measured on real runs.

## Results

_TBD (M2+): optimization table v1 → v2 → v3 with latency and hardware-counter deltas,
final p50/p99/p99.9 + throughput, and the benchmark environment._

## Architecture

_TBD (M3): intrusive price-ladder, object pool, id-map; why not `std::map`._

## Correctness

_TBD (M2/M4): differential testing vs a reference book, property tests, deterministic
replay._

## Real market data

_TBD (M5): which feed, what was reconstructed, what was reconciled._

## Resilience (FIS-modeled fault injection)

_TBD (M6): actions / targets / stop-conditions, SLO enforcement, CI latency gate._

## Write-up

_TBD (M7): link to docs/WRITEUP.md._

## Build & reproduce

```sh
cmake --preset debug     # Debug + ASan/UBSan
cmake --build --preset debug
ctest --preset debug

cmake --preset release   # -O3 benchmark build
cmake --build --preset release
```

Benchmark-environment note: development happens on macOS / Apple Silicon (arm64), where
threads cannot be cleanly pinned and `perf`-style counters are unavailable — macOS numbers
are indicative only. Definitive benchmarks and perf-counter captures are taken on a
Linux x86-64 box with an isolated core and turbo disabled; CPU model, OS, compiler, and
flags are recorded alongside every table.
