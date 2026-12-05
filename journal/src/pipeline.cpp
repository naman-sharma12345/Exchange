#include "kx/journal/pipeline.hpp"

#include "kx/ipc/layout.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/thread.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace kx::journal {

std::string jring_event_name(std::string_view inst) { return std::string(inst) + ".jring"; }

// ----------------------------------------------------------------------------- JournalRing

JournalRing JournalRing::create(std::string_view inst, u32 capacity) {
    if (!std::has_single_bit(capacity)) {
        throw std::invalid_argument("journal ring capacity must be a power of two");
    }
    JournalRing r;
    r.section_ = kx::win::SharedSection::create_or_open(ipc::section_name(inst, "jring"), bytes_for(capacity));
    r.hdr_ = r.section_.as<JringHeader>();
    // A previous primary may have left the section behind (a promoted replica re-creates it):
    // reformat. Readers detect the reset through primary_epoch.
    const u64 epoch = r.hdr_->magic == kJringMagic ? r.hdr_->primary_epoch.load() + 1 : 1;
    std::memset(static_cast<void*>(r.hdr_), 0, bytes_for(capacity));
    new (r.hdr_) JringHeader{};
    r.hdr_->capacity = capacity;
    r.hdr_->primary_epoch.store(epoch);
    r.cells_ = reinterpret_cast<JringCell*>(r.hdr_ + 1);
    r.mask_ = capacity - 1;
    r.event_ = kx::win::Event::create(kx::win::ResetMode::Auto, false, jring_event_name(inst));
    std::atomic_thread_fence(std::memory_order_release);
    r.hdr_->magic = kJringMagic;
    return r;
}

JournalRing JournalRing::open(std::string_view inst) {
    JournalRing r;
    r.section_ = kx::win::SharedSection::open(ipc::section_name(inst, "jring"));
    r.hdr_ = r.section_.as<JringHeader>();
    if (r.hdr_->magic != kJringMagic) {
        throw std::runtime_error("journal ring not initialised");
    }
    r.cells_ = reinterpret_cast<JringCell*>(r.hdr_ + 1);
    r.mask_ = r.hdr_->capacity - 1;
    r.event_ = kx::win::Event::open(jring_event_name(inst));
    return r;
}

void JournalRing::publish(const JournalRecord* recs, std::size_t n) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
        const u64 seq = recs[i].seq();
        JringCell& c = cells_[seq & mask_];
        c.stamp.store(2 * seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        auto* dst = reinterpret_cast<u64*>(&c.rec);
        const auto* src = reinterpret_cast<const u64*>(&recs[i]);
        for (std::size_t w = 0; w < sizeof(JournalRecord) / 8; ++w) {
            std::atomic_ref<u64>(dst[w]).store(src[w], std::memory_order_relaxed);
        }
        c.stamp.store(2 * seq + 2, std::memory_order_release);
    }
    if (n > 0) {
        hdr_->last_seq.store(recs[n - 1].seq(), std::memory_order_release);
    }
}

void JournalRing::wake_reader() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (hdr_->reader_waiting.load(std::memory_order_relaxed) != 0) {
        event_.set();
    }
}

