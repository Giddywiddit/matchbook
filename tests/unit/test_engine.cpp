#include "engine.hpp"

#include <catch2/catch_test_macros.hpp>

#include <variant>
#include <vector>

using namespace matchbook;

namespace {

struct Accept {
    Order order;
};
struct Cancelled {
    OrderId id;
};
struct Rejected {
    OrderId id;
    RejectReason reason;
};

// Records every engine event in arrival order.
struct Recorder {
    std::vector<Fill> fills;
    std::vector<std::variant<Accept, Fill, Cancelled, Rejected>> events;

    void on_accept(const Order& o) { events.emplace_back(Accept{o}); }
    void on_fill(const Fill& f) {
        fills.push_back(f);
        events.emplace_back(f);
    }
    void on_cancel(OrderId id) { events.emplace_back(Cancelled{id}); }
    void on_reject(OrderId id, RejectReason r) { events.emplace_back(Rejected{id, r}); }

    [[nodiscard]] const Rejected* last_reject() const {
        for (auto it = events.rbegin(); it != events.rend(); ++it) {
            if (const auto* r = std::get_if<Rejected>(&*it)) return r;
        }
        return nullptr;
    }
};

using Engine = MatchingEngine<OrderBook, Recorder>;

struct Fixture {
    Recorder rec;
    Engine eng{rec};
};

} // namespace

// ---------------------------------------------------------------- limit rest

TEST_CASE_METHOD(Fixture, "limit order on empty book rests, no fills") {
    eng.submit_limit(1, Side::Buy, 100, 10);
    CHECK(rec.fills.empty());
    CHECK(eng.book().best_bid() == 100);
    CHECK(eng.book().order_count() == 1);
}

TEST_CASE_METHOD(Fixture, "non-crossing limits rest on both sides") {
    eng.submit_limit(1, Side::Buy, 99, 10);
    eng.submit_limit(2, Side::Sell, 101, 10);
    CHECK(rec.fills.empty());
    CHECK(eng.book().best_bid() == 99);
    CHECK(eng.book().best_ask() == 101);
}

// ------------------------------------------------------- price-time priority

TEST_CASE_METHOD(Fixture, "aggressive limit fills best opposite price first") {
    eng.submit_limit(1, Side::Sell, 102, 10);
    eng.submit_limit(2, Side::Sell, 101, 10); // better ask
    eng.submit_limit(3, Side::Buy, 102, 15);  // crosses both

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 2); // best price (101) first
    CHECK(rec.fills[0].price == 101);
    CHECK(rec.fills[0].qty == 10);
    CHECK(rec.fills[1].maker_id == 1);
    CHECK(rec.fills[1].price == 102);
    CHECK(rec.fills[1].qty == 5);
    CHECK(eng.book().order_count() == 1); // maker 1's remainder (5 @ 102)
}

TEST_CASE_METHOD(Fixture, "FIFO within a price level") {
    eng.submit_limit(1, Side::Sell, 100, 5);
    eng.submit_limit(2, Side::Sell, 100, 5); // same price, later
    eng.submit_limit(3, Side::Buy, 100, 6);

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 1); // oldest first
    CHECK(rec.fills[0].qty == 5);
    CHECK(rec.fills[1].maker_id == 2);
    CHECK(rec.fills[1].qty == 1);
}

TEST_CASE_METHOD(Fixture, "fills execute at maker price") {
    eng.submit_limit(1, Side::Sell, 100, 10);
    eng.submit_limit(2, Side::Buy, 105, 10); // willing to pay 105
    REQUIRE(rec.fills.size() == 1);
    CHECK(rec.fills[0].price == 100); // trades at resting price
}

TEST_CASE_METHOD(Fixture, "limit buy remainder rests at its own price") {
    eng.submit_limit(1, Side::Sell, 100, 4);
    eng.submit_limit(2, Side::Buy, 103, 10);
    REQUIRE(rec.fills.size() == 1);
    CHECK(eng.book().best_bid() == 103);
    CHECK(eng.book().best_ask() == std::nullopt);
    auto rest = eng.book().get(2);
    REQUIRE(rest.has_value());
    CHECK(rest->qty == 6);
}

