// ITCH parser + book-builder tests over hand-crafted binary messages,
// including chunked delivery through the stream re-framer.

#include "../../itch/book_builder.hpp"
#include "../../itch/parser.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

using namespace matchbook;
using namespace matchbook::itch;

namespace {

// Big-endian emitters.
void put16(std::vector<unsigned char>& b, std::uint16_t v) {
    b.push_back(static_cast<unsigned char>(v >> 8));
    b.push_back(static_cast<unsigned char>(v));
}
void put32(std::vector<unsigned char>& b, std::uint32_t v) {
    put16(b, static_cast<std::uint16_t>(v >> 16));
    put16(b, static_cast<std::uint16_t>(v));
}
void put48(std::vector<unsigned char>& b, std::uint64_t v) {
    put16(b, static_cast<std::uint16_t>(v >> 32));
    put32(b, static_cast<std::uint32_t>(v));
}
void put64(std::vector<unsigned char>& b, std::uint64_t v) {
    put32(b, static_cast<std::uint32_t>(v >> 32));
    put32(b, static_cast<std::uint32_t>(v));
}
void put_stock(std::vector<unsigned char>& b, const char* s) {
    std::size_t i = 0;
    for (; s[i] != '\0' && i < 8; ++i) b.push_back(static_cast<unsigned char>(s[i]));
    for (; i < 8; ++i) b.push_back(' ');
}

void header(std::vector<unsigned char>& b, char type, std::uint16_t locate,
            std::uint64_t ts) {
    b.push_back(static_cast<unsigned char>(type));
    put16(b, locate);
    put16(b, 0); // tracking
    put48(b, ts);
}

// Wraps a message body with its 2-byte length prefix.
void frame(std::vector<unsigned char>& out, const std::vector<unsigned char>& msg) {
    put16(out, static_cast<std::uint16_t>(msg.size()));
    out.insert(out.end(), msg.begin(), msg.end());
}

std::vector<unsigned char> msg_system(char code) {
    std::vector<unsigned char> m;
    header(m, 'S', 0, 1);
    m.push_back(static_cast<unsigned char>(code));
    return m;
}

std::vector<unsigned char> msg_directory(std::uint16_t locate, const char* stock) {
    std::vector<unsigned char> m;
    header(m, 'R', locate, 2);
    put_stock(m, stock);
    while (m.size() < 39) m.push_back(0); // remaining directory fields unused
    return m;
}

std::vector<unsigned char> msg_add(std::uint16_t locate, std::uint64_t ref, char side,
                                   std::uint32_t shares, const char* stock,
                                   std::uint32_t price) {
    std::vector<unsigned char> m;
    header(m, 'A', locate, 3);
    put64(m, ref);
    m.push_back(static_cast<unsigned char>(side));
    put32(m, shares);
    put_stock(m, stock);
    put32(m, price);
    return m;
}

std::vector<unsigned char> msg_exec(std::uint16_t locate, std::uint64_t ref,
                                    std::uint32_t shares) {
    std::vector<unsigned char> m;
    header(m, 'E', locate, 4);
    put64(m, ref);
    put32(m, shares);
    put64(m, 777); // match number
    return m;
}

std::vector<unsigned char> msg_cancel(std::uint16_t locate, std::uint64_t ref,
                                      std::uint32_t shares) {
    std::vector<unsigned char> m;
    header(m, 'X', locate, 5);
    put64(m, ref);
    put32(m, shares);
    return m;
}

std::vector<unsigned char> msg_delete(std::uint16_t locate, std::uint64_t ref) {
    std::vector<unsigned char> m;
    header(m, 'D', locate, 6);
    put64(m, ref);
    return m;
}

std::vector<unsigned char> msg_replace(std::uint16_t locate, std::uint64_t old_ref,
                                       std::uint64_t new_ref, std::uint32_t shares,
                                       std::uint32_t price) {
    std::vector<unsigned char> m;
    header(m, 'U', locate, 7);
    put64(m, old_ref);
    put64(m, new_ref);
    put32(m, shares);
    put32(m, price);
    return m;
}

std::vector<unsigned char> session_bytes() {
    std::vector<unsigned char> f;
    frame(f, msg_system('Q'));                              // market open
    frame(f, msg_directory(1, "AAPL"));
    frame(f, msg_add(1, 100, 'B', 500, "AAPL", 2'900'000)); // bid 290.0000
    frame(f, msg_add(1, 101, 'S', 300, "AAPL", 2'900'500)); // ask 290.0500
    frame(f, msg_exec(1, 100, 200));                        // 200 executed
    frame(f, msg_cancel(1, 100, 100));                      // 100 cancelled
    frame(f, msg_replace(1, 101, 102, 400, 2'901'000));     // moved to 290.10
    frame(f, msg_delete(1, 102));
    frame(f, msg_system('M'));                              // market close
    return f;
}

} // namespace

