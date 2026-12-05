#pragma once
// Accounts, positions and commit-charge risk (PLAN.md 3.5).
//
// An order is a resource request. Admitting it reserves the worst case it could cost:
//   buy  -> cash   (limit price x qty x tick value, plus the taker fee)
//   sell -> inventory lots
// exactly like Windows charging commit against the commit limit before handing out memory.
// Because the reservation is taken up front, settlement can never fail.
//
// Conservation: cash and inventory only move between accounts (fees go to account 0,
// the exchange), and are created only by Deposit / account creation ("minted").

#include "kx/core/types.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kx::core {

struct Position {
    Qty quantity{0};
    Qty reserved{0};       // lots promised to open sell orders
    Cash cost_basis{0};    // cash paid for the lots currently held
    Cash realized_pnl{0};
};

struct Account {
    AccountId id{0};
    std::array<char, 24> name{};
    Cash cash{0};
    Cash reserved_cash{0};  // promised to open buy orders
    Cash fees_paid{0};
    u64 trade_count{0};
    std::vector<Position> positions;  // indexed by symbol index
    std::vector<SessionId> sessions;  // live sessions of this account
};

class Ledger {
public:
    static constexpr AccountId kExchangeAccount = 0;

    Ledger();

    Account& account(AccountId id) { return accounts_.at(id); }
    const Account& account(AccountId id) const { return accounts_.at(id); }
    std::size_t account_count() const noexcept { return accounts_.size(); }
    const std::vector<Account>& accounts() const noexcept { return accounts_; }

    // Finds or creates an account; new accounts receive the given cash and per-symbol inventory.
    AccountId open_account(std::string_view name, Cash cash, const std::vector<Qty>& inventory);
    std::optional<AccountId> find_account(std::string_view name) const;

    void add_symbol(Qty default_inventory);  // gives every existing account the default inventory
    std::size_t symbol_count() const noexcept { return minted_qty_.size(); }

    void deposit_cash(AccountId id, Cash amount);
    void deposit_qty(AccountId id, std::size_t symbol, Qty amount);

    // Reservations. Return false (and change nothing) if the account cannot cover it.
    bool reserve_cash(AccountId id, Cash amount);
    void release_cash(AccountId id, Cash amount);
    bool reserve_qty(AccountId id, std::size_t symbol, Qty amount);
    void release_qty(AccountId id, std::size_t symbol, Qty amount);

    Cash available_cash(AccountId id) const { return accounts_.at(id).cash - accounts_.at(id).reserved_cash; }
    Qty available_qty(AccountId id, std::size_t symbol) const;

    // Moves cash and lots for one fill. The buyer's reservation for this fill
    // (buyer_release) and the seller's reserved lots are released here.
    void settle(AccountId buyer, AccountId seller, std::size_t symbol, Qty qty, Cash notional, Cash buyer_fee,
                Cash seller_fee, Cash buyer_release);

    Cash minted_cash() const noexcept { return minted_cash_; }
    Qty minted_qty(std::size_t symbol) const { return minted_qty_.at(symbol); }

    // Snapshot support.
    std::vector<Account>& mutable_accounts() noexcept { return accounts_; }
    void set_minted(Cash cash, std::vector<Qty> qty) {
        minted_cash_ = cash;
        minted_qty_ = std::move(qty);
    }
    const std::vector<Qty>& minted_qty_all() const noexcept { return minted_qty_; }
    void rebuild_index();

private:
    std::vector<Account> accounts_;
    std::unordered_map<std::string, AccountId> by_name_;
    Cash minted_cash_{0};
    std::vector<Qty> minted_qty_;
};

}  // namespace kx::core