TEST_CASE_METHOD(Fixture, "symmetric: limit sell fills bids >= P, highest first") {
    eng.submit_limit(1, Side::Buy, 100, 10);
    eng.submit_limit(2, Side::Buy, 101, 10);
    eng.submit_limit(3, Side::Sell, 100, 15);

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 2); // best bid (101) first
    CHECK(rec.fills[0].price == 101);
    CHECK(rec.fills[1].maker_id == 1);
    CHECK(rec.fills[1].price == 100);
    CHECK(rec.fills[1].qty == 5);
}

// -------------------------------------------------------------------- market

TEST_CASE_METHOD(Fixture, "market order sweeps multiple levels") {
    eng.submit_limit(1, Side::Sell, 100, 5);
    eng.submit_limit(2, Side::Sell, 101, 5);
    eng.submit_market(3, Side::Buy, 8);

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 1);
    CHECK(rec.fills[0].qty == 5);
    CHECK(rec.fills[1].maker_id == 2);
    CHECK(rec.fills[1].qty == 3);
}

TEST_CASE_METHOD(Fixture, "market order never rests (IOC), even unfilled") {
    eng.submit_limit(1, Side::Sell, 100, 5);
    eng.submit_market(2, Side::Buy, 50); // demands more than the book has
    REQUIRE(rec.fills.size() == 1);
    CHECK(rec.fills[0].qty == 5);
    CHECK(eng.book().order_count() == 0); // remainder discarded
}

TEST_CASE_METHOD(Fixture, "market order on empty book does nothing") {
    eng.submit_market(1, Side::Buy, 10);
    CHECK(rec.fills.empty());
    CHECK(eng.book().order_count() == 0);
}

// -------------------------------------------------------------------- cancel

TEST_CASE_METHOD(Fixture, "cancel removes a resting order") {
    eng.submit_limit(1, Side::Buy, 100, 10);
    eng.cancel(1);
    CHECK(eng.book().order_count() == 0);
    CHECK(eng.book().best_bid() == std::nullopt);
}

TEST_CASE_METHOD(Fixture, "cancelled order does not trade") {
    eng.submit_limit(1, Side::Sell, 100, 10);
    eng.cancel(1);
    eng.submit_limit(2, Side::Buy, 100, 10);
    CHECK(rec.fills.empty());
    CHECK(eng.book().best_bid() == 100); // buyer rests instead
}

TEST_CASE_METHOD(Fixture, "cancel of unknown id is rejected") {
    eng.cancel(42);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->id == 42);
    CHECK(r->reason == RejectReason::UnknownOrder);
}

TEST_CASE_METHOD(Fixture, "cancel of a fully filled id is rejected") {
    eng.submit_limit(1, Side::Sell, 100, 5);
    eng.submit_limit(2, Side::Buy, 100, 5); // fills order 1 completely
    eng.cancel(1);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->reason == RejectReason::UnknownOrder);
}

// ------------------------------------------------------------------- replace

TEST_CASE_METHOD(Fixture, "replace with price change loses time priority") {
    eng.submit_limit(1, Side::Sell, 100, 10);
    eng.submit_limit(2, Side::Sell, 101, 10);
    eng.replace(1, 101, 10); // moves to 101: behind order 2 now
    eng.submit_limit(3, Side::Buy, 101, 25);

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 2); // 2 was at 101 first
    CHECK(rec.fills[1].maker_id == 1);
}

TEST_CASE_METHOD(Fixture, "replace with price change can cross immediately") {
    eng.submit_limit(1, Side::Sell, 105, 10);
    eng.submit_limit(2, Side::Buy, 100, 10);
    eng.replace(1, 100, 10); // now marketable against order 2
    REQUIRE(rec.fills.size() == 1);
    CHECK(rec.fills[0].taker_id == 1);
    CHECK(rec.fills[0].maker_id == 2);
    CHECK(rec.fills[0].price == 100);
}

