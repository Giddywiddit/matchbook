// Benchmark harness: per-op latency percentiles + throughput for the
// matching engine under the shared random order-flow workload, selectable
// across book generations:
//   --book map     v1: std::map levels + std::deque FIFOs
//   --book ladder  v2: array price-ladder, heap nodes, std::unordered_map ids
//   --book pooled  v3: ladder + object pool + open-addressing id-map (default)
// A global operator new/delete counter reports allocations inside the timed
// loop — the v3 zero-alloc claim is measured, not asserted.
// See METHODOLOGY.md. Numbers on macOS/arm64 are indicative only.

#include "engine.hpp"
#include "opgen.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

using namespace matchbook;
using Clock = std::chrono::steady_clock;

// ------------------------------------------------------ allocation counting

namespace {
std::atomic<std::uint64_t> g_alloc_count{0};
}

void* operator new(std::size_t size) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size)) return p;
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) {
    g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size)) return p;
    throw std::bad_alloc{};
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// --------------------------------------------------------------- harness

namespace {

struct CountingHandler {
    std::uint64_t accepts = 0;
    std::uint64_t fills = 0;
    std::uint64_t cancels = 0;
    std::uint64_t rejects = 0;
    std::uint64_t filled_qty = 0;

    void on_accept(const Order&) { ++accepts; }
    void on_fill(const Fill& f) {
        ++fills;
        filled_qty += f.qty;
    }
    void on_cancel(OrderId) { ++cancels; }
    void on_reject(OrderId, RejectReason) { ++rejects; }
};

std::uint64_t percentile(const std::vector<std::uint64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    const auto idx = static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1));
    return sorted[idx];
}

std::uint64_t clock_overhead_ns() {
    std::vector<std::uint64_t> deltas(1000);
    for (auto& d : deltas) {
        const auto t0 = Clock::now();
        const auto t1 = Clock::now();
        d = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
    std::sort(deltas.begin(), deltas.end());
    return deltas[deltas.size() / 2];
}

const char* kind_name(gen::Op::Kind k) {
    switch (k) {
    case gen::Op::Kind::Limit: return "limit";
    case gen::Op::Kind::Market: return "market";
    case gen::Op::Kind::Cancel: return "cancel";
    case gen::Op::Kind::Replace: return "replace";
    }
    return "?";
}

void report(const char* label, std::vector<std::uint64_t>& samples) {
    std::sort(samples.begin(), samples.end());
    std::printf("%-8s n=%9zu  p50=%6llu ns  p99=%6llu ns  p99.9=%7llu ns  max=%9llu ns\n",
                label, samples.size(),
                static_cast<unsigned long long>(percentile(samples, 0.50)),
                static_cast<unsigned long long>(percentile(samples, 0.99)),
                static_cast<unsigned long long>(percentile(samples, 0.999)),
                static_cast<unsigned long long>(samples.back()));
}

template <typename Engine>
void apply(Engine& engine, const gen::Op& op) {
    switch (op.kind) {
    case gen::Op::Kind::Limit: engine.submit_limit(op.id, op.side, op.price, op.qty); break;
    case gen::Op::Kind::Market: engine.submit_market(op.id, op.side, op.qty); break;
    case gen::Op::Kind::Cancel: engine.cancel(op.id); break;
    case gen::Op::Kind::Replace: engine.replace(op.id, op.price, op.qty); break;
    }
}

template <typename Book>
void run(const char* label, std::uint64_t n_ops, std::uint64_t warmup, std::uint64_t seed) {
    CountingHandler handler;
    MatchingEngine<Book, CountingHandler> engine{handler};
    gen::OpGenerator generator{seed};

    for (std::uint64_t i = 0; i < warmup; ++i) apply(engine, generator.next());

    std::vector<gen::Op> ops(n_ops);
    for (auto& op : ops) op = generator.next();

    std::vector<std::uint64_t> all;
    all.reserve(n_ops);
    std::vector<std::uint64_t> by_kind[4];
    for (auto& k : by_kind) k.reserve(n_ops);

    const std::uint64_t allocs_before = g_alloc_count.load();
    const auto wall_start = Clock::now();
    for (const auto& op : ops) {
        const auto t0 = Clock::now();
        apply(engine, op);
        const auto t1 = Clock::now();
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        all.push_back(ns);
        by_kind[static_cast<std::size_t>(op.kind)].push_back(ns);
    }
    const auto wall_end = Clock::now();
    const std::uint64_t allocs_during = g_alloc_count.load() - allocs_before;

    const double wall_s = std::chrono::duration<double>(wall_end - wall_start).count();

    std::printf("matchbook bench (%s)\n", label);
    std::printf("ops=%llu warmup=%llu seed=%llu\n",
                static_cast<unsigned long long>(n_ops),
                static_cast<unsigned long long>(warmup),
                static_cast<unsigned long long>(seed));
    std::printf("clock overhead (median of paired now() calls): ~%llu ns — included in every sample\n",
                static_cast<unsigned long long>(clock_overhead_ns()));
    report("overall", all);
    for (std::size_t k = 0; k < 4; ++k) {
        report(kind_name(static_cast<gen::Op::Kind>(k)), by_kind[k]);
    }
    std::printf("throughput (incl. timing overhead): %.0f ops/s\n",
                static_cast<double>(n_ops) / wall_s);
    std::printf("heap allocations inside timed loop: %llu\n",
                static_cast<unsigned long long>(allocs_during));
    std::printf("events: accepts=%llu fills=%llu cancels=%llu rejects=%llu filled_qty=%llu\n",
                static_cast<unsigned long long>(handler.accepts),
                static_cast<unsigned long long>(handler.fills),
                static_cast<unsigned long long>(handler.cancels),
                static_cast<unsigned long long>(handler.rejects),
                static_cast<unsigned long long>(handler.filled_qty));
    std::printf("end book: orders=%zu\n", engine.book().order_count());
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t n_ops = 1'000'000;
    std::uint64_t warmup = 100'000;
    std::uint64_t seed = 42;
    std::string book = "pooled";
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        const std::string val = argv[i + 1];
        if (flag == "--ops") n_ops = std::strtoull(val.c_str(), nullptr, 10);
        else if (flag == "--warmup") warmup = std::strtoull(val.c_str(), nullptr, 10);
        else if (flag == "--seed") seed = std::strtoull(val.c_str(), nullptr, 10);
        else if (flag == "--book") book = val;
    }

    if (book == "map") {
        run<MapBook>("v1 MapBook: std::map + std::deque", n_ops, warmup, seed);
    } else if (book == "ladder") {
        run<LadderBookHeap>("v2 LadderBookHeap: array ladder + heap nodes + unordered_map",
                            n_ops, warmup, seed);
    } else if (book == "pooled") {
        run<IntrusiveLadderBook>("v3 IntrusiveLadderBook: ladder + pool + open-addressing idmap",
                                 n_ops, warmup, seed);
    } else {
        std::fprintf(stderr, "unknown --book '%s' (map|ladder|pooled)\n", book.c_str());
        return 1;
    }
    return 0;
}
