#pragma once

#include "book.hpp"
#include "events.hpp"
#include "ladder.hpp"
#include "order.hpp"

#include <algorithm>

namespace matchbook {

// Single-threaded matching engine implementing price-time priority.
//
// Semantics (see README for the full policy write-up):
//   * Limit buy @ P fills resting asks with ask <= P, lowest price first,
//     FIFO within a level; any remainder rests at P. Symmetric for sells.
//   * Market orders sweep until filled or the opposite side is empty; they
//     never rest (IOC).
//   * Fills execute at the MAKER's (resting order's) price.
//   * Cancel removes a resting order by id.
//   * Replace: price change -> cancel + new (loses time priority, may cross);
//     quantity decrease -> down-size in place (keeps priority);
//     quantity increase -> re-queued at the tail of its level (loses
//     intra-level priority); unchanged price+qty -> no-op.
//   * Self-trading is permitted: the MVP has no participant identity, so no
//     self-trade prevention is applied (documented policy choice).
//   * Rejections: zero qty, qty > kMaxQuantity, duplicate live id, unknown
//     cancel/replace id.
//
// Book: any type exposing the MapBook interface. Handler: see EventHandler.
template <typename Book, EventHandler Handler>
class MatchingEngine {
public:
    explicit MatchingEngine(Handler& handler) : handler_(handler) {}

    void submit_limit(OrderId id, Side side, Price price, Quantity qty) {
        if (!validate_new(id, qty)) return;
        Order order{id, side, price, qty};
        handler_.on_accept(order);
        match(order, /*is_market=*/false);
        if (order.qty > 0) book_.add(order);
    }

    void submit_market(OrderId id, Side side, Quantity qty) {
        if (!validate_new(id, qty)) return;
        Order order{id, side, 0, qty};
        handler_.on_accept(order);
        match(order, /*is_market=*/true);
        // IOC: any remainder is discarded, never rests.
    }

    void cancel(OrderId id) {
        if (!book_.cancel(id)) {
            handler_.on_reject(id, RejectReason::UnknownOrder);
            return;
        }
        handler_.on_cancel(id);
    }

    void replace(OrderId id, Price new_price, Quantity new_qty) {
        auto existing = book_.get(id);
        if (!existing) {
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
        if (new_price != existing->price) {
            // Price change: cancel + new. Loses time priority and may cross.
            book_.cancel(id);
            handler_.on_cancel(id);
            submit_limit(id, existing->side, new_price, new_qty);
            return;
        }
        if (new_qty < existing->qty) {
            book_.reduce_qty(id, new_qty); // keeps priority
        } else if (new_qty > existing->qty) {
            book_.requeue_tail(id, new_qty); // loses intra-level priority
        }
        // new_qty == existing->qty at the same price: no-op, keeps priority.
    }

    [[nodiscard]] const Book& book() const { return book_; }

private:
    [[nodiscard]] bool validate_new(OrderId id, Quantity qty) {
        if (qty == 0) {
            handler_.on_reject(id, RejectReason::ZeroQuantity);
            return false;
        }
        if (qty > kMaxQuantity) {
            handler_.on_reject(id, RejectReason::QuantityTooLarge);
            return false;
        }
        if (book_.contains(id)) {
            handler_.on_reject(id, RejectReason::DuplicateId);
            return false;
        }
        return true;
    }

    [[nodiscard]] bool crosses(const Order& taker, Price maker_price, bool is_market) const {
        if (is_market) return true;
        return taker.side == Side::Buy ? maker_price <= taker.price
                                       : maker_price >= taker.price;
    }

    void match(Order& taker, bool is_market) {
        const Side maker_side = opposite(taker.side);
        while (taker.qty > 0) {
            const auto best =
                maker_side == Side::Buy ? book_.best_bid() : book_.best_ask();
            if (!best || !crosses(taker, *best, is_market)) break;
            auto& maker = book_.front(maker_side); // Order& or OrderNode&
            const Quantity traded = std::min(taker.qty, maker.qty);
            handler_.on_fill(Fill{taker.id, maker.id, maker.price, traded});
            taker.qty -= traded;
            maker.qty -= traded;
            if (maker.qty == 0) book_.pop_front(maker_side);
        }
    }

    Book book_{};
    Handler& handler_;
};

// Default engine book: the v3 intrusive ladder (zero-alloc hot path).
using OrderBook = IntrusiveLadderBook;

} // namespace matchbook
