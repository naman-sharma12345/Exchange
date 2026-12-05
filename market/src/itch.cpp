#include "kx/market/itch.hpp"

#include "kx/win/error.hpp"
#include "kx/win/win.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <random>
#include <stdexcept>

namespace kx::market::itch {

namespace {

u64 be(const char* p, int n) {
    u64 v = 0;
    for (int i = 0; i < n; ++i) {
        v = (v << 8) | static_cast<u8>(p[i]);
    }
    return v;
}

void put_be(std::string& s, u64 v, int n) {
    for (int i = n - 1; i >= 0; --i) {
        s += static_cast<char>((v >> (8 * i)) & 0xFF);
    }
}

void put_stock(std::string& s, std::string_view stock) {
    for (std::size_t i = 0; i < 8; ++i) {
        s += i < stock.size() ? stock[i] : ' ';
    }
}

void copy_stock(char (&dst)[9], const char* src) {
    std::memcpy(dst, src, 8);
    dst[8] = '\0';
    for (int i = 7; i >= 0 && dst[i] == ' '; --i) {
        dst[i] = '\0';
    }
}

Header header_of(const char* p) {
    Header h;
    h.type = p[0];
    h.locate = static_cast<u16>(be(p + 1, 2));
    h.tracking = static_cast<u16>(be(p + 3, 2));
    h.timestamp_ns = be(p + 5, 6);
    return h;
}

std::size_t expected_length(char type) {
    switch (type) {
        case 'S': return 12;
        case 'R': return 39;
        case 'H': return 25;
        case 'Y': return 20;
        case 'L': return 26;
        case 'V': return 35;
        case 'W': return 12;
        case 'K': return 28;
        case 'J': return 35;
        case 'h': return 21;
        case 'A': return 36;
        case 'F': return 40;
        case 'E': return 31;
        case 'C': return 36;
        case 'X': return 23;
        case 'D': return 19;
        case 'U': return 35;
        case 'P': return 44;
        case 'Q': return 40;
        case 'B': return 19;
        case 'I': return 50;
        case 'N': return 20;
        case 'O': return 48;
        default: return 0;
    }
}

}  // namespace

bool decode(std::string_view m, const Handlers& hd, DecodeStats* st) {
    if (m.empty()) {
        return false;
    }
    const char type = m[0];
    const std::size_t want = expected_length(type);
    if (st != nullptr) {
        ++st->messages;
        st->bytes += m.size() + 2;
        ++st->by_type[static_cast<u8>(type) & 127];
    }
    if (want == 0) {
        if (st != nullptr) {
            ++st->unknown;
        }
        return true;  // unknown type: skip by length, like a real feed handler
    }
    if (m.size() < want) {
        return false;
    }
    const char* p = m.data();
    const Header h = header_of(p);
    switch (type) {
        case 'S':
            if (hd.system) {
                hd.system(SystemEvent{h, p[11]});
            }
            break;
        case 'R':
            if (hd.directory) {
                StockDirectory d;
                d.h = h;
                copy_stock(d.stock, p + 11);
                d.market_category = p[19];
                d.round_lot = static_cast<u32>(be(p + 21, 4));
                hd.directory(d);
            }
            break;
        case 'A':
        case 'F':
            if (hd.add) {
                AddOrder a;
                a.h = h;
                a.ref = be(p + 11, 8);
                a.side = p[19];
                a.shares = static_cast<u32>(be(p + 20, 4));
                copy_stock(a.stock, p + 24);
                a.price = static_cast<u32>(be(p + 32, 4));
                if (type == 'F') {
                    std::memcpy(a.mpid, p + 36, 4);
                }
                hd.add(a);
            }
            break;
        case 'E':
            if (hd.executed) {
                hd.executed(OrderExecuted{h, be(p + 11, 8), static_cast<u32>(be(p + 19, 4)), be(p + 23, 8)});
            }
            break;
        case 'C':
            if (hd.executed_price) {
                hd.executed_price(OrderExecutedWithPrice{h, be(p + 11, 8), static_cast<u32>(be(p + 19, 4)),
                                                         be(p + 23, 8), p[31], static_cast<u32>(be(p + 32, 4))});
            }
            break;
        case 'X':
            if (hd.cancel) {
                hd.cancel(OrderCancel{h, be(p + 11, 8), static_cast<u32>(be(p + 19, 4))});
            }
            break;
        case 'D':
            if (hd.del) {
                hd.del(OrderDelete{h, be(p + 11, 8)});
            }
            break;
        case 'U':
            if (hd.replace) {
                hd.replace(OrderReplace{h, be(p + 11, 8), be(p + 19, 8), static_cast<u32>(be(p + 27, 4)),
                                        static_cast<u32>(be(p + 31, 4))});
            }
            break;
        case 'P':
            if (hd.trade) {
                Trade t;
                t.h = h;
                t.ref = be(p + 11, 8);
                t.side = p[19];
                t.shares = static_cast<u32>(be(p + 20, 4));
                copy_stock(t.stock, p + 24);
                t.price = static_cast<u32>(be(p + 32, 4));
                t.match = be(p + 36, 8);
                hd.trade(t);
            }
            break;
        default:
            break;
    }
    return true;
}

DecodeStats decode_file(const std::filesystem::path& file, const Handlers& h, const std::function<bool()>& keep_going) {
    DecodeStats st;
    HANDLE f = ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        kx::win::throw_last_error("CreateFile(" + file.string() + ")");
    }
    LARGE_INTEGER size{};
    ::GetFileSizeEx(f, &size);
    if (size.QuadPart == 0) {
        ::CloseHandle(f);
        return st;
    }
    HANDLE map = ::CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (map == nullptr) {
        ::CloseHandle(f);
        kx::win::throw_last_error("CreateFileMapping(itch)");
    }
    const char* base = static_cast<const char*>(::MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
    if (base == nullptr) {
        ::CloseHandle(map);
        ::CloseHandle(f);
        kx::win::throw_last_error("MapViewOfFile(itch)");
    }
    const auto n = static_cast<u64>(size.QuadPart);
    u64 pos = 0;
    while (pos + 2 <= n) {
        const auto len = static_cast<std::size_t>(be(base + pos, 2));
        if (pos + 2 + len > n || len == 0) {
            break;  // truncated tail
        }
        decode(std::string_view(base + pos + 2, len), h, &st);
        pos += 2 + len;
        if (keep_going && (st.messages & 1023) == 0 && !keep_going()) {
            break;
        }
    }
    ::UnmapViewOfFile(base);
    ::CloseHandle(map);
    ::CloseHandle(f);
    return st;
}

// ----------------------------------------------------------------------------- Writer

Writer::Writer(const std::filesystem::path& file) {
    HANDLE f = ::CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        kx::win::throw_last_error("CreateFile(" + file.string() + ")");
    }
    file_ = f;
    buf_.reserve(1 << 20);
}