TEST_CASE_METHOD(Fixture, "replace quantity decrease keeps priority") {
    eng.submit_limit(1, Side::Sell, 100, 10);
    eng.submit_limit(2, Side::Sell, 100, 10);
    eng.replace(1, 100, 4); // down-size in place
    eng.submit_limit(3, Side::Buy, 100, 5);

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 1); // still first in the queue
    CHECK(rec.fills[0].qty == 4);
    CHECK(rec.fills[1].maker_id == 2);
    CHECK(rec.fills[1].qty == 1);
}

TEST_CASE_METHOD(Fixture, "replace quantity increase loses priority (level tail)") {
    eng.submit_limit(1, Side::Sell, 100, 10);
    eng.submit_limit(2, Side::Sell, 100, 10);
    eng.replace(1, 100, 20); // re-queued behind order 2
    eng.submit_limit(3, Side::Buy, 100, 15);

    REQUIRE(rec.fills.size() == 2);
    CHECK(rec.fills[0].maker_id == 2); // 2 now has priority
    CHECK(rec.fills[0].qty == 10);
    CHECK(rec.fills[1].maker_id == 1);
    CHECK(rec.fills[1].qty == 5);
}

TEST_CASE_METHOD(Fixture, "replace of unknown id is rejected") {
    eng.replace(7, 100, 10);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->reason == RejectReason::UnknownOrder);
}

TEST_CASE_METHOD(Fixture, "replace to zero quantity is rejected") {
    eng.submit_limit(1, Side::Buy, 100, 10);
    eng.replace(1, 100, 0);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->reason == RejectReason::ZeroQuantity);
    CHECK(eng.book().order_count() == 1); // untouched
}

// ---------------------------------------------------------------- edge cases

TEST_CASE_METHOD(Fixture, "zero quantity limit is rejected") {
    eng.submit_limit(1, Side::Buy, 100, 0);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->reason == RejectReason::ZeroQuantity);
    CHECK(eng.book().order_count() == 0);
}

TEST_CASE_METHOD(Fixture, "oversized quantity is rejected") {
    eng.submit_limit(1, Side::Buy, 100, kMaxQuantity + 1);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->reason == RejectReason::QuantityTooLarge);
}

TEST_CASE_METHOD(Fixture, "duplicate live id is rejected") {
    eng.submit_limit(1, Side::Buy, 100, 10);
    eng.submit_limit(1, Side::Sell, 200, 10);
    const auto* r = rec.last_reject();
    REQUIRE(r != nullptr);
    CHECK(r->reason == RejectReason::DuplicateId);
    CHECK(eng.book().order_count() == 1); // only the original
}

TEST_CASE_METHOD(Fixture, "self-trade is permitted (documented MVP policy)") {
    // No participant identity in the MVP: an id crossing its own book side's
    // counterpart trades normally.
    eng.submit_limit(1, Side::Sell, 100, 10);
    eng.submit_limit(2, Side::Buy, 100, 10);
    CHECK(rec.fills.size() == 1);
}

TEST_CASE_METHOD(Fixture, "book never crossed after a mixed sequence") {
    eng.submit_limit(1, Side::Buy, 100, 10);
    eng.submit_limit(2, Side::Sell, 101, 10);
    eng.submit_limit(3, Side::Buy, 101, 5); // takes half of 2
    eng.replace(2, 99, 5);                  // crosses into bid 1
    auto bid = eng.book().best_bid();
    auto ask = eng.book().best_ask();
    if (bid && ask) CHECK(*bid < *ask);
}

TEST_CASE_METHOD(Fixture, "quantity conservation across fills") {
    eng.submit_limit(1, Side::Sell, 100, 7);
    eng.submit_limit(2, Side::Sell, 100, 3);
    eng.submit_market(3, Side::Buy, 10);
    Quantity total = 0;
    for (const auto& f : rec.fills) total += f.qty;
    CHECK(total == 10);
    CHECK(eng.book().order_count() == 0);
}
