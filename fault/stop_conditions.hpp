#pragma once

// FIS-style stop conditions: monitors that halt the experiment when
// tripped, the way a FIS experiment is bound to CloudWatch alarms.
//
//   * LatencySlo     — rolling-window p99 above a nanosecond threshold
//   * InvariantAlarm — book corruption (crossed book, lost/duplicated
//                      order, quantity mismatch), checked periodically
//                      against a lifecycle model fed by engine events
//   * Crash/abort    — handled by the runner (any exception/signal fails
//                      the experiment)

#include "../include/order.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace matchbook::fault {

// Rolling-window latency SLO monitor. Keeps the last `window` per-op
// samples; p99 is computed on demand (partial sort of a copy — monitoring
// cost stays out of the measured op itself).
class LatencySlo {
public:
    LatencySlo(std::uint64_t p99_limit_ns, std::size_t window = 8192)
        : limit_ns_(p99_limit_ns), window_(window) {
        samples_.reserve(window_);
    }

    void record(std::uint64_t ns) {
        if (samples_.size() < window_) {
            samples_.push_back(ns);
        } else {
            samples_[cursor_] = ns;
            cursor_ = (cursor_ + 1) % window_;
        }
    }

    // p99 of the current window (nullopt until the window has data).
    [[nodiscard]] std::optional<std::uint64_t> p99() const {
        if (samples_.size() < 100) return std::nullopt;
        std::vector<std::uint64_t> copy = samples_;
        const std::size_t idx = copy.size() - 1 - (copy.size() - 1) / 100;
        std::nth_element(copy.begin(), copy.begin() + static_cast<std::ptrdiff_t>(idx),
                         copy.end());
        return copy[idx];
    }

    [[nodiscard]] bool tripped() const {
        const auto v = p99();
        return v.has_value() && *v > limit_ns_;
    }

    [[nodiscard]] std::uint64_t limit() const { return limit_ns_; }

private:
    std::uint64_t limit_ns_;
    std::size_t window_;
    std::size_t cursor_ = 0;
    std::vector<std::uint64_t> samples_;
};

// Book-integrity monitor: an order-lifecycle model maintained from the
// engine's event stream, audited against book snapshots. Any divergence is
// an invariant violation — the experiment's hard stop-condition.
class InvariantAlarm {
public:
    void on_accept(const Order& o, bool rests_if_unfilled) {
        pending_ = o;
        pending_rests_ = rests_if_unfilled;
        pending_filled_ = 0;
    }

    void on_fill(OrderId maker_id, Quantity qty) {
        pending_filled_ += qty;
        auto it = live_.find(maker_id);
        if (it == live_.end()) {
            fail("fill against unknown maker");
            return;
        }
        if (it->second.qty < qty) {
            fail("maker over-filled");
            return;
        }
        it->second.qty -= qty;
        if (it->second.qty == 0) live_.erase(it);
    }

    void on_op_end() {
        if (!pending_) return;
        if (pending_filled_ > pending_->qty) fail("taker over-filled");
        const Quantity remainder = pending_->qty - pending_filled_;
        if (remainder > 0 && pending_rests_) {
            live_.emplace(pending_->id,
                          Order{pending_->id, pending_->side, pending_->price, remainder});
        }
        pending_.reset();
    }

    void on_cancel(OrderId id) {
        if (live_.erase(id) == 0) fail("cancel of unknown order");
    }

    void on_inplace_qty(OrderId id, Quantity new_qty) {
        auto it = live_.find(id);
        if (it == live_.end()) {
            fail("resize of unknown order");
            return;
        }
        it->second.qty = new_qty;
    }

    // Audit the engine book against the model (call periodically).
    template <typename Book>
    void audit(const Book& book) {
        const auto bid = book.best_bid();
        const auto ask = book.best_ask();
        if (bid && ask && *bid >= *ask) {
            fail("book crossed");
            return;
        }
        const auto snap = book.snapshot();
        if (snap.size() != live_.size()) {
            fail("order lost or duplicated (count mismatch)");
            return;
        }
        Quantity book_total = 0;
        Quantity model_total = 0;
        for (const auto& o : snap) {
            auto it = live_.find(o.id);
            if (it == live_.end()) {
                fail("book holds unknown order");
                return;
            }
            if (it->second.qty != o.qty || it->second.price != o.price ||
                it->second.side != o.side) {
                fail("order state mismatch (qty/price/side)");
                return;
            }
            book_total += o.qty;
        }
        for (const auto& [id, o] : live_) model_total += o.qty;
        if (book_total != model_total) fail("quantity mismatch");
    }

    [[nodiscard]] bool tripped() const { return tripped_; }
    [[nodiscard]] const std::string& reason() const { return reason_; }

private:
    void fail(const char* why) {
        if (!tripped_) reason_ = why;
        tripped_ = true;
    }

    std::unordered_map<OrderId, Order> live_;
    std::optional<Order> pending_;
    bool pending_rests_ = false;
    Quantity pending_filled_ = 0;
    bool tripped_ = false;
    std::string reason_;
};

} // namespace matchbook::fault
