// itch_rebuild: reconstruct the full L3 book from a NASDAQ ITCH 5.0 session
// file and print a reconciliation report.
//
//   itch_rebuild <file[.gz]> [--watch AAPL,MSFT,...]
//
// .gz input is streamed through `gzip -dc` (no decompressed copy on disk).

#include "book_builder.hpp"
#include "parser.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace matchbook;

namespace {

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t comma = s.find(',', start);
        const std::size_t end = comma == std::string::npos ? s.size() : comma;
        if (end > start) out.emplace_back(s.substr(start, end - start));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <itch-file[.gz]> [--watch SYM1,SYM2,...]\n", argv[0]);
        return 2;
    }
    const std::string path = argv[1];
    std::vector<std::string> watchlist = {"AAPL", "MSFT", "SPY", "TSLA", "AMD"};
    for (int i = 2; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--watch") == 0) watchlist = split_csv(argv[i + 1]);
    }

    FILE* in = nullptr;
    const bool gz = path.size() > 3 && path.compare(path.size() - 3, 3, ".gz") == 0;
    if (gz) {
        const std::string cmd = "gzip -dc '" + path + "'";
        in = popen(cmd.c_str(), "r");
    } else {
        in = std::fopen(path.c_str(), "rb");
    }
    if (in == nullptr) {
        std::fprintf(stderr, "cannot open %s\n", path.c_str());
        return 1;
    }

    itch::BookBuilder builder{watchlist};
    itch::StreamParser<itch::BookBuilder> parser{builder};

    const auto start = std::chrono::steady_clock::now();
    std::vector<unsigned char> buf(1 << 20);
    std::uint64_t bytes = 0;
    bool ok = true;
    while (true) {
        const std::size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n == 0) break;
        bytes += n;
        if (!parser.feed(buf.data(), n)) {
            std::fprintf(stderr, "malformed message after %llu messages\n",
                         static_cast<unsigned long long>(parser.messages()));
            ok = false;
            break;
        }
    }
    if (gz) pclose(in);
    else std::fclose(in);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    const itch::ReconStats& s = builder.finish();

    std::printf("=== itch_rebuild report: %s ===\n", path.c_str());
    std::printf("bytes=%llu messages=%llu parse+build=%.1fs (%.1fM msg/s)\n",
                static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(parser.messages()), secs,
                static_cast<double>(parser.messages()) / secs / 1e6);
    std::printf("\nmessage counts:\n");
    std::printf("  system_event=%llu stock_directory=%llu other_types=%llu\n",
                (unsigned long long)s.system_events, (unsigned long long)s.stock_directory,
                (unsigned long long)s.other);
    std::printf("  add=%llu execute=%llu execute_w_price=%llu cancel=%llu delete=%llu "
                "replace=%llu\n",
                (unsigned long long)s.adds, (unsigned long long)s.executes,
                (unsigned long long)s.executes_with_price, (unsigned long long)s.partial_cancels,
                (unsigned long long)s.deletes, (unsigned long long)s.replaces);
    std::printf("  hidden_trade=%llu cross_trade=%llu\n",
                (unsigned long long)s.trades_non_displayed, (unsigned long long)s.cross_trades);
    std::printf("\nreconciliation (displayable executions):\n");
    std::printf("  feed says:  count=%llu volume=%llu\n",
                (unsigned long long)s.exec_count_from_feed,
                (unsigned long long)s.exec_volume_from_feed);
    std::printf("  book derived: count=%llu volume=%llu  -> %s\n",
                (unsigned long long)s.exec_count_from_book,
                (unsigned long long)s.exec_volume_from_book,
                (s.exec_count_from_feed == s.exec_count_from_book &&
                 s.exec_volume_from_feed == s.exec_volume_from_book)
                    ? "MATCH"
                    : "MISMATCH");
    std::printf("  context: hidden_volume=%llu cross_volume=%llu\n",
                (unsigned long long)s.hidden_trade_volume,
                (unsigned long long)s.cross_trade_volume);
    std::printf("\nconsistency (must all be 0):\n");
    std::printf("  unknown_ref=%llu over_exec=%llu over_cancel=%llu duplicate_ref=%llu\n",
                (unsigned long long)s.unknown_ref, (unsigned long long)s.over_exec,
                (unsigned long long)s.over_cancel, (unsigned long long)s.duplicate_ref);
    std::printf("\nend of session: live_orders=%llu\n",
                (unsigned long long)s.live_orders_at_end);
    std::printf("\nwatchlist books (in-session top-of-book checks: %llu, crossed: %llu):\n",
                (unsigned long long)s.watch_checks,
                (unsigned long long)s.watch_crossed_in_session);
    for (const auto& [locate, book] : builder.watch_books()) {
        const auto bid = book.best_bid();
        const auto ask = book.best_ask();
        std::printf("  %-6s live_orders=%zu best_bid=%s best_ask=%s\n",
                    builder.watch_symbol(locate).c_str(), book.order_count(),
                    bid ? std::to_string(static_cast<double>(*bid) / 10000.0).c_str() : "-",
                    ask ? std::to_string(static_cast<double>(*ask) / 10000.0).c_str() : "-");
    }

    const bool clean = ok && s.unknown_ref == 0 && s.over_exec == 0 && s.over_cancel == 0 &&
                       s.duplicate_ref == 0 &&
                       s.exec_volume_from_feed == s.exec_volume_from_book;
    std::printf("\nresult: %s\n", clean ? "CLEAN RECONSTRUCTION" : "INCONSISTENCIES FOUND");
    return clean ? 0 : 1;
}
