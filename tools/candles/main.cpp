// kx-candles - builds OHLCV candles at 1s/1m/5m/15m/1h/4h/1d into sparse memory-mapped files.
//
//   kx-candles [--instance main] [--data data/main] [--quiet]
//
// Sources, in order of trust:
//   1. the journal: on start-up (and whenever the live feed may have missed something) the
//      journal is re-executed through a private copy of the matching core, which regenerates
//      exactly the trades the engine produced - candles can always be rebuilt from scratch;
//   2. the broadcast ring: live TradePrints, published only after their records are durable.
// Trade ids are global and dense, so a gap (an engine crash between durability and publishing,
// or a lapped reader) is detected and filled from the journal. Updates are idempotent per
// bucket (trade id watermark), so overlaps never double count.

#include "kx/ipc/broadcast.hpp"
#include "kx/ipc/layout.hpp"
#include "kx/ipc/market_view.hpp"
#include "kx/ipc/services.hpp"
#include "kx/market/candles.hpp"
#include "kx/market/replayer.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/crash.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/shutdown.hpp"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace fs = std::filesystem;
using namespace kx;
using schema::MsgType;
using schema::Slot;
using schema::TradePrint;
using schema::u32;
using schema::u64;

namespace {

struct Options {
    std::string instance{"main"};
    fs::path data;
    bool quiet{false};
};

class CandleService {
public:
    explicit CandleService(Options o)
        : o_(std::move(o)), store_(o_.data / "candles", true), replayer_(o_.data) {
        if (auto w = market::load_watermark(store_.root())) {
            wm_ = *w;
        }
        status_section_ = win::SharedSection::create_or_open(ipc::section_name(o_.instance, "candles"),
                                                             sizeof(ipc::CandleSection));
        status_ = status_section_.as<ipc::CandleSection>();
        if (status_section_.created() || status_->magic != ipc::kCandleStatusMagic) {
            new (status_) ipc::CandleSection{};
            status_->magic = ipc::kCandleStatusMagic;
        }
        st_.pid = win::current_pid();
        log("watermark: trade " + std::to_string(wm_.last_trade_id) + ", seq " + std::to_string(wm_.last_seq));
    }