Writer::~Writer() {
    if (file_ != nullptr) {
        if (!buf_.empty()) {
            DWORD w = 0;
            ::WriteFile(file_, buf_.data(), static_cast<DWORD>(buf_.size()), &w, nullptr);
        }
        ::CloseHandle(file_);
    }
}

std::string Writer::header(char type, u16 locate, u64 ts) {
    std::string s;
    s += type;
    put_be(s, locate, 2);
    put_be(s, ++tracking_, 2);
    put_be(s, ts, 6);
    return s;
}

void Writer::emit(const std::string& body) {
    put_be(buf_, body.size(), 2);
    buf_ += body;
    ++messages_;
    bytes_ += body.size() + 2;
    if (buf_.size() > (1u << 20)) {
        DWORD w = 0;
        ::WriteFile(file_, buf_.data(), static_cast<DWORD>(buf_.size()), &w, nullptr);
        buf_.clear();
    }
}

void Writer::system_event(u64 ts, char event) {
    std::string s = header('S', 0, ts);
    s += event;
    emit(s);
}

void Writer::stock_directory(u64 ts, u16 locate, std::string_view stock, u32 round_lot) {
    std::string s = header('R', locate, ts);
    put_stock(s, stock);
    s += 'Q';            // market category: NASDAQ Global Select
    s += 'N';            // financial status: normal
    put_be(s, round_lot, 4);
    s += 'N';            // round lots only
    s += 'C';            // issue classification: common stock
    s += "Z ";           // issue subtype
    s += 'P';            // authenticity: production
    s += 'N';            // short sale threshold
    s += 'N';            // IPO flag
    s += '1';            // LULD tier
    s += 'N';            // ETP flag
    put_be(s, 0, 4);     // ETP leverage
    s += 'N';            // inverse
    emit(s);
}

