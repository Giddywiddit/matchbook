#pragma once

// NASDAQ TotalView-ITCH 5.0 parser.
//
// File format ("BinaryFILE"): each message is prefixed with a 2-byte
// big-endian length; the first byte of the message is the type code. All
// integers are big-endian; prices have 4 implied decimals (int ticks of
// $0.0001); timestamps are 6-byte nanoseconds since midnight.
//
// Only the messages needed for L3 book reconstruction are decoded
// (S R A F E C X D U P Q); everything else is counted and skipped by its
// length prefix. Reference: Nasdaq TotalView-ITCH 5.0 specification.

#include <cstdint>
#include <cstring>

namespace matchbook::itch {

// ---------------------------------------------------------------- decoding

inline std::uint16_t be16(const unsigned char* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

inline std::uint32_t be32(const unsigned char* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

inline std::uint64_t be48(const unsigned char* p) {
    return (static_cast<std::uint64_t>(be16(p)) << 32) | be32(p + 2);
}

inline std::uint64_t be64(const unsigned char* p) {
    return (static_cast<std::uint64_t>(be32(p)) << 32) | be32(p + 4);
}

// ---------------------------------------------------------------- messages

// Common header: type(1) stock_locate(2) tracking(2) timestamp(6) = 11 bytes.
struct Header {
    char type;
    std::uint16_t stock_locate;
    std::uint64_t timestamp_ns;
};

struct SystemEvent { // 'S', 12 bytes
    Header h;
    char event_code; // O S Q M E C
};

struct StockDirectory { // 'R', 39 bytes
    Header h;
    char stock[9]; // 8 chars, NUL-terminated
};

struct AddOrder { // 'A' 36 bytes / 'F' 40 bytes (MPID attribution ignored)
    Header h;
    std::uint64_t order_ref;
    char side; // 'B' or 'S'
    std::uint32_t shares;
    char stock[9];
    std::uint32_t price; // 4 implied decimals
};

struct OrderExecuted { // 'E', 31 bytes
    Header h;
    std::uint64_t order_ref;
    std::uint32_t shares;
    std::uint64_t match_number;
};

struct OrderExecutedWithPrice { // 'C', 36 bytes
    Header h;
    std::uint64_t order_ref;
    std::uint32_t shares;
    std::uint64_t match_number;
    char printable; // 'Y'/'N'
    std::uint32_t price;
};

struct OrderCancel { // 'X', 23 bytes — partial cancel
    Header h;
    std::uint64_t order_ref;
    std::uint32_t cancelled_shares;
};

struct OrderDelete { // 'D', 19 bytes
    Header h;
    std::uint64_t order_ref;
};

struct OrderReplace { // 'U', 35 bytes
    Header h;
    std::uint64_t old_order_ref;
    std::uint64_t new_order_ref;
    std::uint32_t shares;
    std::uint32_t price;
};

struct Trade { // 'P', 44 bytes — non-displayable order executed
    Header h;
    std::uint32_t shares;
    std::uint32_t price;
    std::uint64_t match_number;
};

struct CrossTrade { // 'Q', 40 bytes
    Header h;
    std::uint64_t shares;
    char stock[9];
    std::uint32_t price;
    char cross_type; // O C H
};

// -------------------------------------------------------------- the parser

// Visitor concept: one on_* per decoded message + on_other(type) for skipped.
template <typename V>
concept ItchVisitor = requires(V v, SystemEvent se, StockDirectory sd, AddOrder a,
                               OrderExecuted e, OrderExecutedWithPrice c, OrderCancel x,
                               OrderDelete d, OrderReplace u, Trade p, CrossTrade q, char t) {
    v.on_system_event(se);
    v.on_stock_directory(sd);
    v.on_add_order(a);
    v.on_executed(e);
    v.on_executed_with_price(c);
    v.on_cancel(x);
    v.on_delete(d);
    v.on_replace(u);
    v.on_trade(p);
    v.on_cross_trade(q);
    v.on_other(t);
};

inline Header read_header(const unsigned char* p) {
    return Header{static_cast<char>(p[0]), be16(p + 1), be48(p + 5)};
}

inline void read_stock(char (&dst)[9], const unsigned char* p) {
    std::memcpy(dst, p, 8);
    dst[8] = '\0';
    for (int i = 7; i >= 0 && dst[i] == ' '; --i) dst[i] = '\0'; // trim padding
}

// Dispatch one length-delimited message (without its 2-byte prefix).
// Returns false if the message was malformed (too short for its type).
template <ItchVisitor V>
bool dispatch(const unsigned char* p, std::size_t len, V& v) {
    if (len < 1) return false;
    const char type = static_cast<char>(p[0]);
    auto need = [&](std::size_t n) { return len >= n; };
    switch (type) {
    case 'S': {
        if (!need(12)) return false;
        v.on_system_event(SystemEvent{read_header(p), static_cast<char>(p[11])});
        return true;
    }
    case 'R': {
        if (!need(39)) return false;
        StockDirectory sd{read_header(p), {}};
        read_stock(sd.stock, p + 11);
        v.on_stock_directory(sd);
        return true;
    }
    case 'A':
    case 'F': {
        if (!need(type == 'A' ? 36u : 40u)) return false;
        AddOrder a{read_header(p), be64(p + 11), static_cast<char>(p[19]), be32(p + 20),
                   {}, be32(p + 32)};
        read_stock(a.stock, p + 24);
        v.on_add_order(a);
        return true;
    }
    case 'E': {
        if (!need(31)) return false;
        v.on_executed(OrderExecuted{read_header(p), be64(p + 11), be32(p + 19), be64(p + 23)});
        return true;
    }
    case 'C': {
        if (!need(36)) return false;
        v.on_executed_with_price(OrderExecutedWithPrice{
            read_header(p), be64(p + 11), be32(p + 19), be64(p + 23),
            static_cast<char>(p[31]), be32(p + 32)});
        return true;
    }
    case 'X': {
        if (!need(23)) return false;
        v.on_cancel(OrderCancel{read_header(p), be64(p + 11), be32(p + 19)});
        return true;
    }
    case 'D': {
        if (!need(19)) return false;
        v.on_delete(OrderDelete{read_header(p), be64(p + 11)});
        return true;
    }
    case 'U': {
        if (!need(35)) return false;
        v.on_replace(OrderReplace{read_header(p), be64(p + 11), be64(p + 19), be32(p + 27),
                                  be32(p + 31)});
        return true;
    }
    case 'P': {
        if (!need(44)) return false;
        v.on_trade(Trade{read_header(p), be32(p + 20), be32(p + 32), be64(p + 36)});
        return true;
    }
    case 'Q': {
        if (!need(40)) return false;
        CrossTrade q{read_header(p), be64(p + 11), {}, be32(p + 27),
                     static_cast<char>(p[31 + 8])};
        read_stock(q.stock, p + 19);
        v.on_cross_trade(q);
        return true;
    }
    default:
        v.on_other(type);
        return true;
    }
}

// Incremental stream parser: feed arbitrary byte chunks, it re-frames the
// 2-byte-length-prefixed messages and dispatches complete ones.
template <ItchVisitor V>
class StreamParser {
public:
    explicit StreamParser(V& visitor) : visitor_(visitor) {}

    // Returns false on the first malformed message (parsing stops there).
    bool feed(const unsigned char* data, std::size_t len) {
        std::size_t used = 0;
        while (used < len) {
            if (pending_ > 0) { // finish a partial message
                const std::size_t take =
                    len - used < needed_ - pending_ ? len - used : needed_ - pending_;
                std::memcpy(buf_ + pending_, data + used, take);
                pending_ += take;
                used += take;
                if (pending_ < needed_) return true;
                if (!consume_buffered()) return false;
                continue;
            }
            if (len - used < 2) { // partial length prefix
                needed_ = 2;
                std::memcpy(buf_, data + used, len - used);
                pending_ = len - used;
                length_phase_ = true;
                return true;
            }
            const std::size_t msg_len = be16(data + used);
            if (msg_len == 0 || msg_len > sizeof(buf_) - 2) return false;
            if (len - used < 2 + msg_len) { // partial body: buffer prefix+body
                needed_ = 2 + msg_len;
                std::memcpy(buf_, data + used, len - used);
                pending_ = len - used;
                length_phase_ = false;
                return true;
            }
            if (!dispatch(data + used + 2, msg_len, visitor_)) return false;
            ++messages_;
            used += 2 + msg_len;
        }
        return true;
    }

    [[nodiscard]] std::uint64_t messages() const { return messages_; }

private:
    bool consume_buffered() {
        if (length_phase_) { // we only had the length; now know the body size
            const std::size_t msg_len = be16(buf_);
            if (msg_len == 0 || msg_len > sizeof(buf_) - 2) return false;
            needed_ = 2 + msg_len;
            length_phase_ = false;
            if (pending_ < needed_) return true; // keep filling
        }
        if (!dispatch(buf_ + 2, needed_ - 2, visitor_)) return false;
        ++messages_;
        pending_ = 0;
        needed_ = 0;
        return true;
    }

    V& visitor_;
    unsigned char buf_[512]{};
    std::size_t pending_ = 0;
    std::size_t needed_ = 0;
    bool length_phase_ = false;
    std::uint64_t messages_ = 0;
};

} // namespace matchbook::itch
