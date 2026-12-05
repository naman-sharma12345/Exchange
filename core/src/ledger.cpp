#include "kx/core/ledger.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace kx::core {

namespace {

std::array<char, 24> to_name(std::string_view s) {
    std::array<char, 24> n{};
    std::memcpy(n.data(), s.data(), std::min<std::size_t>(s.size(), n.size()));
    return n;
}

std::string name_key(const std::array<char, 24>& n) {
    std::size_t len = 0;
    while (len < n.size() && n[len] != '\0') {
        ++len;
    }
    return std::string(n.data(), len);
}

}  // namespace

Ledger::Ledger() {
    // Account 0 is the exchange itself: it collects fees.
    Account ex;
    ex.id = kExchangeAccount;
    ex.name = to_name("EXCHANGE");
    accounts_.push_back(std::move(ex));
    by_name_.emplace("EXCHANGE", kExchangeAccount);
}

AccountId Ledger::open_account(std::string_view name, Cash cash, const std::vector<Qty>& inventory) {
    const std::string key(name.substr(0, 24));
    if (auto it = by_name_.find(key); it != by_name_.end()) {
        return it->second;
    }
    Account a;
    a.id = static_cast<AccountId>(accounts_.size());
    a.name = to_name(key);
    a.positions.resize(minted_qty_.size());
    accounts_.push_back(std::move(a));
    by_name_.emplace(key, accounts_.back().id);
    const AccountId id = accounts_.back().id;
    deposit_cash(id, cash);
    for (std::size_t s = 0; s < inventory.size() && s < minted_qty_.size(); ++s) {
        deposit_qty(id, s, inventory[s]);
    }
    return id;
}

std::optional<AccountId> Ledger::find_account(std::string_view name) const {
    if (auto it = by_name_.find(std::string(name.substr(0, 24))); it != by_name_.end()) {
        return it->second;
    }
    return std::nullopt;
}

void Ledger::add_symbol(Qty default_inventory) {
    minted_qty_.push_back(0);
    const std::size_t s = minted_qty_.size() - 1;
    for (auto& a : accounts_) {
        a.positions.resize(minted_qty_.size());
        if (a.id != kExchangeAccount && default_inventory > 0) {
            deposit_qty(a.id, s, default_inventory);
        }
    }
}

void Ledger::deposit_cash(AccountId id, Cash amount) {
    accounts_.at(id).cash += amount;
    minted_cash_ += amount;
}

void Ledger::deposit_qty(AccountId id, std::size_t symbol, Qty amount) {
    accounts_.at(id).positions.at(symbol).quantity += amount;
    minted_qty_.at(symbol) += amount;
}

bool Ledger::reserve_cash(AccountId id, Cash amount) {
    Account& a = accounts_.at(id);
    if (amount < 0 || a.cash - a.reserved_cash < amount) {
        return false;
    }
    a.reserved_cash += amount;
    return true;
}

void Ledger::release_cash(AccountId id, Cash amount) {
    accounts_.at(id).reserved_cash -= amount;
}

Qty Ledger::available_qty(AccountId id, std::size_t symbol) const {
    const Position& p = accounts_.at(id).positions.at(symbol);
    return p.quantity - p.reserved;
}

bool Ledger::reserve_qty(AccountId id, std::size_t symbol, Qty amount) {
    Position& p = accounts_.at(id).positions.at(symbol);
    if (amount < 0 || p.quantity - p.reserved < amount) {
        return false;
    }
    p.reserved += amount;
    return true;
}

void Ledger::release_qty(AccountId id, std::size_t symbol, Qty amount) {
    accounts_.at(id).positions.at(symbol).reserved -= amount;
}

void Ledger::settle(AccountId buyer, AccountId seller, std::size_t symbol, Qty qty, Cash notional, Cash buyer_fee,
                    Cash seller_fee, Cash buyer_release) {
    Account& b = accounts_.at(buyer);
    Account& s = accounts_.at(seller);
    Account& ex = accounts_.at(kExchangeAccount);

    // Buyer: release this fill's reservation, pay notional + fee, receive lots.
    b.reserved_cash -= buyer_release;
    b.cash -= notional + buyer_fee;
    b.fees_paid += buyer_fee;
    Position& bp = b.positions.at(symbol);
    bp.quantity += qty;
    bp.cost_basis += notional;
    ++b.trade_count;

    // Seller: deliver reserved lots, receive notional - fee, realize P&L against average cost.
    Position& sp = s.positions.at(symbol);
    const Qty held_before = sp.quantity;
    Cash cost_out = 0;
    if (held_before > 0) {
        cost_out = static_cast<Cash>((static_cast<__int128>(sp.cost_basis) * qty) / held_before);
    }
    sp.reserved -= qty;
    sp.quantity -= qty;
    sp.cost_basis -= cost_out;
    sp.realized_pnl += (notional - seller_fee) - cost_out;
    s.cash += notional - seller_fee;
    s.fees_paid += seller_fee;
    ++s.trade_count;

    ex.cash += buyer_fee + seller_fee;
}

void Ledger::rebuild_index() {
    by_name_.clear();
    for (const auto& a : accounts_) {
        by_name_.emplace(name_key(a.name), a.id);
    }
}

}  // namespace kx::core
