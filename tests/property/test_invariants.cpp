// Property tests: invariants under randomized order storms, checked on the
// production engine (v3 IntrusiveLadderBook) against a lightweight
// order-lifecycle model built from the engine's own event stream:
//   * book never crossed
//   * quantity conserved (accepted == filled + resting + cancelled/IOC-dropped)
//   * price-time priority preserved (FIFO by priority stamp within a level)
//   * no order lost or duplicated (snapshot ids == model ids exactly)
//   * every fill respects the taker's limit and executes at the maker's price

#include "engine.hpp"
#include "opgen.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <unordered_map>
#include <vector>

using namespace matchbook;

namespace {

struct RecEvent {
    enum class Type : std::uint8_t { Accept, Fill, Cancel, Reject } type;
    Order order{};      // Accept
    Fill fill{};        // Fill
    OrderId id{};       // Cancel / Reject
    RejectReason reason{};
};

struct Recorder {
    std::vector<RecEvent> events;

    void on_accept(const Order& o) { events.push_back({RecEvent::Type::Accept, o, {}, 0, {}}); }
    void on_fill(const Fill& f) { events.push_back({RecEvent::Type::Fill, {}, f, 0, {}}); }
    void on_cancel(OrderId id) { events.push_back({RecEvent::Type::Cancel, {}, {}, id, {}}); }
    void on_reject(OrderId id, RejectReason r) {
        events.push_back({RecEvent::Type::Reject, {}, {}, id, r});
    }
};

// What the model believes about one resting order.
struct Live {
    Side side{};
    Price price{};
    Quantity remaining{};
    std::uint64_t stamp{}; // monotonic priority stamp; larger = later in queue
};

struct Model {
    std::unordered_map<OrderId, Live> live;
    std::uint64_t next_stamp = 1;
    Quantity total_accepted = 0;
    Quantity total_filled = 0;   // taker side counted once (== maker side)
    Quantity total_cancelled = 0;
    Quantity total_ioc_dropped = 0;
    // Net qty removed (+) or added (-) by in-place/same-price replaces.
    std::int64_t net_inplace_removed = 0;
};

std::uint64_t ops_from_env(std::uint64_t fallback) {
    if (const char* v = std::getenv("MATCHBOOK_PROP_OPS")) return std::stoull(v);
    return fallback;
}

// Applies one op's event stream to the model, asserting per-event sanity.
void absorb(Model& m, const gen::Op& op, const std::vector<RecEvent>& events) {
    using K = gen::Op::Kind;

    if (!events.empty() && events.front().type == RecEvent::Type::Reject) {
        REQUIRE(events.size() == 1); // rejects are terminal
        return;
    }

    if (op.kind == K::Cancel) {
        REQUIRE(events.size() == 1);
        REQUIRE(events.front().type == RecEvent::Type::Cancel);
        auto it = m.live.find(op.id);
        REQUIRE(it != m.live.end());
        m.total_cancelled += it->second.remaining;
        m.live.erase(it);
        return;
    }

    if (op.kind == K::Replace && (events.empty() || events.front().type != RecEvent::Type::Cancel)) {
        // Same-price replace: no events. Distinguish by comparing quantities.
        REQUIRE(events.empty());
        auto it = m.live.find(op.id);
        REQUIRE(it != m.live.end());
        Live& l = it->second;
        if (op.qty < l.remaining) {
            m.net_inplace_removed += static_cast<std::int64_t>(l.remaining - op.qty);
            l.remaining = op.qty; // keeps stamp
        } else if (op.qty > l.remaining) {
            m.net_inplace_removed -= static_cast<std::int64_t>(op.qty - l.remaining);
            l.remaining = op.qty;
            l.stamp = m.next_stamp++; // re-queued at tail
        }
        return;
    }

    // Limit / market / price-changing replace: [Cancel]? Accept Fill*.
    std::size_t i = 0;
    if (op.kind == K::Replace) {
        REQUIRE(events[i].type == RecEvent::Type::Cancel);
        auto it = m.live.find(op.id);
        REQUIRE(it != m.live.end());
        m.total_cancelled += it->second.remaining;
        m.live.erase(it);
        ++i;
    }
    REQUIRE(i < events.size());
    REQUIRE(events[i].type == RecEvent::Type::Accept);
    const Order accepted = events[i].order;
    m.total_accepted += accepted.qty;
    ++i;

    Quantity filled = 0;
    for (; i < events.size(); ++i) {
        REQUIRE(events[i].type == RecEvent::Type::Fill);
        const Fill& f = events[i].fill;
        REQUIRE(f.qty > 0);
        REQUIRE(f.taker_id == accepted.id);
        // Fill respects the taker's limit (markets have no bound).
        if (op.kind != K::Market) {
            if (accepted.side == Side::Buy) REQUIRE(f.price <= accepted.price);
            else REQUIRE(f.price >= accepted.price);
        }
        // Fill executes at the maker's resting price and the maker exists.
        auto maker = m.live.find(f.maker_id);
        REQUIRE(maker != m.live.end());
        REQUIRE(maker->second.price == f.price);
        REQUIRE(maker->second.side == opposite(accepted.side));
        REQUIRE(maker->second.remaining >= f.qty);
        maker->second.remaining -= f.qty;
        if (maker->second.remaining == 0) m.live.erase(maker);
        filled += f.qty;
        m.total_filled += f.qty;
    }
    REQUIRE(filled <= accepted.qty);

    const Quantity remainder = accepted.qty - filled;
    if (remainder > 0) {
        if (op.kind == K::Market) {
            m.total_ioc_dropped += remainder;
        } else {
            m.live.emplace(accepted.id,
                           Live{accepted.side, accepted.price, remainder, m.next_stamp++});
        }
    }
}

template <typename Book>
void check_state(const Model& m, const Book& book) {
    // Never crossed.
    const auto bid = book.best_bid();
    const auto ask = book.best_ask();
    if (bid && ask) REQUIRE(*bid < *ask);

    // No order lost or duplicated; side/price/qty agree with the model.
    const std::vector<Order> snap = book.snapshot();
    REQUIRE(snap.size() == m.live.size());
    REQUIRE(book.order_count() == m.live.size());

    Quantity resting_total = 0;
    std::unordered_map<OrderId, bool> seen;
    for (const Order& o : snap) {
        REQUIRE_FALSE(seen[o.id]); // no duplicates
        seen[o.id] = true;
        auto it = m.live.find(o.id);
        REQUIRE(it != m.live.end()); // nothing invented
        REQUIRE(it->second.side == o.side);
        REQUIRE(it->second.price == o.price);
        REQUIRE(it->second.remaining == o.qty);
        resting_total += o.qty;
    }

    // Quantity conservation.
    Quantity model_resting = 0;
    for (const auto& [id, l] : m.live) model_resting += l.remaining;
    REQUIRE(resting_total == model_resting);
    // Quantity conservation: each fill of qty q consumes q from the taker
    // AND q from the resting maker, so filled qty is counted twice.
    REQUIRE(static_cast<std::int64_t>(m.total_accepted) ==
            static_cast<std::int64_t>(2 * m.total_filled + resting_total + m.total_cancelled +
                                      m.total_ioc_dropped) +
                m.net_inplace_removed);

    // Price-time priority: within each (side, price) level, stamps increase.
    for (std::size_t i = 1; i < snap.size(); ++i) {
        const Order& prev = snap[i - 1];
        const Order& cur = snap[i];
        if (prev.side == cur.side && prev.price == cur.price) {
            REQUIRE(m.live.at(prev.id).stamp < m.live.at(cur.id).stamp);
        }
    }
}

void run_storm(std::uint64_t seed, std::uint64_t n_ops) {
    Recorder rec;
    MatchingEngine<OrderBook, Recorder> engine{rec};
    gen::OpGenerator generator{seed};
    Model model;

    for (std::uint64_t i = 0; i < n_ops; ++i) {
        const gen::Op op = generator.next();
        rec.events.clear();
        switch (op.kind) {
        case gen::Op::Kind::Limit: engine.submit_limit(op.id, op.side, op.price, op.qty); break;
        case gen::Op::Kind::Market: engine.submit_market(op.id, op.side, op.qty); break;
        case gen::Op::Kind::Cancel: engine.cancel(op.id); break;
        case gen::Op::Kind::Replace: engine.replace(op.id, op.price, op.qty); break;
        }
        absorb(model, op, rec.events);
        if (i % 8192 == 0) check_state(model, engine.book());
    }
    check_state(model, engine.book());
}

} // namespace

TEST_CASE("property: invariants hold under randomized storms") {
    const std::uint64_t n_ops = ops_from_env(100'000);
    for (std::uint64_t seed : {3ULL, 11ULL, 1337ULL}) {
        run_storm(seed, n_ops);
    }
}
