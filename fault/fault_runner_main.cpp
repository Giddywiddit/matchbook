// fault_runner: executes the FIS-modeled fault-experiment suite against a
// replay (real ITCH data when available, generated flow otherwise) and
// prints a resilience report. Exit code 0 iff every experiment passes.
//
//   fault_runner [--itch data/FILE.gz --symbol AAPL] [--ops N] [--slo NS]
//                [--only ACTION]

#include "experiment.hpp"
#include "itch_ops.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace matchbook;
using namespace matchbook::fault;

namespace {

std::vector<gen::Op> generated_stream(std::uint64_t n) {
    gen::OpGenerator g{42};
    std::vector<gen::Op> ops(n);
    for (auto& op : ops) op = g.next();
    return ops;
}

// The standard suite: every action, sized relative to the stream.
std::vector<Experiment> standard_suite(std::uint64_t n, std::uint64_t slo_ns) {
    const std::uint64_t start = n / 4;
    const std::uint64_t window = n / 4;
    return {
        {"latency-injection", {ActionKind::InjectLatency, start, window, 20'000}, slo_ns, 1},
        {"drop-1-in-5", {ActionKind::DropMessage, start, window, 5}, slo_ns, 2},
        {"reorder-window-32", {ActionKind::ReorderMessages, start, window, 32}, slo_ns, 3},
        {"duplicate-1-in-5", {ActionKind::DuplicateMessage, start, window, 5}, slo_ns, 4},
        {"feed-gap-10pct", {ActionKind::FeedGap, start, window, n / 10}, slo_ns, 5},
        {"sequence-reset", {ActionKind::SequenceReset, start, window, n / 8}, slo_ns, 6},
        {"clock-skew-1ms", {ActionKind::ClockSkew, start, window, 1'000'000}, slo_ns, 7},
        {"cancel-storm", {ActionKind::CancelStorm, start, window, n / 10}, slo_ns, 8},
        {"malformed-1-in-10", {ActionKind::MalformedMessage, start, window, 10}, slo_ns, 9},
    };
}

void print_report(const Report& r) {
    std::printf("%-20s action=%-18s target=%-16s %s\n", r.name.c_str(), r.action.c_str(),
                r.target.c_str(), r.passed() ? "PASS" : "FAIL");
    std::printf("    delivered=%llu dropped=%llu duped=%llu reordered=%llu gap=%llu "
                "replayed=%llu malformed=%llu storm_cancels=%llu rejects=%llu\n",
                (unsigned long long)r.ops_delivered, (unsigned long long)r.ops_dropped,
                (unsigned long long)r.ops_duplicated, (unsigned long long)r.ops_reordered,
                (unsigned long long)r.ops_skipped_gap, (unsigned long long)r.ops_replayed_reset,
                (unsigned long long)r.malformed_injected, (unsigned long long)r.cancels_injected,
                (unsigned long long)r.rejects_seen);
    std::printf("    slo=%llu ns: %s", (unsigned long long)r.slo_limit_ns,
                r.slo_tripped ? "TRIPPED" : "held");
    if (r.slo_tripped) {
        std::printf(" at op %llu (worst in-fault p99=%llu ns); fault halted; %s",
                    (unsigned long long)r.slo_trip_op, (unsigned long long)r.p99_during_fault,
                    r.recovered ? "RECOVERED" : "did NOT recover");
        if (r.recovered) std::printf(" after %llu ops", (unsigned long long)r.recovery_ops);
    }
    std::printf("; end p99=%llu ns\n", (unsigned long long)r.p99_at_end);
    std::printf("    invariants: %s%s%s | end book: orders=%llu state_hash=%016llx\n",
                r.invariant_tripped ? "VIOLATED (" : "intact",
                r.invariant_tripped ? r.invariant_reason.c_str() : "",
                r.invariant_tripped ? ")" : "", (unsigned long long)r.final_order_count,
                (unsigned long long)r.final_state_hash);
}

} // namespace

int main(int argc, char** argv) {
    std::string itch_path;
    std::string symbol = "AAPL";
    std::string only;
    std::uint64_t n_ops = 500'000;
    std::uint64_t slo_ns = 50'000; // generous default for CI runners; see docs
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--itch") == 0) itch_path = argv[i + 1];
        else if (std::strcmp(argv[i], "--symbol") == 0) symbol = argv[i + 1];
        else if (std::strcmp(argv[i], "--ops") == 0) n_ops = std::strtoull(argv[i + 1], nullptr, 10);
        else if (std::strcmp(argv[i], "--slo") == 0) slo_ns = std::strtoull(argv[i + 1], nullptr, 10);
        else if (std::strcmp(argv[i], "--only") == 0) only = argv[i + 1];
    }

    std::vector<gen::Op> stream;
    if (!itch_path.empty()) {
        stream = load_itch_ops(itch_path, symbol, n_ops);
        if (stream.empty()) {
            std::fprintf(stderr, "could not load ops from %s\n", itch_path.c_str());
            return 2;
        }
        std::printf("replay source: %s (%s), %zu real ops\n\n", itch_path.c_str(),
                    symbol.c_str(), stream.size());
    } else {
        stream = generated_stream(n_ops);
        std::printf("replay source: generated flow (seed 42), %zu ops\n\n", stream.size());
    }

    ExperimentRunner<> runner;
    bool all_passed = true;
    int ran = 0;
    for (const Experiment& exp : standard_suite(stream.size(), slo_ns)) {
        if (!only.empty() && exp.name.find(only) == std::string::npos &&
            std::string(to_string(exp.action.kind)) != only) {
            continue;
        }
        const Report r = runner.run(exp, stream);
        print_report(r);
        all_passed = all_passed && r.passed();
        ++ran;
    }
    if (ran == 0) {
        std::fprintf(stderr, "no experiment matched --only '%s'\n", only.c_str());
        return 2;
    }
    std::printf("\nresilience suite: %s (%d experiments)\n",
                all_passed ? "ALL PASSED" : "FAILURES", ran);
    return all_passed ? 0 : 1;
}
