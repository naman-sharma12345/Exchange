#include "kx/market/replayer.hpp"

#include <stdexcept>
#include <string>

namespace kx::market {

JournalReplayer::JournalReplayer(std::filesystem::path data_dir)
    : dir_(std::move(data_dir)), core_(std::make_unique<core::ExchangeCore>()) {}

u64 JournalReplayer::reset(u64 at_most) {
    core_ = std::make_unique<core::ExchangeCore>();
    seq_ = 0;
    checkpoint_seq_ = 0;
    applied_ = 0;
    if (auto cp = journal::load_latest_checkpoint(dir_, at_most)) {
        core_->restore(cp->snapshot);
        if (core_->state_hash() != cp->state_hash) {
            // A damaged checkpoint that passed its CRC is not worth trusting: start over.
            core_ = std::make_unique<core::ExchangeCore>();
        } else {
            seq_ = cp->seq;
            checkpoint_seq_ = cp->seq;
        }
    }
    return seq_;
}

journal::ScanResult JournalReplayer::run(u64 until, const Visitor& on_record) {
    bool stop = false;
    auto res = journal::scan(dir_, seq_, [&](const journal::JournalRecord& rec) {
        if (rec.seq() > until) {
            return false;
        }
        if (rec.seq() != seq_ + 1) {
            throw std::runtime_error("replay: journal gap at seq " + std::to_string(seq_ + 1));
        }
        out_.clear();
        core_->apply(rec.slot, out_);
        seq_ = rec.seq();
        ++applied_;
        if (on_record && !on_record(rec, out_)) {
            stop = true;
            return false;
        }
        return true;
    });
    (void)stop;
    return res;
}

}  // namespace kx::market
