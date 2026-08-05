#pragma once

#include "order.hpp"

namespace matchbook {

enum class RejectReason : std::uint8_t {
    UnknownOrder,
    DuplicateId,
    ZeroQuantity,
    QuantityTooLarge,
};

// A trade between an incoming (taker) order and a resting (maker) order.
// Trades execute at the maker's (resting) price.
struct Fill {
    OrderId taker_id{};
    OrderId maker_id{};
    Price price{};
    Quantity qty{};
};

// Compile-time interface for consumers of the engine's event stream.
// No virtual dispatch: the engine is templated on the handler.
template <typename H>
concept EventHandler = requires(H h, const Order& o, const Fill& f, OrderId id, RejectReason r) {
    h.on_accept(o);
    h.on_fill(f);
    h.on_cancel(id);
    h.on_reject(id, r);
};

} // namespace matchbook
