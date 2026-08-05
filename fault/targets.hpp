#pragma once

// FIS-style targets: what a fault action is applied to.
//
// Mirrors the publicly documented AWS Fault Injection Service model
// (https://docs.aws.amazon.com/fis/latest/userguide/what-is.html), where an
// experiment template pairs actions with the resources they hit. Here the
// "resources" are the stages of a single-process trading stack.

namespace matchbook::fault {

enum class Target {
    OrderGateway,   // the op stream entering the engine (drops, dupes,
                    // reorders, malformed ops happen here)
    MarketDataFeed, // the replayed feed itself (gaps, sequence resets)
    MatchingCore,   // the engine's execution (induced processing stalls)
    OrderPool,      // allocation subsystem (resting-order floods force
                    // pool growth / pressure)
};

[[nodiscard]] constexpr const char* to_string(Target t) {
    switch (t) {
    case Target::OrderGateway: return "order-gateway";
    case Target::MarketDataFeed: return "market-data-feed";
    case Target::MatchingCore: return "matching-core";
    case Target::OrderPool: return "order-pool";
    }
    return "?";
}

} // namespace matchbook::fault
