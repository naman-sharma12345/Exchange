#pragma once
// Read-only view of an instance's market-data pages (any process, any number of readers).

#include "kx/ipc/layout.hpp"
#include "kx/win/shared_section.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace kx::ipc {

class MarketView {
public:
    explicit MarketView(std::string_view instance)
        : section_(kx::win::SharedSection::open(section_name(instance, "md"))), md_(section_.as<MdSection>()) {}

    u32 symbol_count() const noexcept { return md_->symbol_count.load(std::memory_order_acquire); }
    const MdSymbol& symbol(u32 index) const noexcept { return md_->symbols[index]; }

    std::optional<u32> index_of(std::string_view name) const noexcept {
        for (u32 i = 0; i < symbol_count(); ++i) {
            if (name == std::string_view(md_->symbols[i].name)) {
                return i;
            }
        }
        return std::nullopt;
    }
    std::optional<u32> index_of_id(u32 symbol_id) const noexcept {
        for (u32 i = 0; i < symbol_count(); ++i) {
            if (md_->symbols[i].symbol_id == symbol_id) {
                return i;
            }
        }
        return std::nullopt;
    }
    bool read(u32 index, MdBook& out) const noexcept { return md_->books[index].read(out); }
    u64 version(u32 index) const noexcept { return md_->books[index].version(); }

private:
    kx::win::SharedSection section_;
    const MdSection* md_;
};

}  // namespace kx::ipc
