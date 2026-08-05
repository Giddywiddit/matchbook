#pragma once

// FIS-style experiment: a declarative (action × target × params ×
// stop-conditions) config executed against an op-stream replay, producing a
// resilience report.
//
// The model mirrors the PUBLICLY DOCUMENTED AWS Fault Injection Service
// concepts (experiment templates, actions, targets, stop conditions —
// see https://docs.aws.amazon.com/fis/latest/userguide/what-is.html);
// no non-public information is used or referenced.
//
// Semantics mirror AWS FIS: the fault runs for its window; stop-conditions
// are monitored throughout; if one trips, the fault is halted (experiment
// "stopped") and the run continues clean so the report can document
// recovery. Crash/abort anywhere fails the experiment.

#include "../include/engine.hpp"
#include "../include/replay.hpp"
#include "../tests/support/opgen.hpp"
#include "actions.hpp"
#include "stop_conditions.hpp"
#include "targets.hpp"

#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace matchbook::fault {

struct Experiment {
    std::string name;
    Action action;
    std::uint64_t slo_p99_ns = 2000; // latency stop-condition
    std::uint64_t seed = 1;          // fault randomness (deterministic)
};

struct Report {
    std::string name;
    std::string action;
    std::string target;

    // what the fault actually did
    std::uint64_t ops_delivered = 0;
    std::uint64_t ops_dropped = 0;
    std::uint64_t ops_duplicated = 0;
    std::uint64_t ops_reordered = 0;
    std::uint64_t ops_skipped_gap = 0;
    std::uint64_t ops_replayed_reset = 0;
    std::uint64_t malformed_injected = 0;
    std::uint64_t cancels_injected = 0;
    std::uint64_t rejects_seen = 0;

    // stop conditions
    std::uint64_t slo_limit_ns = 0;
    bool slo_tripped = false;
    std::uint64_t slo_trip_op = 0;       // delivered-op index at trip
    bool invariant_tripped = false;
    std::string invariant_reason;

    // recovery (after the fault window / after a trip halts the fault)
    bool recovered = false;
    std::uint64_t recovery_ops = 0;      // ops until rolling p99 back under SLO
    std::uint64_t p99_during_fault = 0;  // worst rolling p99 seen in-window
    std::uint64_t p99_at_end = 0;

    std::uint64_t final_state_hash = 0;
    std::uint64_t final_order_count = 0;
    bool completed = false; // ran to end of stream without crashing

    [[nodiscard]] bool passed() const {
        // An experiment passes when the engine survived (no crash, no
        // corruption) AND either the SLO held or the stop-condition fired
        // and the engine demonstrably recovered.
        return completed && !invariant_tripped && (!slo_tripped || recovered);
    }
};

namespace detail {

struct AlarmHandler {
    InvariantAlarm* alarm;
    bool current_rests = true;
    std::uint64_t rejects = 0;

    void on_accept(const Order& o) { alarm->on_accept(o, current_rests); }
    void on_fill(const Fill& f) { alarm->on_fill(f.maker_id, f.qty); }
    void on_cancel(OrderId id) { alarm->on_cancel(id); }
    void on_reject(OrderId, RejectReason) { ++rejects; }
};

inline void busy_spin_ns(std::uint64_t ns) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns);
    while (std::chrono::steady_clock::now() < until) {
    }
}

} // namespace detail