TEST_CASE("itch: parse + rebuild a crafted session, one shot") {
    BookBuilder builder{{"AAPL"}};
    StreamParser<BookBuilder> parser{builder};
    const auto bytes = session_bytes();
    REQUIRE(parser.feed(bytes.data(), bytes.size()));
    REQUIRE(parser.messages() == 9);

    const ReconStats& s = builder.finish();
    CHECK(s.adds == 2);
    CHECK(s.executes == 1);
    CHECK(s.partial_cancels == 1);
    CHECK(s.replaces == 1);
    CHECK(s.deletes == 1);
    CHECK(s.unknown_ref == 0);
    CHECK(s.over_exec == 0);
    CHECK(s.over_cancel == 0);
    CHECK(s.duplicate_ref == 0);
    CHECK(s.exec_volume_from_feed == 200);
    CHECK(s.exec_volume_from_book == 200);
    CHECK(s.exec_count_from_feed == s.exec_count_from_book);
    CHECK(s.watch_crossed_in_session == 0);

    // End state: order 100 has 500-200-100=200 left; 101 replaced by 102
    // which was deleted -> exactly one live order.
    CHECK(s.live_orders_at_end == 1);
    REQUIRE(builder.watch_books().size() == 1);
    const MapBook& book = builder.watch_books().begin()->second;
    REQUIRE(book.order_count() == 1);
    const auto rest = book.get(100);
    REQUIRE(rest.has_value());
    CHECK(rest->qty == 200);
    CHECK(rest->price == 2'900'000);
    CHECK(book.best_ask() == std::nullopt);
}

TEST_CASE("itch: stream re-framing survives 1-byte chunk delivery") {
    BookBuilder builder{{"AAPL"}};
    StreamParser<BookBuilder> parser{builder};
    const auto bytes = session_bytes();
    for (unsigned char byte : bytes) {
        REQUIRE(parser.feed(&byte, 1)); // worst-case fragmentation
    }
    REQUIRE(parser.messages() == 9);
    const ReconStats& s = builder.finish();
    CHECK(s.unknown_ref == 0);
    CHECK(s.exec_volume_from_book == 200);
    CHECK(s.live_orders_at_end == 1);
}

TEST_CASE("itch: unknown refs and over-execution are counted, not fatal") {
    BookBuilder builder{{}};
    StreamParser<BookBuilder> parser{builder};
    std::vector<unsigned char> f;
    frame(f, msg_add(2, 200, 'B', 100, "MSFT", 1'500'000));
    frame(f, msg_exec(2, 999, 50));  // unknown ref
    frame(f, msg_exec(2, 200, 150)); // over-execution (only 100 live)
    REQUIRE(parser.feed(f.data(), f.size()));
    const ReconStats& s = builder.finish();
    CHECK(s.unknown_ref == 1);
    CHECK(s.over_exec == 1);
    CHECK(s.exec_volume_from_book == 100); // clamped
    CHECK(s.live_orders_at_end == 0);
}