void Writer::add(u64 ts, u16 locate, u64 ref, char side, u32 shares, std::string_view stock, u32 price, bool mpid) {
    std::string s = header(mpid ? 'F' : 'A', locate, ts);
    put_be(s, ref, 8);
    s += side;
    put_be(s, shares, 4);
    put_stock(s, stock);
    put_be(s, price, 4);
    if (mpid) {
        s += "KRNX";
    }
    emit(s);
}

void Writer::executed(u64 ts, u16 locate, u64 ref, u32 shares, u64 match) {
    std::string s = header('E', locate, ts);
    put_be(s, ref, 8);
    put_be(s, shares, 4);
    put_be(s, match, 8);
    emit(s);
}

void Writer::executed_price(u64 ts, u16 locate, u64 ref, u32 shares, u64 match, u32 price) {
    std::string s = header('C', locate, ts);
    put_be(s, ref, 8);
    put_be(s, shares, 4);
    put_be(s, match, 8);
    s += 'Y';
    put_be(s, price, 4);
    emit(s);
}

void Writer::cancel(u64 ts, u16 locate, u64 ref, u32 shares) {
    std::string s = header('X', locate, ts);
    put_be(s, ref, 8);
    put_be(s, shares, 4);
    emit(s);
}

void Writer::del(u64 ts, u16 locate, u64 ref) {
    std::string s = header('D', locate, ts);
    put_be(s, ref, 8);
    emit(s);
}

void Writer::replace(u64 ts, u16 locate, u64 old_ref, u64 new_ref, u32 shares, u32 price) {
    std::string s = header('U', locate, ts);
    put_be(s, old_ref, 8);
    put_be(s, new_ref, 8);
    put_be(s, shares, 4);
    put_be(s, price, 4);
    emit(s);
}

void Writer::trade(u64 ts, u16 locate, u64 ref, char side, u32 shares, std::string_view stock, u32 price, u64 match) {
    std::string s = header('P', locate, ts);
    put_be(s, ref, 8);
    s += side;
    put_be(s, shares, 4);
    put_stock(s, stock);
    put_be(s, price, 4);
    put_be(s, match, 8);
    emit(s);
}

// ----------------------------------------------------------------------------- Book

void Book::level_add(char side, u32 price, i64 delta) {
    if (side == 'B') {
        auto& v = bids_[price];
        v = static_cast<u64>(static_cast<i64>(v) + delta);
        if (v == 0) {
            bids_.erase(price);
        }
    } else {
        auto& v = asks_[price];
        v = static_cast<u64>(static_cast<i64>(v) + delta);
        if (v == 0) {
            asks_.erase(price);
        }
    }
}

void Book::add(const AddOrder& m) {
    orders_[m.ref] = Order{m.side, m.shares, m.price, m.h.locate};
    level_add(m.side, m.price, m.shares);
}

u32 Book::execute(u64 ref, u32 shares) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) {
        return 0;
    }
    const u32 n = std::min(shares, it->second.shares);
    const u32 px = it->second.price;
    level_add(it->second.side, px, -static_cast<i64>(n));
    it->second.shares -= n;
    if (it->second.shares == 0) {
        orders_.erase(it);
    }
    return px;
}

void Book::cancel(u64 ref, u32 shares) { execute(ref, shares); }

void Book::del(u64 ref) {
    auto it = orders_.find(ref);
    if (it != orders_.end()) {
        level_add(it->second.side, it->second.price, -static_cast<i64>(it->second.shares));
        orders_.erase(it);
    }
}

void Book::replace(const OrderReplace& m) {
    auto it = orders_.find(m.old_ref);
    if (it == orders_.end()) {
        return;
    }
    const Order o = it->second;
    del(m.old_ref);
    orders_[m.new_ref] = Order{o.side, m.shares, m.price, o.locate};
    level_add(o.side, m.price, m.shares);
}

std::optional<std::pair<u32, u64>> Book::best_bid() const {
    if (bids_.empty()) {
        return std::nullopt;
    }
    return *bids_.begin();
}