template <typename Book = OrderBook>
class ExperimentRunner {
public:
    // `stream` is the replayed market data (generated or ITCH-derived).
    Report run(const Experiment& exp, const std::vector<gen::Op>& stream) {
        Report rep;
        rep.name = exp.name;
        rep.action = to_string(exp.action.kind);
        rep.target = to_string(target_of(exp.action.kind));
        rep.slo_limit_ns = exp.slo_p99_ns;

        InvariantAlarm alarm;
        detail::AlarmHandler handler{&alarm};
        MatchingEngine<Book, detail::AlarmHandler> engine{handler};
        LatencySlo slo{exp.slo_p99_ns};
        std::mt19937_64 rng{exp.seed};

        const Action& a = exp.action;
        const std::uint64_t fault_end = a.start_op + a.duration_ops;
        bool fault_halted = false; // stop-condition fired -> fault stopped
        std::vector<gen::Op> reorder_buf;
        std::uint64_t recovery_countdown_start = 0;

        std::uint64_t i = 0;
        std::uint64_t replays_done = 0;
        while (i < stream.size()) {
            const bool in_window =
                !fault_halted && i >= a.start_op && i < fault_end;

            // ---- market-data-feed faults (stream-index manipulation) ----
            if (in_window && i == a.start_op) {
                if (a.kind == ActionKind::FeedGap) {
                    rep.ops_skipped_gap = a.param;
                    i += a.param; // hard gap: a range of the feed never arrives
                    continue;
                }
                if (a.kind == ActionKind::SequenceReset && replays_done == 0) {
                    ++replays_done;
                    rep.ops_replayed_reset = i - a.param;
                    i = a.param; // stream restarts from an earlier point
                    continue;
                }
            }

            gen::Op op = stream[i];
            ++i;

            // ---- order-gateway faults (per-op manipulation) ----
            if (in_window) {
                switch (a.kind) {
                case ActionKind::DropMessage:
                    if (rng() % a.param == 0) {
                        ++rep.ops_dropped;
                        continue;
                    }
                    break;
                case ActionKind::DuplicateMessage:
                    if (rng() % a.param == 0) {
                        ++rep.ops_duplicated;
                        deliver(engine, handler, alarm, slo, rep, op, 0);
                        // fall through to deliver it again below
                    }
                    break;
                case ActionKind::MalformedMessage:
                    if (rng() % a.param == 0) {
                        ++rep.malformed_injected;
                        switch (rng() % 3) {
                        case 0: op.qty = 0; break;
                        case 1: op.qty = kMaxQuantity + 1 + rng() % 100; break;
                        default: // duplicate-id add at a random price
                            op.kind = gen::Op::Kind::Limit;
                            op.qty = 1 + rng() % 100;
                            break;
                        }
                    }
                    break;
                case ActionKind::CancelStorm:
                    if (rep.cancels_injected < a.param) {
                        ++rep.cancels_injected;
                        gen::Op storm{gen::Op::Kind::Cancel,
                                      1 + rng() % (op.id + 1), Side::Buy, 0, 0};
                        deliver(engine, handler, alarm, slo, rep, storm, 0);
                    }
                    break;
                case ActionKind::ReorderMessages: {
                    reorder_buf.push_back(op);
                    if (reorder_buf.size() >= a.param) {
                        std::shuffle(reorder_buf.begin(), reorder_buf.end(), rng);
                        rep.ops_reordered += reorder_buf.size();
                        for (const auto& b : reorder_buf) {
                            deliver(engine, handler, alarm, slo, rep, b, 0);
                        }
                        reorder_buf.clear();
                    }
                    continue; // buffered, not delivered yet
                }
                default: break;
                }
            } else if (!reorder_buf.empty()) {
                // window ended: flush anything still buffered, in order
                for (const auto& b : reorder_buf) {
                    deliver(engine, handler, alarm, slo, rep, b, 0);
                }
                rep.ops_reordered += reorder_buf.size();
                reorder_buf.clear();
            }

            // ---- matching-core faults ----
            std::uint64_t stall_ns = 0;
            std::uint64_t skew_ns = 0;
            if (in_window && a.kind == ActionKind::InjectLatency) stall_ns = a.param;
            if (in_window && a.kind == ActionKind::ClockSkew) skew_ns = a.param;

            deliver(engine, handler, alarm, slo, rep, op, stall_ns, skew_ns);

            // ---- stop-condition monitoring ----
            if (rep.ops_delivered % 512 == 0 || in_window) {
                const auto p = slo.p99();
                if (p && in_window && *p > rep.p99_during_fault) rep.p99_during_fault = *p;
                if (!rep.slo_tripped && slo.tripped()) {
                    rep.slo_tripped = true;
                    rep.slo_trip_op = rep.ops_delivered;
                    fault_halted = true; // FIS stop-condition: halt the fault
                    recovery_countdown_start = rep.ops_delivered;
                }
            }
            if (rep.ops_delivered % 4096 == 0) {
                alarm.audit(engine.book());
                if (alarm.tripped()) break; // corruption: hard stop
            }
            if (rep.slo_tripped && !rep.recovered && !slo.tripped()) {
                rep.recovered = true;
                rep.recovery_ops = rep.ops_delivered - recovery_countdown_start;
            }
            if (!fault_halted && i >= fault_end && a.kind != ActionKind::ReorderMessages) {
                // window over naturally; nothing to do (kept for clarity)
            }
        }

        alarm.audit(engine.book());
        rep.invariant_tripped = alarm.tripped();
        rep.invariant_reason = alarm.reason();
        rep.rejects_seen = handler.rejects;
        if (const auto p = slo.p99()) rep.p99_at_end = *p;
        rep.final_state_hash = hash_book_state(engine.book().snapshot());
        rep.final_order_count = engine.book().order_count();
        rep.completed = true; // reaching here == no crash
        return rep;
    }

private:
    template <typename Engine>
    void deliver(Engine& engine, detail::AlarmHandler& handler, InvariantAlarm& alarm,
                 LatencySlo& slo, Report& rep, const gen::Op& op,
                 std::uint64_t stall_ns, std::uint64_t skew_ns = 0) {
        using K = gen::Op::Kind;
        handler.current_rests = op.kind != K::Market;

        // Same-price replace emits no events; capture the before-state so the
        // invariant model can be told about the in-place resize.
        std::optional<Order> before;
        if (op.kind == K::Replace) before = engine.book().get(op.id);
        const std::uint64_t rejects_before = handler.rejects;

        if (stall_ns > 0) detail::busy_spin_ns(stall_ns);
        const auto t0 = std::chrono::steady_clock::now();
        switch (op.kind) {
        case K::Limit: engine.submit_limit(op.id, op.side, op.price, op.qty); break;
        case K::Market: engine.submit_market(op.id, op.side, op.qty); break;
        case K::Cancel: engine.cancel(op.id); break;
        case K::Replace: engine.replace(op.id, op.price, op.qty); break;
        }
        const auto t1 = std::chrono::steady_clock::now();
        alarm.on_op_end();

        if (op.kind == K::Replace && before && before->price == op.price &&
            handler.rejects == rejects_before && before->qty != op.qty) {
            alarm.on_inplace_qty(op.id, op.qty);
        }

        // Sample = engine time + injected stall (InjectLatency models
        // upstream processing delay observed by the monitor) + skew
        // (ClockSkew corrupts the monitoring samples, not the engine).
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        slo.record(ns + stall_ns + skew_ns);
        ++rep.ops_delivered;
    }
};

} // namespace matchbook::fault
