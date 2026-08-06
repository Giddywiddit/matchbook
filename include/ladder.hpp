#pragma once

// Intrusive price-ladder order book.
//
//   * Price levels live in a flat array indexed by (price - base): O(1)
//     level lookup, no tree walk, no rebalancing.
//   * Each level is an intrusive doubly-linked FIFO of OrderNodes: O(1)
//     append, O(1) unlink from anywhere (cancel), no per-element container
//     allocation.
//   * Per-side occupancy bitmaps (one bit per level) make "next best level
//     after this one emptied" a couple of word scans (countl_zero /
//     countr_zero), and best bid/ask are cached indices: O(1) reads.
//   * The price window is created around the first price seen and regrown
//     (rare, cold path) if a price falls outside it.
//
// Allocation is a policy:
//   LadderBookHeap      (v2): new/delete nodes + std::unordered_map id index.
//   IntrusiveLadderBook (v3): object pool + open-addressing IdMap —
//                             zero allocations on the hot path.

#include "idmap.hpp"
#include "order.hpp"
#include "pool.hpp"

#include <bit>
#include <cassert>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace matchbook {

struct OrderNode {
    OrderId id{};
    Price price{};
    Quantity qty{};
    Side side{Side::Buy};
    OrderNode* prev = nullptr;
    OrderNode* next = nullptr;
};

struct HeapNodeAlloc {
    [[nodiscard]] OrderNode* acquire() { return new OrderNode(); }
    void release(OrderNode* n) { delete n; }
};

class StdNodeMap {
public:
    bool insert(OrderId id, OrderNode* n) { return map_.emplace(id, n).second; }
    [[nodiscard]] OrderNode* find(OrderId id) const {
        auto it = map_.find(id);
        return it == map_.end() ? nullptr : it->second;
    }
    [[nodiscard]] bool contains(OrderId id) const { return map_.contains(id); }
    bool erase(OrderId id) { return map_.erase(id) > 0; }
    [[nodiscard]] std::size_t size() const { return map_.size(); }

private:
    std::unordered_map<OrderId, OrderNode*> map_;
};

template <typename NodeAlloc, typename NodeMap>
class LadderBook {
public:
    LadderBook() = default;

    // Owns the nodes it hands out. cancel()/pop_front() release as orders
    // leave; this reclaims whatever is still resting when the book dies.
    // Without it, heap-backed nodes (HeapNodeAlloc, v2) leak — the pool
    // allocator (v3) frees its slabs, so only v2 was affected, and only
    // LeakSanitizer (Linux) flags it.
    ~LadderBook() {
        release_all(bid_bits_);
        release_all(ask_bits_);
    }

    // Owning + non-owning members mixed with raw pointers: copying would
    // alias nodes (double free), and a defaulted move would leak the
    // target's resting nodes. Nothing in the codebase copies or moves a
    // book, so forbid both rather than hand-roll them.
    LadderBook(const LadderBook&) = delete;
    LadderBook& operator=(const LadderBook&) = delete;
    LadderBook(LadderBook&&) = delete;
    LadderBook& operator=(LadderBook&&) = delete;

    [[nodiscard]] bool contains(OrderId id) const { return map_.contains(id); }

    [[nodiscard]] std::optional<Price> best_bid() const {
        if (best_bid_ < 0) return std::nullopt;
        return base_ + static_cast<Price>(best_bid_);
    }

    [[nodiscard]] std::optional<Price> best_ask() const {
        if (best_ask_ < 0) return std::nullopt;
        return base_ + static_cast<Price>(best_ask_);
    }

    // Front (oldest) order of the best level on `side`. Precondition: side non-empty.
    [[nodiscard]] OrderNode& front(Side side) {
        const std::ptrdiff_t idx = side == Side::Buy ? best_bid_ : best_ask_;
        assert(idx >= 0 && levels_[static_cast<std::size_t>(idx)].head != nullptr);
        return *levels_[static_cast<std::size_t>(idx)].head;
    }

    // Remove the front order of the best level on `side` (it fully filled).
    void pop_front(Side side) {
        const std::ptrdiff_t idx = side == Side::Buy ? best_bid_ : best_ask_;
        assert(idx >= 0);
        OrderNode* n = levels_[static_cast<std::size_t>(idx)].head;
        unlink(*n, idx);
        map_.erase(n->id);
        alloc_.release(n);
    }

    // Rest a (non-crossing) order at its price level, FIFO tail.
    void add(const Order& order) {
        ensure_window(order.price);
        const std::ptrdiff_t idx = index_of(order.price);
        OrderNode* n = alloc_.acquire();
        n->id = order.id;
        n->price = order.price;
        n->qty = order.qty;
        n->side = order.side;
        append(levels_[static_cast<std::size_t>(idx)], *n);
        set_bit(bits(order.side), idx);
        if (order.side == Side::Buy) {
            if (idx > best_bid_) best_bid_ = idx;
        } else {
            if (best_ask_ < 0 || idx < best_ask_) best_ask_ = idx;
        }
        [[maybe_unused]] const bool inserted = map_.insert(order.id, n);
        assert(inserted);
    }

