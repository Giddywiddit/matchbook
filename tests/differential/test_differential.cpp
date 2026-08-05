#include "engine.hpp"
#include "opgen.hpp"
#include "reference_book.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <string>
#include <vector>

using namespace matchbook;

namespace {

// Compact event record for stream comparison.
struct Ev {
    enum class Type : std::uint8_t { Accept, Fill, Cancel, Reject } type;
    OrderId a{};   // order id / taker id
    OrderId b{};   // maker id (fills only)
    Price price{}; // accept price / fill price
    Quantity qty{};
    std::uint8_t extra{}; // side (accept) / reason (reject)

    bool operator==(const Ev&) const = default;
};

struct StreamRecorder {
    std::vector<Ev> events;

    void on_accept(const Order& o) {
        events.push_back({Ev::Type::Accept, o.id, 0, o.price, o.qty,
                          static_cast<std::uint8_t>(o.side)});
    }
    void on_fill(const Fill& f) {
        events.push_back({Ev::Type::Fill, f.taker_id, f.maker_id, f.price, f.qty, 0});
    }
    void on_cancel(OrderId id) { events.push_back({Ev::Type::Cancel, id, 0, 0, 0, 0}); }
    void on_reject(OrderId id, RejectReason r) {
        events.push_back({Ev::Type::Reject, id, 0, 0, 0, static_cast<std::uint8_t>(r)});
    }
};

std::uint64_t ops_from_env(std::uint64_t fallback) {
    if (const char* v = std::getenv("MATCHBOOK_DIFF_OPS")) {
        return std::stoull(v);
    }
    return fallback;
}

template <typename Engine>
void apply(Engine& eng, const gen::Op& op) {
    using K = gen::Op::Kind;
    switch (op.kind) {
    case K::Limit: eng.submit_limit(op.id, op.side, op.price, op.qty); break;
    case K::Market: eng.submit_market(op.id, op.side, op.qty); break;
    case K::Cancel: eng.cancel(op.id); break;
    case K::Replace: eng.replace(op.id, op.price, op.qty); break;
    }
}

template <typename Book>
void run_differential(std::uint64_t seed, std::uint64_t n_ops) {
    StreamRecorder fast_rec;
    StreamRecorder ref_rec;
    MatchingEngine<Book, StreamRecorder> fast{fast_rec};
    ReferenceEngine<StreamRecorder> ref{ref_rec};
    gen::OpGenerator generator{seed};

    for (std::uint64_t i = 0; i < n_ops; ++i) {
        const gen::Op op = generator.next();
        apply(fast, op);
        apply(ref, op);

        if (fast_rec.events != ref_rec.events) {
            CAPTURE(seed, i, static_cast<int>(op.kind), op.id, op.price, op.qty,
                    fast_rec.events.size(), ref_rec.events.size());
            REQUIRE(fast_rec.events == ref_rec.events); // fails with context
        }
        fast_rec.events.clear();
        ref_rec.events.clear();

        if (i % 16384 == 0) {
            REQUIRE(fast.book().order_count() == ref.order_count());
            REQUIRE(fast.book().best_bid() == ref.best_bid());
            REQUIRE(fast.book().best_ask() == ref.best_ask());
            // Invariant: book never crossed.
            const auto bid = fast.book().best_bid();
            const auto ask = fast.book().best_ask();
            if (bid && ask) REQUIRE(*bid < *ask);
        }
    }

    // End state.
    REQUIRE(fast.book().order_count() == ref.order_count());
    REQUIRE(fast.book().best_bid() == ref.best_bid());
    REQUIRE(fast.book().best_ask() == ref.best_ask());
}

} // namespace

TEST_CASE("differential: MapBook (v1) == reference over random op storms") {
    const std::uint64_t n_ops = ops_from_env(100'000);
    for (std::uint64_t seed : {1ULL, 7ULL, 42ULL}) {
        run_differential<MapBook>(seed, n_ops);
    }
}

TEST_CASE("differential: LadderBookHeap (v2) == reference over random op storms") {
    const std::uint64_t n_ops = ops_from_env(100'000);
    for (std::uint64_t seed : {1ULL, 7ULL, 42ULL}) {
        run_differential<LadderBookHeap>(seed, n_ops);
    }
}

TEST_CASE("differential: IntrusiveLadderBook (v3) == reference over random op storms") {
    const std::uint64_t n_ops = ops_from_env(100'000);
    for (std::uint64_t seed : {1ULL, 7ULL, 42ULL}) {
        run_differential<IntrusiveLadderBook>(seed, n_ops);
    }
}
