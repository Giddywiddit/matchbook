#pragma once

// Obviously-correct reference implementation used ONLY for differential
// testing. Written independently of engine.hpp/book.hpp on purpose:
// straightforward std::map + std::deque, no shared matching code, so a bug
// must be made twice (in different shapes) to slip through the harness.

#include "events.hpp"
#include "order.hpp"

#include <deque>
#include <map>
#include <optional>
#include <unordered_map>

namespace matchbook {

template <EventHandler Handler>
class ReferenceEngine {
public:
    explicit ReferenceEngine(Handler& handler) : handler_(handler) {}

    void submit_limit(OrderId id, Side side, Price price, Quantity qty) {
        if (!validate_new(id, qty)) return;
        handler_.on_accept(Order{id, side, price, qty});
        Quantity remaining = match(id, side, price, qty, /*is_market=*/false);
        if (remaining > 0) {
            rest(Order{id, side, price, remaining});
        }
    }

    void submit_market(OrderId id, Side side, Quantity qty) {
        if (!validate_new(id, qty)) return;
        handler_.on_accept(Order{id, side, 0, qty});
        (void)match(id, side, 0, qty, /*is_market=*/true); // IOC remainder dies
    }

    void cancel(OrderId id) {
        auto where = index_.find(id);
        if (where == index_.end()) {
            handler_.on_reject(id, RejectReason::UnknownOrder);
            return;
        }
        remove_resting(id, where->second);
        index_.erase(where);
        handler_.on_cancel(id);
    }

    void replace(OrderId id, Price new_price, Quantity new_qty) {
        auto where = index_.find(id);
        if (where == index_.end()) {
            handler_.on_reject(id, RejectReason::UnknownOrder);
            return;
        }
        if (new_qty == 0) {
            handler_.on_reject(id, RejectReason::ZeroQuantity);
            return;
        }
        if (new_qty > kMaxQuantity) {
            handler_.on_reject(id, RejectReason::QuantityTooLarge);
            return;
        }
        const Side side = where->second;
        Order current = find_resting(id, side);
        if (new_price != current.price) {
            // Cancel + new: loses time priority, may cross.
            remove_resting(id, side);
            index_.erase(where);
            handler_.on_cancel(id);
            submit_limit(id, side, new_price, new_qty);
            return;
        }
        if (new_qty < current.qty) {
            // Keep priority: edit in place.
            auto& queue = queue_at(side, current.price);
            for (auto& o : queue) {
                if (o.id == id) o.qty = new_qty;
            }
        } else if (new_qty > current.qty) {
            // Lose priority: move to the tail of the same level.
            remove_resting(id, side);
            queue_at_or_create(side, current.price)
                .push_back(Order{id, side, current.price, new_qty});
        }
    }

    // --- inspection (for end-state comparison) ---

    [[nodiscard]] std::optional<Price> best_bid() const {
        if (bids_.empty()) return std::nullopt;
        return bids_.rbegin()->first; // ascending map: best bid is highest
    }

    [[nodiscard]] std::optional<Price> best_ask() const {
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->first;
    }

    [[nodiscard]] std::size_t order_count() const { return index_.size(); }

    [[nodiscard]] std::optional<Order> get(OrderId id) const {
        auto where = index_.find(id);
        if (where == index_.end()) return std::nullopt;
        const auto& ladder = where->second == Side::Buy ? bids_ : asks_;
        for (const auto& [price, queue] : ladder) {
            for (const auto& o : queue) {
                if (o.id == id) return o;
            }
        }
        return std::nullopt;
    }

private:
    using Ladder = std::map<Price, std::deque<Order>>; // ascending price

    [[nodiscard]] bool validate_new(OrderId id, Quantity qty) {
        if (qty == 0) {
            handler_.on_reject(id, RejectReason::ZeroQuantity);
            return false;
        }
        if (qty > kMaxQuantity) {
            handler_.on_reject(id, RejectReason::QuantityTooLarge);
            return false;
        }
        if (index_.contains(id)) {
            handler_.on_reject(id, RejectReason::DuplicateId);
            return false;
        }
        return true;
    }

    // Fills as much as possible; returns the unfilled remainder.
    Quantity match(OrderId taker_id, Side side, Price limit, Quantity qty, bool is_market) {
        Ladder& opposite = side == Side::Buy ? asks_ : bids_;
        while (qty > 0 && !opposite.empty()) {
            // Best opposite level: lowest ask for a buyer, highest bid for a seller.
            auto level = side == Side::Buy ? opposite.begin() : std::prev(opposite.end());
            const Price maker_price = level->first;
            if (!is_market) {
                if (side == Side::Buy && maker_price > limit) break;
                if (side == Side::Sell && maker_price < limit) break;
            }
            auto& queue = level->second;
            Order& maker = queue.front();
            const Quantity traded = qty < maker.qty ? qty : maker.qty;
            handler_.on_fill(Fill{taker_id, maker.id, maker_price, traded});
            qty -= traded;
            maker.qty -= traded;
            if (maker.qty == 0) {
                index_.erase(maker.id);
                queue.pop_front();
                if (queue.empty()) opposite.erase(level);
            }
        }
        return qty;
    }

    void rest(const Order& order) {
        queue_at_or_create(order.side, order.price).push_back(order);
        index_.emplace(order.id, order.side);
    }

    [[nodiscard]] std::deque<Order>& queue_at(Side side, Price price) {
        Ladder& ladder = side == Side::Buy ? bids_ : asks_;
        return ladder.at(price);
    }

    [[nodiscard]] std::deque<Order>& queue_at_or_create(Side side, Price price) {
        Ladder& ladder = side == Side::Buy ? bids_ : asks_;
        return ladder[price];
    }

    [[nodiscard]] Order find_resting(OrderId id, Side side) const {
        const Ladder& ladder = side == Side::Buy ? bids_ : asks_;
        for (const auto& [price, queue] : ladder) {
            for (const auto& o : queue) {
                if (o.id == id) return o;
            }
        }
        return Order{}; // unreachable if index_ is consistent
    }

    void remove_resting(OrderId id, Side side) {
        Ladder& ladder = side == Side::Buy ? bids_ : asks_;
        for (auto level = ladder.begin(); level != ladder.end(); ++level) {
            auto& queue = level->second;
            for (auto o = queue.begin(); o != queue.end(); ++o) {
                if (o->id == id) {
                    queue.erase(o);
                    if (queue.empty()) ladder.erase(level);
                    return;
                }
            }
        }
    }

    Ladder bids_; // ascending; best bid = rbegin
    Ladder asks_; // ascending; best ask = begin
    std::unordered_map<OrderId, Side> index_;
    Handler& handler_;
};

} // namespace matchbook
