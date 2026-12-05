#pragma once
// Re-executes an instance's journal through a private ExchangeCore - the same deterministic
// function the engine runs - to rebuild state at any sequence number (time travel), recompute
// derived data (candles), or audit the chain. Starts from the newest checkpoint at or before
// the requested point, so it never replays more than one checkpoint interval it does not need.

#include "kx/core/exchange.hpp"
#include "kx/journal/journal.hpp"

#include <filesystem>
#include <functional>
#include <memory>

namespace kx::market {

using core::u64;

class JournalReplayer {
public:
    explicit JournalReplayer(std::filesystem::path data_dir);

    // Resets to the newest checkpoint with seq <= at_most (or to an empty core). Returns its seq.
    u64 reset(u64 at_most);

    // Applies journal records after the current seq, up to and including 'until' (~0 = the end).
    // on_record sees each input and its outputs; return false to stop.
    using Visitor = std::function<bool(const journal::JournalRecord&, const core::Outputs&)>;
    journal::ScanResult run(u64 until, const Visitor& on_record = {});

    core::ExchangeCore& core() noexcept { return *core_; }
    u64 seq() const noexcept { return seq_; }
    u64 checkpoint_seq() const noexcept { return checkpoint_seq_; }
    u64 records_applied() const noexcept { return applied_; }

private:
    std::filesystem::path dir_;
    std::unique_ptr<core::ExchangeCore> core_;
    core::Outputs out_;
    u64 seq_{0};
    u64 checkpoint_seq_{0};
    u64 applied_{0};
};

}  // namespace kx::market
