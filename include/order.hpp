#pragma once

#include <cstdint>

namespace matchbook {

using Price = std::int64_t;     // integer ticks
using Quantity = std::uint64_t; // shares/contracts
using OrderId = std::uint64_t;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

[[nodiscard]] constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

// Edge-case policy: quantities above this sanity cap are rejected
// (guards against overflow-adjacent inputs; documented in README).
inline constexpr Quantity kMaxQuantity = 1'000'000'000ULL;

struct Order {
    OrderId id{};
    Side side{Side::Buy};
    Price price{};
    Quantity qty{}; // remaining (unfilled) quantity
};

} // namespace matchbook