std::optional<std::pair<u32, u64>> Book::best_ask() const {
    if (asks_.empty()) {
        return std::nullopt;
    }
    return *asks_.begin();
}

std::vector<std::pair<u32, u64>> Book::depth(char side, std::size_t n) const {
    std::vector<std::pair<u32, u64>> out;
    if (side == 'B') {
        for (auto it = bids_.begin(); it != bids_.end() && out.size() < n; ++it) {
            out.push_back(*it);
        }
    } else {
        for (auto it = asks_.begin(); it != asks_.end() && out.size() < n; ++it) {
            out.push_back(*it);
        }
    }
    return out;
}

const Book::Order* Book::find(u64 ref) const {
    auto it = orders_.find(ref);
    return it == orders_.end() ? nullptr : &it->second;
}

// ----------------------------------------------------------------------------- synthesizer

SynthResult synthesize(const std::filesystem::path& file, const SynthOptions& o) {
    SynthResult res;
    std::mt19937_64 rng(o.seed);
    auto uni = [&] { return std::uniform_real_distribution<double>(0.0, 1.0)(rng); };
    const auto tick = static_cast<u32>(std::llround(o.tick * 10'000.0));
    const auto to_px = [&](double dollars) {
        return static_cast<u32>(std::max<long long>(tick, std::llround(dollars * 10'000.0 / tick) * tick));
    };
    Writer w(file);
    Book book;
    // FIFO queues per price level, so executions hit the oldest order at the best price.
    std::map<u32, std::deque<u64>, std::greater<>> bidq;
    std::map<u32, std::deque<u64>> askq;
    std::vector<u64> live;  // refs, for random picks (lazily cleaned)
    u64 ts = o.start_ns - 1'800'000'000'000ULL;
    u64 next_ref = 1;
    u64 match = 1;
    double mid = o.start_price;

    w.system_event(ts, 'O');  // start of messages
    w.stock_directory(ts + 1'000, o.locate, o.stock, 100);
    w.system_event(o.start_ns - 1'000, 'Q');  // start of market hours
    ts = o.start_ns;

    auto front = [&](auto& queues) -> std::optional<u64> {
        while (!queues.empty()) {
            auto& q = queues.begin()->second;
            while (!q.empty() && book.find(q.front()) == nullptr) {
                q.pop_front();
            }
            if (!q.empty()) {
                return q.front();
            }
            queues.erase(queues.begin());
        }
        return std::nullopt;
    };
    auto add = [&](char side, u32 px, u32 shares) {
        const auto bb = book.best_bid();
        const auto ba = book.best_ask();
        if (side == 'B' && ba && px >= ba->first) {
            px = ba->first - tick;
        }
        if (side == 'S' && bb && px <= bb->first) {
            px = bb->first + tick;
        }
        if (px < tick) {
            return;
        }
        const u64 ref = next_ref++;
        AddOrder a{};
        a.h.locate = o.locate;
        a.ref = ref;
        a.side = side;
        a.shares = shares;
        a.price = px;
        book.add(a);
        (side == 'B' ? bidq[px] : askq[px]).push_back(ref);
        live.push_back(ref);
        w.add(ts, o.locate, ref, side, shares, o.stock, px, uni() < 0.1);
        ++res.adds;
    };
    auto pick_live = [&]() -> std::optional<u64> {
        for (int tries = 0; tries < 8 && !live.empty(); ++tries) {
            const std::size_t i = static_cast<std::size_t>(rng() % live.size());
            const u64 ref = live[i];
            if (book.find(ref) != nullptr) {
                return ref;
            }
            live[i] = live.back();
            live.pop_back();
        }
        return std::nullopt;
    };
    auto execute_best = [&](char aggressor, u32 max_shares) {
        const auto ref = aggressor == 'B' ? front(askq) : front(bidq);
        if (!ref) {
            return;
        }
        const Book::Order* ord = book.find(*ref);
        const u32 n = std::min(ord->shares, max_shares);
        const u32 px = ord->price;
        if (uni() < 0.05) {
            w.executed_price(ts, o.locate, *ref, n, match++, px);
        } else {
            w.executed(ts, o.locate, *ref, n, match++);
        }
        book.execute(*ref, n);
        ++res.executions;
    };
    auto lot = [&]() -> u32 {
        const double u = uni();
        if (u < 0.15) {
            return 1 + static_cast<u32>(rng() % 99);  // odd lot
        }
        return 100u * (1 + static_cast<u32>(std::floor(-std::log(1.0 - uni()) * 2.0)));
    };

    // Seed the book around the starting price.
    for (int i = 1; i <= 15; ++i) {
        add('B', to_px(mid - o.tick * i), lot());
        add('S', to_px(mid + o.tick * i), lot());
    }
    std::normal_distribution<double> nd(0.0, 1.0);
    while (w.messages() < o.messages) {
        ts += static_cast<u64>(-std::log(1.0 - uni()) * static_cast<double>(o.mean_gap_ns)) + 1;
        mid *= std::exp(o.volatility * nd(rng));
        const auto bb = book.best_bid();
        const auto ba = book.best_ask();
        // Keep the visible book tracking the latent price: aggressive flow eats through stale levels.
        if (ba && to_px(mid) > ba->first + tick) {
            execute_best('B', 1'000'000);
            continue;
        }
        if (bb && to_px(mid) + tick < bb->first) {
            execute_best('S', 1'000'000);
            continue;
        }
        const double u = uni();
        if (u < 0.46 || book.orders() < 20) {
            const char side = uni() < 0.5 ? 'B' : 'S';
            const double k = std::floor(-std::log(1.0 - uni()) * 4.0);
            const double off = o.tick * (1.0 + k);
            add(side, to_px(side == 'B' ? mid - off : mid + off), lot());
        } else if (u < 0.68) {
            if (auto ref = pick_live()) {
                w.del(ts, o.locate, *ref);
                book.del(*ref);
                ++res.deletes;
            }
        } else if (u < 0.76) {
            if (auto ref = pick_live()) {
                const Book::Order* ord = book.find(*ref);
                if (ord->shares > 1) {
                    const u32 n = std::max<u32>(1, ord->shares / 2);
                    w.cancel(ts, o.locate, *ref, n);
                    book.cancel(*ref, n);
                    ++res.cancels;
                }
            }
        } else if (u < 0.83) {
            if (auto ref = pick_live()) {
                const Book::Order ord = *book.find(*ref);
                const double k = std::floor(-std::log(1.0 - uni()) * 3.0);
                u32 px = to_px(ord.side == 'B' ? mid - o.tick * (1 + k) : mid + o.tick * (1 + k));
                const auto bb2 = book.best_bid();
                const auto ba2 = book.best_ask();
                if (ord.side == 'B' && ba2 && px >= ba2->first) {
                    px = ba2->first - tick;
                }
                if (ord.side == 'S' && bb2 && px <= bb2->first) {
                    px = bb2->first + tick;
                }
                const u64 nref = next_ref++;
                OrderReplace r{};
                r.old_ref = *ref;
                r.new_ref = nref;
                r.shares = ord.shares;
                r.price = px;
                w.replace(ts, o.locate, *ref, nref, ord.shares, px);
                book.replace(r);
                (ord.side == 'B' ? bidq[px] : askq[px]).push_back(nref);
                live.push_back(nref);
                ++res.replaces;
            }
        } else if (u < 0.98) {
            execute_best(uni() < 0.5 ? 'B' : 'S', lot());
        } else {
            // Execution against a hidden (non-displayed) order.
            const auto bb3 = book.best_bid();
            const auto ba3 = book.best_ask();
            if (bb3 && ba3) {
                const u32 px = to_px((static_cast<double>(bb3->first) + static_cast<double>(ba3->first)) / 20'000.0);
                w.trade(ts, o.locate, 0, uni() < 0.5 ? 'B' : 'S', lot(), o.stock, px, match++);
                ++res.trades;
            }
        }
    }
    w.system_event(ts + 1'000, 'M');  // end of market hours
    w.system_event(ts + 2'000, 'E');  // end of system hours
    w.system_event(ts + 3'000, 'C');  // end of messages
    res.messages = w.messages();
    res.bytes = w.bytes();
    res.final_bid = book.best_bid() ? book.best_bid()->first : 0;
    res.final_ask = book.best_ask() ? book.best_ask()->first : 0;
    return res;
}

}  // namespace kx::market::itch
