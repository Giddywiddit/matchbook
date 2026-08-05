#pragma once

// L3 book reconstruction from an ITCH 5.0 message stream.
//
// Strategy:
//   * A global order table (order_ref -> side/price/shares/locate) tracks
//     EVERY live displayable order on the feed — the full L3 state.
//   * For a configurable watchlist of symbols, a full price-ordered MapBook
//     is additionally maintained (adds, executions, partial cancels,
//     deletes, replaces) so book shape (best bid/ask, level FIFO) can be
//     inspected and the not-crossed statistic tracked during regular hours.
//     (MapBook rather than the ladder: equities span $0.01..$500k+, which
//     would force pathological ladder windows; reconstruction is not the
//     latency-critical path.)
//   * Reconciliation counters record every message applied and every
//     inconsistency (unknown order_ref, over-execution, over-cancel).
//     A correct parser + builder yields ZERO inconsistencies over a full
//     session — that is the M5 validation claim.

#include "../include/book.hpp"
#include "../include/order.hpp"
#include "parser.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace matchbook::itch {

struct ReconStats {
    // message counts (as applied)
    std::uint64_t system_events = 0;
    std::uint64_t stock_directory = 0;
    std::uint64_t adds = 0;
    std::uint64_t executes = 0;
    std::uint64_t executes_with_price = 0;
    std::uint64_t partial_cancels = 0;
    std::uint64_t deletes = 0;
    std::uint64_t replaces = 0;
    std::uint64_t trades_non_displayed = 0;
    std::uint64_t cross_trades = 0;
    std::uint64_t other = 0;

    // executed volume derived from applying messages to OUR book state
    std::uint64_t exec_volume_from_book = 0;
    std::uint64_t exec_count_from_book = 0;
    // executed volume as stated by the feed's execution messages (E + C)
    std::uint64_t exec_volume_from_feed = 0;
    std::uint64_t exec_count_from_feed = 0;
    // non-book prints for context (P non-displayed, Q crosses)
    std::uint64_t hidden_trade_volume = 0;
    std::uint64_t cross_trade_volume = 0;

    // inconsistencies — must all be zero for a clean reconstruction
    std::uint64_t unknown_ref = 0;
    std::uint64_t over_exec = 0;
    std::uint64_t over_cancel = 0;
    std::uint64_t duplicate_ref = 0;

    // end-of-session state
    std::uint64_t live_orders_at_end = 0;

    // watchlist book-shape check: crossed top-of-book sightings while the
    // market was in regular session ('Q' system event .. 'M' event)
    std::uint64_t watch_crossed_in_session = 0;
    std::uint64_t watch_checks = 0;
};

struct OrderRec {
    std::uint32_t shares;
    std::uint32_t price;
    std::uint16_t locate;
    std::uint8_t side; // 0 buy, 1 sell
};

class BookBuilder {
public:
    explicit BookBuilder(std::vector<std::string> watchlist)
        : watch_names_(std::move(watchlist)) {
        orders_.reserve(1 << 22);
    }

    // --- ItchVisitor interface ---

    void on_system_event(const SystemEvent& m) {
        ++stats_.system_events;
        if (m.event_code == 'Q') in_session_ = true;  // market open
        if (m.event_code == 'M') in_session_ = false; // market close
    }

    void on_stock_directory(const StockDirectory& m) {
        ++stats_.stock_directory;
        for (const std::string& w : watch_names_) {
            if (w == m.stock) {
                watch_books_.emplace(m.h.stock_locate, MapBook{});
                watch_symbol_of_[m.h.stock_locate] = w;
            }
        }
    }

    void on_add_order(const AddOrder& m) {
        ++stats_.adds;
        const auto [it, inserted] = orders_.emplace(
            m.order_ref, OrderRec{m.shares, m.price, m.h.stock_locate,
                                  static_cast<std::uint8_t>(m.side == 'B' ? 0 : 1)});
        if (!inserted) {
            ++stats_.duplicate_ref;
            return;
        }
        if (auto* book = watch_book(m.h.stock_locate)) {
            book->add(Order{m.order_ref, m.side == 'B' ? Side::Buy : Side::Sell,
                            static_cast<Price>(m.price), m.shares});
            check_watch(*book);
        }
    }

