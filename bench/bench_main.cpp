// Benchmark harness v1: per-op latency percentiles + throughput for the
// matching engine under the shared random order-flow workload.
// See METHODOLOGY.md. Numbers on macOS/arm64 are indicative only.

#include "engine.hpp"
#include "opgen.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace matchbook;
using Clock = std::chrono::steady_clock;

namespace {

// Consumes events with near-zero work; volatile sink defeats dead-code elim.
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

struct KindStats {
    std::vector<std::uint64_t> samples;
};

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

} // namespace

int main(int argc, char** argv) {
    std::uint64_t n_ops = 1'000'000;
    std::uint64_t warmup = 100'000;
    std::uint64_t seed = 42;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        const std::uint64_t val = std::strtoull(argv[i + 1], nullptr, 10);
        if (flag == "--ops") n_ops = val;
        else if (flag == "--warmup") warmup = val;
        else if (flag == "--seed") seed = val;
    }

    CountingHandler handler;
    MatchingEngine<OrderBook, CountingHandler> engine{handler};
    gen::OpGenerator generator{seed};

    // Warmup: build book depth, warm caches; not measured.
    for (std::uint64_t i = 0; i < warmup; ++i) {
        const gen::Op op = generator.next();
        switch (op.kind) {
        case gen::Op::Kind::Limit: engine.submit_limit(op.id, op.side, op.price, op.qty); break;
        case gen::Op::Kind::Market: engine.submit_market(op.id, op.side, op.qty); break;
        case gen::Op::Kind::Cancel: engine.cancel(op.id); break;
        case gen::Op::Kind::Replace: engine.replace(op.id, op.price, op.qty); break;
        }
    }

    std::vector<std::uint64_t> all;
    all.reserve(n_ops);
    KindStats by_kind[4];
    for (auto& k : by_kind) k.samples.reserve(n_ops);

    // Pre-generate ops so generator cost is outside the timed window.
    std::vector<gen::Op> ops(n_ops);
    for (auto& op : ops) op = generator.next();

    const auto wall_start = Clock::now();
    for (const auto& op : ops) {
        const auto t0 = Clock::now();
        switch (op.kind) {
        case gen::Op::Kind::Limit: engine.submit_limit(op.id, op.side, op.price, op.qty); break;
        case gen::Op::Kind::Market: engine.submit_market(op.id, op.side, op.qty); break;
        case gen::Op::Kind::Cancel: engine.cancel(op.id); break;
        case gen::Op::Kind::Replace: engine.replace(op.id, op.price, op.qty); break;
        }
        const auto t1 = Clock::now();
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        all.push_back(ns);
        by_kind[static_cast<std::size_t>(op.kind)].samples.push_back(ns);
    }
    const auto wall_end = Clock::now();

    const double wall_s =
        std::chrono::duration<double>(wall_end - wall_start).count();
    const double throughput = static_cast<double>(n_ops) / wall_s;

    std::printf("matchbook bench v1 (MapBook: std::map + std::deque)\n");
    std::printf("ops=%llu warmup=%llu seed=%llu\n",
                static_cast<unsigned long long>(n_ops),
                static_cast<unsigned long long>(warmup),
                static_cast<unsigned long long>(seed));
    std::printf("clock overhead (median of paired now() calls): ~%llu ns — included in every sample\n",
                static_cast<unsigned long long>(clock_overhead_ns()));
    report("overall", all);
    for (std::size_t k = 0; k < 4; ++k) {
        report(kind_name(static_cast<gen::Op::Kind>(k)), by_kind[k].samples);
    }
    std::printf("throughput (incl. timing overhead): %.0f ops/s\n", throughput);
    std::printf("events: accepts=%llu fills=%llu cancels=%llu rejects=%llu filled_qty=%llu\n",
                static_cast<unsigned long long>(handler.accepts),
                static_cast<unsigned long long>(handler.fills),
                static_cast<unsigned long long>(handler.cancels),
                static_cast<unsigned long long>(handler.rejects),
                static_cast<unsigned long long>(handler.filled_qty));
    std::printf("end book: orders=%zu\n", engine.book().order_count());
    return 0;
}
