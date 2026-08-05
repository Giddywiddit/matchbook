#pragma once

// FIS-style actions: the faults themselves.
//
// Each action perturbs the op stream or the engine's execution for a
// bounded window [start_op, start_op + duration_ops), like a FIS action's
// duration. Faults are deterministic given the experiment seed.

#include "targets.hpp"

#include <cstdint>
#include <string>

namespace matchbook::fault {

enum class ActionKind {
    InjectLatency,    // matching-core: busy-spin N ns before each op
    DropMessage,      // order-gateway: drop 1-in-N ops
    ReorderMessages,  // order-gateway: shuffle ops inside a small window
    DuplicateMessage, // order-gateway: re-deliver 1-in-N ops
    FeedGap,          // market-data-feed: skip a contiguous op range
    SequenceReset,    // market-data-feed: restart the stream mid-run
                      //   (earlier ops re-delivered from the top)
    ClockSkew,        // matching-core: timestamps jump; latency samples
                      //   taken across the skew are corrupted upstream —
                      //   the monitor must survive nonsense samples
    CancelStorm,      // order-gateway: burst of cancels for random ids
    MalformedMessage, // order-gateway: zero-qty / oversized / duplicate-id
                      //   ops injected 1-in-N
};

[[nodiscard]] constexpr const char* to_string(ActionKind a) {
    switch (a) {
    case ActionKind::InjectLatency: return "inject-latency";
    case ActionKind::DropMessage: return "drop-message";
    case ActionKind::ReorderMessages: return "reorder-messages";
    case ActionKind::DuplicateMessage: return "duplicate-message";
    case ActionKind::FeedGap: return "feed-gap";
    case ActionKind::SequenceReset: return "sequence-reset";
    case ActionKind::ClockSkew: return "clock-skew";
    case ActionKind::CancelStorm: return "cancel-storm";
    case ActionKind::MalformedMessage: return "malformed-message";
    }
    return "?";
}

// Which target each action legitimately applies to (FIS validates
// action/resource-type pairs the same way).
[[nodiscard]] constexpr Target target_of(ActionKind a) {
    switch (a) {
    case ActionKind::InjectLatency:
    case ActionKind::ClockSkew: return Target::MatchingCore;
    case ActionKind::DropMessage:
    case ActionKind::ReorderMessages:
    case ActionKind::DuplicateMessage:
    case ActionKind::CancelStorm:
    case ActionKind::MalformedMessage: return Target::OrderGateway;
    case ActionKind::FeedGap:
    case ActionKind::SequenceReset: return Target::MarketDataFeed;
    }
    return Target::OrderGateway;
}

struct Action {
    ActionKind kind;
    std::uint64_t start_op = 0;    // fault window start (op index)
    std::uint64_t duration_ops = 0; // fault window length
    std::uint64_t param = 0;       // kind-specific:
                                   //   InjectLatency: stall ns per op
                                   //   Drop/Duplicate/Malformed: 1-in-N rate
                                   //   ReorderMessages: shuffle window size
                                   //   FeedGap: ops to skip
                                   //   SequenceReset: replay-from op index
                                   //   ClockSkew: skew ns applied to samples
                                   //   CancelStorm: storm length in ops
};

} // namespace matchbook::fault