    // Remove a resting order by id. Returns false if unknown.
    bool cancel(OrderId id) {
        OrderNode* n = map_.find(id);
        if (n == nullptr) return false;
        unlink(*n, index_of(n->price));
        map_.erase(id);
        alloc_.release(n);
        return true;
    }

    [[nodiscard]] std::optional<Order> get(OrderId id) const {
        const OrderNode* n = map_.find(id);
        if (n == nullptr) return std::nullopt;
        return Order{n->id, n->side, n->price, n->qty};
    }

    // Down-size in place: keeps time priority.
    void reduce_qty(OrderId id, Quantity new_qty) {
        OrderNode* n = map_.find(id);
        assert(n != nullptr && new_qty > 0 && new_qty < n->qty);
        n->qty = new_qty;
    }

    // Up-size: loses time priority — re-queued at the tail of its level.
    void requeue_tail(OrderId id, Quantity new_qty) {
        OrderNode* n = map_.find(id);
        assert(n != nullptr);
        Level& lvl = levels_[static_cast<std::size_t>(index_of(n->price))];
        detach(lvl, *n); // level keeps its bit: the node comes right back
        append(lvl, *n);
        n->qty = new_qty;
    }

    [[nodiscard]] std::size_t order_count() const { return map_.size(); }

    // Canonical dump: bids best->worst then asks best->worst, FIFO within a
    // level. Used for deterministic-replay hashing and reconciliation.
    [[nodiscard]] std::vector<Order> snapshot() const {
        std::vector<Order> out;
        out.reserve(map_.size());
        for (std::ptrdiff_t i = best_bid_; i >= 0; i = scan_down(bid_bits_, i)) {
            append_level(out, i);
        }
        for (std::ptrdiff_t i = best_ask_; i >= 0; i = scan_up(ask_bits_, i)) {
            append_level(out, i);
        }
        return out;
    }

private:
    struct Level {
        OrderNode* head = nullptr;
        OrderNode* tail = nullptr;
    };

    static constexpr std::size_t kInitialWindow = 1 << 16; // ticks

    void append_level(std::vector<Order>& out, std::ptrdiff_t idx) const {
        for (const OrderNode* n = levels_[static_cast<std::size_t>(idx)].head;
             n != nullptr; n = n->next) {
            out.push_back(Order{n->id, n->side, n->price, n->qty});
        }
    }

    using Bits = std::vector<std::uint64_t>;