    int run() {
        auto& stop = win::ShutdownSignal::instance();
        while (!stop.requested()) {
            if (!attach()) {
                publish(true);
                stop.wait(500);
                continue;
            }
            catch_up("start-up");
            serve();
        }
        save();
        log("stopped");
        return 0;
    }

private:
    bool attach() {
        try {
            if (!bsec_) {
                bsec_ = win::SharedSection::open(ipc::section_name(o_.instance, "bcast"));
            }
            if (!view_) {
                view_ = std::make_unique<ipc::MarketView>(o_.instance);
            }
            if (!reader_) {
                reader_ = std::make_unique<ipc::BroadcastReader>(bsec_.data(), o_.instance);
            }
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }

    std::string name_of(u32 symbol_id) {
        if (auto it = names_.find(symbol_id); it != names_.end()) {
            return it->second;
        }
        std::string n;
        if (view_) {
            if (auto i = view_->index_of_id(symbol_id)) {
                n = std::string(schema::get_str(view_->symbol(*i).name));
            }
        }
        if (n.empty()) {
            if (const core::Book* b = replayer_.core().book(symbol_id)) {
                n = b->cfg.name;
            }
        }
        if (!n.empty()) {
            names_[symbol_id] = n;
        }
        return n.empty() ? "SYM" + std::to_string(symbol_id) : n;
    }

    void apply_trade(const TradePrint& tp) {
        if (tp.trade_id <= wm_.last_trade_id) {
            ++st_.duplicates_skipped;
            return;
        }
        if (store_.add_trade(name_of(tp.symbol_id), tp.logical_time_ns, tp.price, tp.quantity, tp.trade_id)) {
            ++st_.trades_applied;
        } else {
            ++st_.duplicates_skipped;
        }
        wm_.last_trade_id = tp.trade_id;
        wm_.last_seq = std::max(wm_.last_seq, tp.seq);
    }

    // Re-executes the journal from the newest usable checkpoint and absorbs every trade the
    // live feed has not delivered yet.
    void catch_up(const char* why) {
        const win::Stopwatch sw;
        try {
            if (replayer_.seq() == 0 || replayer_.seq() > wm_.last_seq ||
                wm_.last_seq - replayer_.seq() > 200'000) {
                replayer_.reset(wm_.last_seq);
            }
            const u64 before = replayer_.records_applied();
            const auto res = replayer_.run(~u64{0}, [&](const journal::JournalRecord&, const core::Outputs& out) {
                for (const Slot& s : out.msgs) {
                    if (s.header.session_id == 0 && s.type() == MsgType::TradePrint) {
                        apply_trade(s.get<TradePrint>());
                    }
                }
                return true;
            });
            if (res.records > 0 && res.last_seq + 1 < wm_.last_seq) {
                // The journal is shorter than our watermark: the instance was reset. Start over.
                log("journal ends at " + std::to_string(res.last_seq) + " < watermark " +
                    std::to_string(wm_.last_seq) + ": instance was reset, rebuilding");
                wm_ = market::CandleWatermark{};
                replayer_.reset(0);
                replayer_.run(~u64{0}, [&](const journal::JournalRecord&, const core::Outputs& out) {
                    for (const Slot& s : out.msgs) {
                        if (s.header.session_id == 0 && s.type() == MsgType::TradePrint) {
                            apply_trade(s.get<TradePrint>());
                        }
                    }
                    return true;
                });
            }
            wm_.last_seq = std::max(wm_.last_seq, replayer_.seq());
            ++st_.catchups;
            st_.catchup_records += replayer_.records_applied() - before;
            log(std::string("catch-up (") + why + "): " + std::to_string(replayer_.records_applied() - before) +
                " records in " + std::to_string(static_cast<long long>(sw.elapsed_ms())) + " ms, trade " +
                std::to_string(wm_.last_trade_id));
        } catch (const std::exception& e) {
            log(std::string("catch-up failed: ") + e.what());
        }
        save();
    }

    void serve() {
        auto& stop = win::ShutdownSignal::instance();
        Slot buf[256];
        u64 last_save = win::now_ns();
        while (!stop.requested()) {
            const auto r = reader_->poll(buf);
            if (r.lost > 0) {
                st_.broadcast_lost += r.lost;
                catch_up("broadcast overrun");
            }
            for (std::size_t i = 0; i < r.count; ++i) {
                if (buf[i].type() != MsgType::TradePrint) {
                    continue;
                }
                const TradePrint tp = buf[i].get<TradePrint>();
                if (tp.trade_id > wm_.last_trade_id + 1 && wm_.last_trade_id != 0) {
                    ++st_.gaps;
                    catch_up("trade id gap");
                }
                apply_trade(tp);
            }
            const u64 now = win::now_ns();
            if (now - last_save > 1'000'000'000ULL) {
                save();
                last_save = now;
            }
            if (now - last_flush_ > 10'000'000'000ULL) {
                store_.flush();  // ask the memory manager to write dirty candle pages now
                last_flush_ = now;
            }
            publish(false);
            if (r.count == 0) {
                reader_->wait(100);
            }
        }
    }

    void save() {
        wm_.updated_ns = win::wall_clock_ns();
        try {
            market::save_watermark(store_.root(), wm_);
        } catch (...) {
        }
    }

    void publish(bool force) {
        const u64 now = win::now_ns();
        if (!force && now - last_pub_ < 250'000'000ULL) {
            return;
        }
        if (now - last_stats_ > 5'000'000'000ULL || last_stats_ == 0) {
            const auto s = store_.stats();
            st_.files = s.files;
            st_.logical_bytes = s.logical_bytes;
            st_.allocated_bytes = s.allocated_bytes;
            last_stats_ = now;
        }
        last_pub_ = now;
        st_.heartbeat_ns = win::wall_clock_ns();
        st_.last_trade_id = wm_.last_trade_id;
        st_.last_seq = wm_.last_seq;
        status_->status.write(st_);
    }

    void log(const std::string& line) const {
        if (!o_.quiet) {
            std::printf("[kx-candles] %s\n", line.c_str());
            std::fflush(stdout);
        }
    }

    Options o_;
    market::CandleStore store_;
    market::JournalReplayer replayer_;
    market::CandleWatermark wm_{};
    win::SharedSection bsec_;
    std::unique_ptr<ipc::MarketView> view_;
    std::unique_ptr<ipc::BroadcastReader> reader_;
    std::unordered_map<u32, std::string> names_;
    win::SharedSection status_section_;
    ipc::CandleSection* status_{nullptr};
    ipc::CandleServiceStatus st_{};
    u64 last_pub_{0};
    u64 last_stats_{0};
    u64 last_flush_{0};
};

}  // namespace

int main(int argc, char** argv) {
    Options o;
    bool data_given = false;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) {
                    throw std::runtime_error(a + " needs a value");
                }
                return argv[++i];
            };
            if (a == "--instance") {
                o.instance = next();
            } else if (a == "--data") {
                o.data = next();
                data_given = true;
            } else if (a == "--quiet") {
                o.quiet = true;
            } else {
                throw std::runtime_error("unknown option " + a);
            }
        }
        if (!data_given) {
            o.data = fs::path("data") / o.instance;
        }
        win::ShutdownSignal::instance();
        win::install_crash_handler(o.data / "dumps", "kx-candles");
        CandleService svc(o);
        return svc.run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-candles: %s\n", e.what());
        return 1;
    }
}
