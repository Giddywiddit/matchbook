#pragma once

// Deterministic-replay support: stable 64-bit hashing of book state and
// engine event streams. Two runs over the same op stream must produce
// identical hashes; the replay tests (tests/replay/) enforce it and the
// fault harness (M6) uses the same hashes to detect state corruption.

#include "events.hpp"
#include "order.hpp"

#include <cstdint>
#include <vector>

namespace matchbook {

class Fnv1a {
public:
    void mix(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            hash_ ^= (v >> (i * 8)) & 0xFF;
            hash_ *= 0x100000001b3ULL;
        }
    }

    [[nodiscard]] std::uint64_t value() const { return hash_; }

private:
    std::uint64_t hash_ = 0xcbf29ce484222325ULL;
};

// Hash of a canonical book snapshot (see MapBook/LadderBook::snapshot).
[[nodiscard]] inline std::uint64_t hash_book_state(const std::vector<Order>& snapshot) {
    Fnv1a h;
    h.mix(snapshot.size());
    for (const Order& o : snapshot) {
        h.mix(o.id);
        h.mix(static_cast<std::uint64_t>(o.side));
        h.mix(static_cast<std::uint64_t>(o.price));
        h.mix(o.qty);
    }
    return h.value();
}

// EventHandler that folds every event into a running hash.
struct HashingHandler {
    Fnv1a h;

    void on_accept(const Order& o) {
        h.mix(1);
        h.mix(o.id);
        h.mix(static_cast<std::uint64_t>(o.side));
        h.mix(static_cast<std::uint64_t>(o.price));
        h.mix(o.qty);
    }
    void on_fill(const Fill& f) {
        h.mix(2);
        h.mix(f.taker_id);
        h.mix(f.maker_id);
        h.mix(static_cast<std::uint64_t>(f.price));
        h.mix(f.qty);
    }
    void on_cancel(OrderId id) {
        h.mix(3);
        h.mix(id);
    }
    void on_reject(OrderId id, RejectReason r) {
        h.mix(4);
        h.mix(id);
        h.mix(static_cast<std::uint64_t>(r));
    }

    [[nodiscard]] std::uint64_t value() const { return h.value(); }
};

} // namespace matchbook