    // Return every node resting in the levels flagged by `b` to the allocator.
    // Each occupied level belongs to exactly one side's bitmap, so walking the
    // bid and ask bitmaps in turn frees each node exactly once.
    void release_all(const Bits& b) {
        for (std::size_t w = 0; w < b.size(); ++w) {
            std::uint64_t word = b[w];
            while (word != 0) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(word));
                word &= word - 1;
                const auto idx = static_cast<std::size_t>((w << 6) + bit);
                for (OrderNode* n = levels_[idx].head; n != nullptr;) {
                    OrderNode* next = n->next;
                    alloc_.release(n);
                    n = next;
                }
            }
        }
    }

    [[nodiscard]] Bits& bits(Side side) { return side == Side::Buy ? bid_bits_ : ask_bits_; }

    [[nodiscard]] std::ptrdiff_t index_of(Price price) const {
        const std::ptrdiff_t idx = static_cast<std::ptrdiff_t>(price - base_);
        assert(idx >= 0 && idx < static_cast<std::ptrdiff_t>(levels_.size()));
        return idx;
    }

    static void append(Level& lvl, OrderNode& n) {
        n.prev = lvl.tail;
        n.next = nullptr;
        if (lvl.tail != nullptr) lvl.tail->next = &n;
        else lvl.head = &n;
        lvl.tail = &n;
    }

    static void detach(Level& lvl, OrderNode& n) {
        if (n.prev != nullptr) n.prev->next = n.next;
        else lvl.head = n.next;
        if (n.next != nullptr) n.next->prev = n.prev;
        else lvl.tail = n.prev;
        n.prev = n.next = nullptr;
    }

    static void set_bit(Bits& b, std::ptrdiff_t idx) {
        b[static_cast<std::size_t>(idx >> 6)] |= 1ULL << (idx & 63);
    }

    static void clear_bit(Bits& b, std::ptrdiff_t idx) {
        b[static_cast<std::size_t>(idx >> 6)] &= ~(1ULL << (idx & 63));
    }

    // Unlink a node from its level; maintain bitmap + cached bests if the
    // level emptied.
    void unlink(OrderNode& n, std::ptrdiff_t idx) {
        Level& lvl = levels_[static_cast<std::size_t>(idx)];
        detach(lvl, n);
        if (lvl.head != nullptr) return;
        Bits& b = bits(n.side);
        clear_bit(b, idx);
        if (n.side == Side::Buy && idx == best_bid_) best_bid_ = scan_down(b, idx);
        else if (n.side == Side::Sell && idx == best_ask_) best_ask_ = scan_up(b, idx);
    }

    // Highest set bit strictly below `from`, or -1.
    [[nodiscard]] std::ptrdiff_t scan_down(const Bits& b, std::ptrdiff_t from) const {
        if (from <= 0) return -1;
        const std::ptrdiff_t i = from - 1;
        std::size_t w = static_cast<std::size_t>(i) >> 6;
        std::uint64_t word = b[w] & (~0ULL >> (63 - (i & 63)));
        while (true) {
            if (word != 0) {
                return static_cast<std::ptrdiff_t>((w << 6) + 63 -
                                                   static_cast<std::size_t>(std::countl_zero(word)));
            }
            if (w == 0) return -1;
            word = b[--w];
        }
    }

    // Lowest set bit strictly above `from`, or -1.
    [[nodiscard]] std::ptrdiff_t scan_up(const Bits& b, std::ptrdiff_t from) const {
        const std::ptrdiff_t i = from + 1;
        if (i >= static_cast<std::ptrdiff_t>(levels_.size())) return -1;
        std::size_t w = static_cast<std::size_t>(i) >> 6;
        std::uint64_t word = b[w] & (~0ULL << (i & 63));
        while (true) {
            if (word != 0) {
                return static_cast<std::ptrdiff_t>((w << 6) +
                                                   static_cast<std::size_t>(std::countr_zero(word)));
            }
            if (++w == b.size()) return -1;
            word = b[w];
        }
    }

    void ensure_window(Price price) {
        if (levels_.empty()) {
            base_ = price - static_cast<Price>(kInitialWindow / 2);
            levels_.assign(kInitialWindow, Level{});
            bid_bits_.assign(kInitialWindow / 64, 0);
            ask_bits_.assign(kInitialWindow / 64, 0);
            return;
        }
        if (price >= base_ && price < base_ + static_cast<Price>(levels_.size())) return;
        regrow(price);
    }

    // Cold path: a price fell outside the window. Double the window until it
    // covers everything and re-seat existing levels (nodes never move).
    void regrow(Price price) {
        const Price old_lo = base_;
        const Price old_hi = base_ + static_cast<Price>(levels_.size()) - 1;
        const Price lo = price < old_lo ? price : old_lo;
        const Price hi = price > old_hi ? price : old_hi;
        const auto span = static_cast<std::size_t>(hi - lo + 1);
        std::size_t new_size = levels_.size();
        while (new_size < span * 2) new_size <<= 1;
        const Price new_base = lo - static_cast<Price>((new_size - span) / 2);
        const auto delta = static_cast<std::ptrdiff_t>(base_ - new_base);

        std::vector<Level> new_levels(new_size);
        Bits new_bid_bits(new_size / 64, 0);
        Bits new_ask_bits(new_size / 64, 0);
        auto move_side = [&](const Bits& old_bits, Bits& new_bits) {
            for (std::size_t w = 0; w < old_bits.size(); ++w) {
                std::uint64_t word = old_bits[w];
                while (word != 0) {
                    const auto bit = static_cast<std::size_t>(std::countr_zero(word));
                    word &= word - 1;
                    const auto old_idx = static_cast<std::ptrdiff_t>((w << 6) + bit);
                    const std::ptrdiff_t new_idx = old_idx + delta;
                    new_levels[static_cast<std::size_t>(new_idx)] =
                        levels_[static_cast<std::size_t>(old_idx)];
                    set_bit(new_bits, new_idx);
                }
            }
        };
        move_side(bid_bits_, new_bid_bits);
        move_side(ask_bits_, new_ask_bits);

        levels_ = std::move(new_levels);
        bid_bits_ = std::move(new_bid_bits);
        ask_bits_ = std::move(new_ask_bits);
        base_ = new_base;
        if (best_bid_ >= 0) best_bid_ += delta;
        if (best_ask_ >= 0) best_ask_ += delta;
    }

    std::vector<Level> levels_;
    Bits bid_bits_;
    Bits ask_bits_;
    Price base_ = 0;
    std::ptrdiff_t best_bid_ = -1;
    std::ptrdiff_t best_ask_ = -1;
    NodeAlloc alloc_{};
    NodeMap map_{};
};

// v2: ladder structure, heap-allocated nodes, std::unordered_map id index.
using LadderBookHeap = LadderBook<HeapNodeAlloc, StdNodeMap>;

// v3: ladder + object pool + open-addressing id-map — zero-alloc hot path.
using IntrusiveLadderBook = LadderBook<Pool<OrderNode>, IdMap<OrderNode>>;

} // namespace matchbook
