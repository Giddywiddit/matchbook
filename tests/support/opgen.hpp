#pragma once

// Seeded random order-flow generator shared by the differential harness and
// the benchmark. Deterministic: same seed -> same op stream.

#include "order.hpp"

#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

namespace matchbook::gen {

struct Op {
    enum class Kind : std::uint8_t { Limit, Market, Cancel, Replace };
    Kind kind{Kind::Limit};
    OrderId id{};
    Side side{Side::Buy};
    Price price{};
    Quantity qty{};
};

// Mix: 55% limit, 5% market, 30% cancel, 10% replace, with occasional
// deliberately-invalid ops (zero qty, duplicate id) to exercise rejects.
// Prices are drawn from a tight band around 10000 so books stay realistic
// (deep levels, frequent crossing) and bounded.
class OpGenerator {
public:
    explicit OpGenerator(std::uint64_t seed) : rng_(seed) {}

    Op next() {
        const int roll = roll_(rng_);
        if (roll < 55 || live_.empty()) return make_limit();
        if (roll < 60) return make_market();
        if (roll < 90) return make_cancel();
        return make_replace();
    }

private:
    Op make_limit() {
        Op op{Op::Kind::Limit, next_id_++, rand_side(), rand_price(), rand_qty()};
        if (chance_200_(rng_) == 0) op.qty = 0; // ~0.5% invalid
        if (!live_.empty() && chance_300_(rng_) == 0) {
            op.id = live_[pick(live_.size())]; // ~0.3% duplicate id
            return op;                          // don't re-track it
        }
        if (op.qty > 0) {
            live_.push_back(op.id);
            price_of_[op.id] = op.price;
        }
        return op;
    }

    Op make_market() {
        return Op{Op::Kind::Market, next_id_++, rand_side(), 0, rand_qty()};
    }

    Op make_cancel() {
        const std::size_t i = pick(live_.size());
        const OrderId id = live_[i];
        live_[i] = live_.back();
        live_.pop_back();
        price_of_.erase(id);
        return Op{Op::Kind::Cancel, id, Side::Buy, 0, 0};
    }

    Op make_replace() {
        const OrderId id = live_[pick(live_.size())];
        Op op{Op::Kind::Replace, id, Side::Buy, rand_price(), rand_qty()};
        if (keep_price_(rng_) == 0) {
            // 50%: same price -> exercises the qty-only priority rules.
            if (auto it = price_of_.find(id); it != price_of_.end()) op.price = it->second;
        } else {
            price_of_[id] = op.price;
        }
        if (chance_200_(rng_) == 0) op.qty = 0; // invalid replace
        return op;
    }

    [[nodiscard]] Side rand_side() { return side_(rng_) == 0 ? Side::Buy : Side::Sell; }
    [[nodiscard]] Price rand_price() { return price_(rng_); }
    [[nodiscard]] Quantity rand_qty() { return static_cast<Quantity>(qty_(rng_)); }
    [[nodiscard]] std::size_t pick(std::size_t n) {
        return std::uniform_int_distribution<std::size_t>{0, n - 1}(rng_);
    }

    std::mt19937_64 rng_;
    OrderId next_id_ = 1;
    std::vector<OrderId> live_;                 // ids we believe are resting
    std::unordered_map<OrderId, Price> price_of_; // last-known resting price
    std::uniform_int_distribution<int> roll_{0, 99};
    std::uniform_int_distribution<int> side_{0, 1};
    std::uniform_int_distribution<Price> price_{9970, 10030};
    std::uniform_int_distribution<std::uint64_t> qty_{1, 100};
    std::uniform_int_distribution<int> chance_200_{0, 199};
    std::uniform_int_distribution<int> chance_300_{0, 299};
    std::uniform_int_distribution<int> keep_price_{0, 1};
};

} // namespace matchbook::gen
