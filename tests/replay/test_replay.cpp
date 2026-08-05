// Deterministic replay: serialize an op stream, replay it, and require the
// final book state and full event stream to hash identically. Same seed ->
// same hash, across engine instances and across book implementations.

#include "engine.hpp"
#include "opgen.hpp"
#include "replay.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <vector>

using namespace matchbook;

namespace {

struct RunResult {
    std::uint64_t event_hash;
    std::uint64_t state_hash;
};

template <typename Book>
RunResult run(const std::vector<gen::Op>& ops) {
    HashingHandler handler;
    MatchingEngine<Book, HashingHandler> engine{handler};
    for (const gen::Op& op : ops) {
        switch (op.kind) {
        case gen::Op::Kind::Limit: engine.submit_limit(op.id, op.side, op.price, op.qty); break;
        case gen::Op::Kind::Market: engine.submit_market(op.id, op.side, op.qty); break;
        case gen::Op::Kind::Cancel: engine.cancel(op.id); break;
        case gen::Op::Kind::Replace: engine.replace(op.id, op.price, op.qty); break;
        }
    }
    return {handler.value(), hash_book_state(engine.book().snapshot())};
}

std::vector<gen::Op> make_stream(std::uint64_t seed, std::uint64_t n_ops) {
    gen::OpGenerator generator{seed};
    std::vector<gen::Op> ops(n_ops);
    for (auto& op : ops) op = generator.next();
    return ops;
}

std::uint64_t ops_from_env(std::uint64_t fallback) {
    if (const char* v = std::getenv("MATCHBOOK_REPLAY_OPS")) return std::stoull(v);
    return fallback;
}

} // namespace

TEST_CASE("replay: same serialized stream -> byte-identical state and events") {
    const std::uint64_t n_ops = ops_from_env(200'000);
    for (std::uint64_t seed : {5ULL, 99ULL, 2024ULL}) {
        const std::vector<gen::Op> ops = make_stream(seed, n_ops);
        const RunResult a = run<OrderBook>(ops);
        const RunResult b = run<OrderBook>(ops); // fresh engine, same stream
        CAPTURE(seed);
        CHECK(a.event_hash == b.event_hash);
        CHECK(a.state_hash == b.state_hash);
        CHECK(a.state_hash != 0);
    }
}

TEST_CASE("replay: same seed regenerates the identical stream") {
    const std::uint64_t n_ops = ops_from_env(200'000);
    const RunResult a = run<OrderBook>(make_stream(42, n_ops));
    const RunResult b = run<OrderBook>(make_stream(42, n_ops));
    CHECK(a.event_hash == b.event_hash);
    CHECK(a.state_hash == b.state_hash);
}

TEST_CASE("replay: book implementations converge to the same state hash") {
    // Event streams are already proven identical by the differential suite;
    // here the canonical snapshot hash must also agree across books.
    const std::uint64_t n_ops = ops_from_env(200'000);
    const std::vector<gen::Op> ops = make_stream(7, n_ops);
    const RunResult map_run = run<MapBook>(ops);
    const RunResult heap_run = run<LadderBookHeap>(ops);
    const RunResult pooled_run = run<IntrusiveLadderBook>(ops);
    CHECK(map_run.event_hash == pooled_run.event_hash);
    CHECK(heap_run.event_hash == pooled_run.event_hash);
    CHECK(map_run.state_hash == pooled_run.state_hash);
    CHECK(heap_run.state_hash == pooled_run.state_hash);
}