    void on_executed(const OrderExecuted& m) {
        ++stats_.executes;
        stats_.exec_volume_from_feed += m.shares;
        ++stats_.exec_count_from_feed;
        consume(m.order_ref, m.shares, /*is_exec=*/true);
    }

    void on_executed_with_price(const OrderExecutedWithPrice& m) {
        ++stats_.executes_with_price;
        stats_.exec_volume_from_feed += m.shares;
        ++stats_.exec_count_from_feed;
        consume(m.order_ref, m.shares, /*is_exec=*/true);
    }

    void on_cancel(const OrderCancel& m) {
        ++stats_.partial_cancels;
        consume(m.order_ref, m.cancelled_shares, /*is_exec=*/false);
    }

    void on_delete(const OrderDelete& m) {
        ++stats_.deletes;
        auto it = orders_.find(m.order_ref);
        if (it == orders_.end()) {
            ++stats_.unknown_ref;
            return;
        }
        if (auto* book = watch_book(it->second.locate)) book->cancel(m.order_ref);
        orders_.erase(it);
    }

    void on_replace(const OrderReplace& m) {
        ++stats_.replaces;
        auto it = orders_.find(m.old_order_ref);
        if (it == orders_.end()) {
            ++stats_.unknown_ref;
            return;
        }
        const OrderRec old = it->second;
        orders_.erase(it);
        const auto [nit, inserted] = orders_.emplace(
            m.new_order_ref, OrderRec{m.shares, m.price, old.locate, old.side});
        if (!inserted) ++stats_.duplicate_ref;
        if (auto* book = watch_book(old.locate)) {
            book->cancel(m.old_order_ref);
            if (inserted) {
                book->add(Order{m.new_order_ref, old.side == 0 ? Side::Buy : Side::Sell,
                                static_cast<Price>(m.price), m.shares});
            }
            check_watch(*book);
        }
    }

    void on_trade(const Trade& m) {
        ++stats_.trades_non_displayed;
        stats_.hidden_trade_volume += m.shares;
    }

    void on_cross_trade(const CrossTrade& m) {
        ++stats_.cross_trades;
        stats_.cross_trade_volume += m.shares;
    }

    void on_other(char) { ++stats_.other; }

    // --- results ---

    [[nodiscard]] const ReconStats& finish() {
        stats_.live_orders_at_end = orders_.size();
        return stats_;
    }

    [[nodiscard]] const std::unordered_map<std::uint16_t, MapBook>& watch_books() const {
        return watch_books_;
    }

    [[nodiscard]] const std::string& watch_symbol(std::uint16_t locate) const {
        return watch_symbol_of_.at(locate);
    }

private:
    [[nodiscard]] MapBook* watch_book(std::uint16_t locate) {
        auto it = watch_books_.find(locate);
        return it == watch_books_.end() ? nullptr : &it->second;
    }

    // Shared E/C/X path: reduce a live order's shares, remove at zero.
    void consume(std::uint64_t ref, std::uint32_t shares, bool is_exec) {
        auto it = orders_.find(ref);
        if (it == orders_.end()) {
            ++stats_.unknown_ref;
            return;
        }
        OrderRec& rec = it->second;
        if (shares > rec.shares) {
            ++(is_exec ? stats_.over_exec : stats_.over_cancel);
            shares = rec.shares; // clamp so state stays sane; error is counted
        }
        if (is_exec) {
            stats_.exec_volume_from_book += shares;
            ++stats_.exec_count_from_book;
        }
        rec.shares -= shares;
        MapBook* book = watch_book(rec.locate);
        if (rec.shares == 0) {
            if (book) book->cancel(ref);
            orders_.erase(it);
        } else if (book) {
            book->reduce_qty(ref, rec.shares);
        }
    }

    void check_watch(const MapBook& book) {
        if (!in_session_) return;
        ++stats_.watch_checks;
        const auto bid = book.best_bid();
        const auto ask = book.best_ask();
        if (bid && ask && *bid >= *ask) ++stats_.watch_crossed_in_session;
    }

    std::unordered_map<std::uint64_t, OrderRec> orders_;
    std::unordered_map<std::uint16_t, MapBook> watch_books_;
    std::unordered_map<std::uint16_t, std::string> watch_symbol_of_;
    std::vector<std::string> watch_names_;
    ReconStats stats_;
    bool in_session_ = false;
};

} // namespace matchbook::itch