JournalRing::Read JournalRing::read(u64 seq, JournalRecord& out) const noexcept {
    if (seq > hdr_->last_seq.load(std::memory_order_acquire)) {
        return Read::NotYet;
    }
    const JringCell& c = cells_[seq & mask_];
    const u64 want = 2 * seq + 2;
    if (c.stamp.load(std::memory_order_acquire) != want) {
        return Read::Overrun;
    }
    auto* dst = reinterpret_cast<u64*>(&out);
    auto* src = const_cast<u64*>(reinterpret_cast<const u64*>(&c.rec));
    for (std::size_t w = 0; w < sizeof(JournalRecord) / 8; ++w) {
        dst[w] = std::atomic_ref<u64>(src[w]).load(std::memory_order_relaxed);
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    return c.stamp.load(std::memory_order_relaxed) == want ? Read::Ok : Read::Overrun;
}

bool JournalRing::wait(u64 seq, u32 timeout_ms) {
    auto ready = [&] { return hdr_->last_seq.load(std::memory_order_acquire) >= seq; };
    if (ready()) {
        return true;
    }
    hdr_->reader_waiting.store(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!ready()) {
        event_.wait(timeout_ms);
    }
    hdr_->reader_waiting.store(0, std::memory_order_relaxed);
    return ready();
}

// ----------------------------------------------------------------------------- pipeline

JournalPipeline::JournalPipeline(WriterOptions opts, u64 next_seq, const core::Digest256& chain, JournalRing* ring,
                                 std::function<void()> on_durable)
    : durability_(opts.durability),
      ring_(ring),
      on_durable_(std::move(on_durable)),
      queue_(1u << 16),
      submitted_(next_seq - 1),
      wake_(kx::win::Event::create(kx::win::ResetMode::Auto, false)) {
    durable_.store(next_seq - 1);
    chain_copy_ = chain;
    if (durability_ != Durability::None) {
        writer_ = std::make_unique<SegmentWriter>(std::move(opts), next_seq, chain);
    }
    thread_ = std::thread([this] { run(); });
}

JournalPipeline::~JournalPipeline() { stop(); }

void JournalPipeline::stop() {
    if (thread_.joinable()) {
        drain();
        stop_.store(true, std::memory_order_release);
        wake_.set();
        thread_.join();
    }
}

void JournalPipeline::submit(const JournalRecord& r) {
    while (!queue_.push(r)) {
        stats_.queue_full.fetch_add(1, std::memory_order_relaxed);
        wake_.set();
        std::this_thread::yield();
    }
    submitted_ = r.seq();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (journal_waiting_.load(std::memory_order_relaxed) != 0) {
        wake_.set();
    }
}

void JournalPipeline::drain() {
    while (durable_.load(std::memory_order_acquire) < submitted_) {
        wake_.set();
        ::Sleep(0);
    }
}

core::Digest256 JournalPipeline::chain() const {
    // Tiny spin lock: the journal thread updates the copy once per commit.
    u32 expected = 0;
    while (!chain_lock_.compare_exchange_weak(expected, 1, std::memory_order_acquire)) {
        expected = 0;
    }
    const core::Digest256 c = chain_copy_;
    chain_lock_.store(0, std::memory_order_release);
    return c;
}

void JournalPipeline::run() {
    kx::win::set_current_thread_name("kx-journal");
    std::vector<JournalRecord> batch(4096);
    core::Digest256 chain = chain_copy_;
    std::array<u64, 64> hist{};  // log2(ns) histogram of commit latency
    u64 hist_total = 0;
    while (true) {
        std::size_t n = queue_.pop(batch.data(), batch.size());
        if (n == 0) {
            if (stop_.load(std::memory_order_acquire)) {
                break;
            }
            journal_waiting_.store(1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (queue_.size() == 0 && !stop_.load(std::memory_order_acquire)) {
                wake_.wait(50);
            }
            journal_waiting_.store(0, std::memory_order_relaxed);
            continue;
        }
        const kx::win::Stopwatch sw;
        if (writer_) {
            for (std::size_t i = 0; i < n; ++i) {
                writer_->append(batch[i]);  // seals: chain + CRC
            }
            writer_->commit();
            chain = writer_->chain();
        } else {
            for (std::size_t i = 0; i < n; ++i) {
                chain = seal(batch[i], chain);
            }
        }
        const u64 ns = sw.elapsed_ns();
        ++hist[static_cast<std::size_t>(std::bit_width(ns))];
        ++hist_total;
        if (ring_ != nullptr) {
            ring_->publish(batch.data(), n);
            ring_->wake_reader();
        }
        {
            u32 expected = 0;
            while (!chain_lock_.compare_exchange_weak(expected, 1, std::memory_order_acquire)) {
                expected = 0;
            }
            chain_copy_ = chain;
            chain_lock_.store(0, std::memory_order_release);
        }
        durable_.store(batch[n - 1].seq(), std::memory_order_release);
        stats_.records.fetch_add(n, std::memory_order_relaxed);
        stats_.commits.fetch_add(1, std::memory_order_relaxed);
        stats_.bytes.fetch_add(n * sizeof(JournalRecord), std::memory_order_relaxed);
        stats_.group_total.fetch_add(n, std::memory_order_relaxed);
        if (ns > stats_.flush_max_ns.load(std::memory_order_relaxed)) {
            stats_.flush_max_ns.store(ns, std::memory_order_relaxed);
        }
        if ((hist_total & 63) == 0 || hist_total < 64) {
            auto pct = [&](double q) {
                const u64 target = static_cast<u64>(static_cast<double>(hist_total) * q);
                u64 acc = 0;
                for (std::size_t b = 0; b < hist.size(); ++b) {
                    acc += hist[b];
                    if (acc > target) {
                        return b == 0 ? u64{0} : (u64{1} << b);
                    }
                }
                return u64{0};
            };
            stats_.flush_p50_ns.store(pct(0.5), std::memory_order_relaxed);
            stats_.flush_p99_ns.store(pct(0.99), std::memory_order_relaxed);
        }
        if (on_durable_) {
            on_durable_();
        }
    }
}

}  // namespace kx::journal
