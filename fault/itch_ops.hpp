#pragma once

// Extracts a single symbol's order flow from an ITCH 5.0 session file into
// the engine's op vocabulary, so fault experiments replay REAL market data:
//   A/F add            -> Limit
//   D delete           -> Cancel
//   X partial cancel   -> Replace (same price, reduced qty  = keeps priority)
//   E / C execution    -> Replace reduction, or Cancel when fully consumed
//   U replace          -> Cancel(old) + Limit(new)
// This preserves real arrival order, real sizes and real price distribution;
// executions are applied as reductions (the historical counterparty is not
// re-simulated). Stated honestly in the README.

#include "../itch/parser.hpp"
#include "../tests/support/opgen.hpp"

#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace matchbook::fault {

class OpExtractor {
public:
    OpExtractor(std::string symbol, std::size_t max_ops)
        : symbol_(std::move(symbol)), max_ops_(max_ops) {}

    // --- ItchVisitor ---
    void on_system_event(const itch::SystemEvent&) {}
    void on_stock_directory(const itch::StockDirectory& m) {
        if (symbol_ == m.stock) locate_ = m.h.stock_locate;
    }
    void on_add_order(const itch::AddOrder& m) {
        if (m.h.stock_locate != locate_ || full()) return;
        const Side side = m.side == 'B' ? Side::Buy : Side::Sell;
        remaining_[m.order_ref] = {m.shares, m.price};
        side_of_[m.order_ref] = side;
        ops_.push_back({gen::Op::Kind::Limit, m.order_ref, side,
                        static_cast<Price>(m.price), m.shares});
    }
    void on_executed(const itch::OrderExecuted& m) {
        if (m.h.stock_locate != locate_ || full()) return;
        reduce(m.order_ref, m.shares);
    }
    void on_executed_with_price(const itch::OrderExecutedWithPrice& m) {
        if (m.h.stock_locate != locate_ || full()) return;
        reduce(m.order_ref, m.shares);
    }
    void on_cancel(const itch::OrderCancel& m) {
        if (m.h.stock_locate != locate_ || full()) return;
        reduce(m.order_ref, m.cancelled_shares);
    }
    void on_delete(const itch::OrderDelete& m) {
        if (m.h.stock_locate != locate_ || full()) return;
        if (remaining_.erase(m.order_ref) == 0) return;
        ops_.push_back({gen::Op::Kind::Cancel, m.order_ref, Side::Buy, 0, 0});
    }
    void on_replace(const itch::OrderReplace& m) {
        if (m.h.stock_locate != locate_ || full()) return;
        auto it = remaining_.find(m.old_order_ref);
        auto side_it = side_of_.find(m.old_order_ref);
        if (it == remaining_.end() || side_it == side_of_.end()) return;
        const Side side = side_it->second;
        remaining_.erase(it);
        side_of_.erase(side_it);
        ops_.push_back({gen::Op::Kind::Cancel, m.old_order_ref, Side::Buy, 0, 0});
        remaining_[m.new_order_ref] = {m.shares, m.price};
        side_of_[m.new_order_ref] = side;
        ops_.push_back({gen::Op::Kind::Limit, m.new_order_ref, side,
                        static_cast<Price>(m.price), m.shares});
    }
    void on_trade(const itch::Trade&) {}
    void on_cross_trade(const itch::CrossTrade&) {}
    void on_other(char) {}

    [[nodiscard]] std::vector<gen::Op>& ops() { return ops_; }

private:
    struct Rec {
        std::uint32_t shares;
        std::uint32_t price;
    };

    [[nodiscard]] bool full() const { return ops_.size() >= max_ops_; }

    void reduce(std::uint64_t ref, std::uint32_t shares) {
        auto it = remaining_.find(ref);
        if (it == remaining_.end()) return;
        if (shares >= it->second.shares) {
            remaining_.erase(it);
            ops_.push_back({gen::Op::Kind::Cancel, ref, Side::Buy, 0, 0});
            return;
        }
        it->second.shares -= shares;
        ops_.push_back({gen::Op::Kind::Replace, ref, Side::Buy,
                        static_cast<Price>(it->second.price), it->second.shares});
    }

    std::string symbol_;
    std::size_t max_ops_;
    std::uint16_t locate_ = 0xFFFF;
    std::unordered_map<std::uint64_t, Rec> remaining_;
    std::unordered_map<std::uint64_t, Side> side_of_;
    std::vector<gen::Op> ops_;
};

// Loads up to `max_ops` ops for `symbol` from an ITCH file (.gz supported).
// Returns an empty vector when the file cannot be opened.
inline std::vector<gen::Op> load_itch_ops(const std::string& path, const std::string& symbol,
                                          std::size_t max_ops) {
    FILE* in = nullptr;
    const bool gz = path.size() > 3 && path.compare(path.size() - 3, 3, ".gz") == 0;
    if (gz) {
        const std::string cmd = "gzip -dc '" + path + "'";
        in = popen(cmd.c_str(), "r");
    } else {
        in = std::fopen(path.c_str(), "rb");
    }
    if (in == nullptr) return {};

    OpExtractor extractor{symbol, max_ops};
    itch::StreamParser<OpExtractor> parser{extractor};
    std::vector<unsigned char> buf(1 << 20);
    while (extractor.ops().size() < max_ops) {
        const std::size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n == 0) break;
        if (!parser.feed(buf.data(), n)) break;
    }
    if (gz) pclose(in);
    else std::fclose(in);
    return std::move(extractor.ops());
}

} // namespace matchbook::fault
