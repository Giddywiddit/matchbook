#pragma once

#include "order.hpp"

#include <cassert>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

namespace matchbook {

// FIFO queue of resting orders at one price.
using PriceLevel = std::deque<Order>;

// v1 order book: std::map price levels + std::deque FIFO queues.
// Deliberately straightforward; this is the baseline the M3 intrusive
// price-ladder is measured against.
//
// The book only stores RESTING orders. Matching (crossing) is the
// engine's job; `add` assumes the engine already took liquidity.
class MapBook {
    struct Locator {
        Side side;
        Price price;
    };

    // Bids and asks have different comparator types; dispatch generically.
    // Defined before all uses: deduced return types must be seen first.
    template <typename F>
    decltype(auto) on_side(Side side, F&& f) {
        if (side == Side::Buy) return std::invoke(std::forward<F>(f), bids_);
        return std::invoke(std::forward<F>(f), asks_);
    }

    template <typename F>
    decltype(auto) on_side(Side side, F&& f) const {
        if (side == Side::Buy) return std::invoke(std::forward<F>(f), bids_);
        return std::invoke(std::forward<F>(f), asks_);
    }

public:
    [[nodiscard]] bool contains(OrderId id) const { return locators_.contains(id); }

    [[nodiscard]] std::optional<Price> best_bid() const {
        if (bids_.empty()) return std::nullopt;
        return bids_.begin()->first;
    }

    [[nodiscard]] std::optional<Price> best_ask() const {
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->first;
    }

    // Front (oldest) order of the best level on `side`. Precondition: side non-empty.
    [[nodiscard]] Order& front(Side side) {
        return on_side(side, [](auto& ladder) -> Order& {
            assert(!ladder.empty());
            return ladder.begin()->second.front();
        });
    }

    // Remove the front order of the best level on `side` (it fully filled).
    void pop_front(Side side) {
        on_side(side, [this](auto& ladder) {
            assert(!ladder.empty());
            auto it = ladder.begin();
            locators_.erase(it->second.front().id);
            it->second.pop_front();
            if (it->second.empty()) ladder.erase(it);
        });
    }

    // Rest a (non-crossing) order at its price level, FIFO tail.
    void add(const Order& order) {
        assert(!locators_.contains(order.id));
        on_side(order.side,
                [&order](auto& ladder) { ladder[order.price].push_back(order); });
        locators_.emplace(order.id, Locator{order.side, order.price});
    }

    // Remove a resting order by id. Returns false if unknown.
    bool cancel(OrderId id) {
        auto loc = locators_.find(id);
        if (loc == locators_.end()) return false;
        erase_from_level(loc->second, id);
        locators_.erase(loc);
        return true;
    }

    [[nodiscard]] std::optional<Order> get(OrderId id) const {
        auto loc = locators_.find(id);
        if (loc == locators_.end()) return std::nullopt;
        const auto& level = level_of(loc->second);
        for (const auto& o : level) {
            if (o.id == id) return o;
        }
        assert(false && "locator points at level without the order");
        return std::nullopt;
    }

    // Down-size in place: keeps time priority. Precondition: order exists,
    // 0 < new_qty < current qty.
    void reduce_qty(OrderId id, Quantity new_qty) {
        auto loc = locators_.find(id);
        assert(loc != locators_.end());
        auto& level = level_of(loc->second);
        for (auto& o : level) {
            if (o.id == id) {
                assert(new_qty > 0 && new_qty < o.qty);
                o.qty = new_qty;
                return;
            }
        }
        assert(false && "locator points at level without the order");
    }

    // Up-size: loses time priority — re-queued at the tail of its level.
    // Precondition: order exists.
    void requeue_tail(OrderId id, Quantity new_qty) {
        auto loc = locators_.find(id);
        assert(loc != locators_.end());
        const Order updated{id, loc->second.side, loc->second.price, new_qty};
        erase_from_level(loc->second, id); // may drop the now-empty level
        on_side(updated.side,
                [&updated](auto& ladder) { ladder[updated.price].push_back(updated); });
    }

    [[nodiscard]] std::size_t order_count() const { return locators_.size(); }

    // Canonical dump: bids best->worst then asks best->worst, FIFO within a
    // level. Same ordering contract as LadderBook::snapshot.
    [[nodiscard]] std::vector<Order> snapshot() const {
        std::vector<Order> out;
        out.reserve(locators_.size());
        for (const auto& [price, level] : bids_) {
            out.insert(out.end(), level.begin(), level.end());
        }
        for (const auto& [price, level] : asks_) {
            out.insert(out.end(), level.begin(), level.end());
        }
        return out;
    }

private:
    [[nodiscard]] PriceLevel& level_of(const Locator& loc) {
        return on_side(loc.side, [&loc](auto& ladder) -> PriceLevel& {
            auto it = ladder.find(loc.price);
            assert(it != ladder.end());
            return it->second;
        });
    }

    [[nodiscard]] const PriceLevel& level_of(const Locator& loc) const {
        return on_side(loc.side, [&loc](const auto& ladder) -> const PriceLevel& {
            auto it = ladder.find(loc.price);
            assert(it != ladder.end());
            return it->second;
        });
    }

    void erase_from_level(const Locator& loc, OrderId id) {
        on_side(loc.side, [&loc, id](auto& ladder) {
            auto it = ladder.find(loc.price);
            assert(it != ladder.end());
            auto& level = it->second;
            for (auto o = level.begin(); o != level.end(); ++o) {
                if (o->id == id) {
                    level.erase(o);
                    break;
                }
            }
            if (level.empty()) ladder.erase(it);
        });
    }

    std::map<Price, PriceLevel, std::greater<>> bids_; // best (highest) first
    std::map<Price, PriceLevel, std::less<>> asks_;    // best (lowest) first
    std::unordered_map<OrderId, Locator> locators_;
};

// The engine's default book: the v3 intrusive ladder (see ladder.hpp).
// MapBook remains as the measured v1 baseline.

} // namespace matchbook
