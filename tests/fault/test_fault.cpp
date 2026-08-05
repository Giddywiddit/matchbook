// Fault-harness smoke tests: a subset of the FIS-modeled experiment suite
// run on generated flow. Full suite (incl. real-data replay) runs via the
// fault_runner CLI; these keep every fault path exercised under CI +
// sanitizers.

#include "../../fault/experiment.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace matchbook;
using namespace matchbook::fault;

namespace {

std::vector<gen::Op> stream(std::uint64_t n) {
    gen::OpGenerator g{42};
    std::vector<gen::Op> ops(n);
    for (auto& op : ops) op = g.next();
    return ops;
}

} // namespace

TEST_CASE("fault: gateway faults never corrupt the book") {
    const auto ops = stream(60'000);
    ExperimentRunner<> runner;
    for (ActionKind kind : {ActionKind::DropMessage, ActionKind::DuplicateMessage,
                            ActionKind::ReorderMessages, ActionKind::CancelStorm,
                            ActionKind::MalformedMessage}) {
        Experiment exp{to_string(kind), {kind, 15'000, 15'000, kind == ActionKind::ReorderMessages ? 32ULL : kind == ActionKind::CancelStorm ? 5'000ULL : 5ULL},
                       /*slo=*/1'000'000, /*seed=*/7};
        const Report r = runner.run(exp, ops);
        CAPTURE(r.action, r.invariant_reason);
        CHECK(r.completed);
        CHECK_FALSE(r.invariant_tripped);
        CHECK(r.passed());
    }
}

TEST_CASE("fault: feed faults (gap, sequence reset) never corrupt the book") {
    const auto ops = stream(60'000);
    ExperimentRunner<> runner;
    for (ActionKind kind : {ActionKind::FeedGap, ActionKind::SequenceReset}) {
        Experiment exp{to_string(kind), {kind, 15'000, 15'000, kind == ActionKind::FeedGap ? 6'000ULL : 5'000ULL},
                       1'000'000, 7};
        const Report r = runner.run(exp, ops);
        CAPTURE(r.action, r.invariant_reason);
        CHECK(r.completed);
        CHECK_FALSE(r.invariant_tripped);
        CHECK(r.passed());
    }
}

TEST_CASE("fault: latency injection trips the SLO stop-condition, then recovers") {
    const auto ops = stream(60'000);
    ExperimentRunner<> runner;
    // 100us stall per op vs a 20us SLO: the stop-condition MUST fire, the
    // fault halts (FIS semantics), and the rolling p99 must come back under
    // the SLO — that is the documented failure mode + recovery.
    Experiment exp{"latency-injection", {ActionKind::InjectLatency, 15'000, 30'000, 100'000},
                   /*slo=*/20'000, /*seed=*/7};
    const Report r = runner.run(exp, ops);
    CHECK(r.completed);
    CHECK_FALSE(r.invariant_tripped);
    CHECK(r.slo_tripped);
    CHECK(r.recovered);
    CHECK(r.passed());
}

TEST_CASE("fault: clock skew corrupts monitoring but not the book") {
    const auto ops = stream(60'000);
    ExperimentRunner<> runner;
    Experiment exp{"clock-skew", {ActionKind::ClockSkew, 15'000, 15'000, 1'000'000},
                   /*slo=*/20'000, /*seed=*/7};
    const Report r = runner.run(exp, ops);
    CHECK(r.completed);
    CHECK_FALSE(r.invariant_tripped);
    // Skewed samples exceed the SLO -> stop-condition fires (correct monitor
    // behaviour); once the skew window ends the monitor must recover.
    CHECK(r.slo_tripped);
    CHECK(r.recovered);
    CHECK(r.passed());
}

TEST_CASE("fault: identical experiment -> identical final state hash") {
    const auto ops = stream(60'000);
    ExperimentRunner<> runner;
    Experiment exp{"drop", {ActionKind::DropMessage, 15'000, 15'000, 5}, 1'000'000, 7};
    const Report a = runner.run(exp, ops);
    const Report b = runner.run(exp, ops);
    CHECK(a.final_state_hash == b.final_state_hash);
    CHECK(a.ops_dropped == b.ops_dropped);
}
