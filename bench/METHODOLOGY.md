# Benchmark methodology

## What is measured

Per-operation latency of the matching engine: the time from just before an
op (`submit_limit` / `submit_market` / `cancel` / `replace`) is applied until
it returns, with all events consumed by a counting handler. The op stream is
the shared seeded generator (`tests/support/opgen.hpp`): 55% limit / 5%
market / 30% cancel / 10% replace, prices in a tight band so the book keeps
realistic depth, same seed → byte-identical workload across engine versions.

## How

- Timer: `std::chrono::steady_clock`, one `now()` pair around each op. The
  timer's own overhead (median of back-to-back `now()` pairs) is measured and
  printed with every run; it is **included** in every sample and is the noise
  floor for the fastest ops.
- **Timer-resolution caveat (macOS/arm64):** `steady_clock` ticks at 24 MHz
  (~41.7 ns). Samples quantize to multiples of ~42 ns, and a p50 of "42 ns"
  means "at or below one clock tick" — treat sub-100 ns figures on macOS as
  bounds, not point estimates. Linux x86-64 (`clock_gettime` / TSC, ~ns
  resolution) does not have this problem.
- Ops are pre-generated outside the timed window; the generator's cost is not
  measured.
- Warmup: the first 100k ops build book depth and warm caches and are
  discarded.
- Samples are stored raw (one `uint64` per op) and percentiles are computed
  exactly from the sorted sample set — no histogram bucketing error.
  Reported: p50 / p99 / p99.9 / max per op kind and overall, plus throughput
  (measured ops ÷ wall time of the timed loop, so it includes timing
  overhead — a conservative number).
- Multiple runs: the committed numbers are the median run of 3+ consecutive
  runs on an otherwise idle machine.

## Environments

- **macOS / Apple Silicon (arm64): primary timing environment.** Fast
  iteration; caveats are the 24 MHz timer tick and no core isolation —
  which is why every claim is triangulated with the Linux runs and the
  deterministic counter analysis below.
- **Linux arm64 VM (colima / Apple Virtualization, Ubuntu 24.04, gcc 13):
  cross-check + counter evidence.** Confirms the optimization shape on a
  second OS/compiler/libc. Caveats: shared-host VM (no isolation — report
  all runs, use the spread), timer inherits the host's 24 MHz tick, and the
  VM exposes **no hardware PMU** (`perf stat -e cycles` returns
  `<not supported>` — verified, documented).
- **Counter evidence: cachegrind, chosen deliberately.** valgrind's
  deterministic cache + branch simulation (`--cache-sim=yes
  --branch-sim=yes`) over the identical seeded workload per book version.
  It reports instruction/data reference counts, D1/LL miss rates, and
  branch mispredict rates from a precise machine model, which gives it two
  properties a PMU run on shared hardware cannot offer: **zero run-to-run
  noise** and **bit-for-bit reproducibility by any reviewer with no
  special hardware**. It is a model, and is labelled as such; per-version
  *deltas* under an identical workload are exactly the comparison the
  optimization table needs. (Simulation binary: `-O2 -march=armv8-a` —
  valgrind 3.22 cannot decode Apple-M `-march=native` instructions.)
- **Flame graph:** `perf record -e cpu-clock` (software clock sampling,
  works everywhere) + Brendan Gregg's FlameGraph scripts →
  `docs/flamegraphs/`.
- **Hardware PMU counters** (`perf stat -e cache-misses,branch-misses,
  instructions,cycles` on a bare-metal x86-64 core with isolation and
  turbo off) are a complementary confirmation on one more
  microarchitecture — the analysis above stands on its own.

## Rules

- Every number in the README/commits comes from a run that actually happened;
  raw output is committed under `bench/results/`.
- Release build only (`-O3`; `-march=native` where the compiler supports it).
- Numbers from different environments are never mixed in one table row.
