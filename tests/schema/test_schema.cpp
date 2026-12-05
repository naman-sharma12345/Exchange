#include "kx_test.hpp"

#include "kx/schema/messages.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace kx::schema;

KX_TEST(message_sizes_are_fixed) {
    CHECK_EQ(sizeof(MessageHeader), 24u);
    CHECK_EQ(sizeof(NewOrder), 64u);
    CHECK_EQ(sizeof(CancelOrder), 16u);
    CHECK_EQ(sizeof(AmendOrder), 32u);
    CHECK_EQ(sizeof(Logon), 48u);
    CHECK_EQ(sizeof(AddSymbol), 96u);
    CHECK_EQ(sizeof(ExecReport), 80u);
    CHECK_EQ(sizeof(TradePrint), 64u);
    CHECK_EQ(sizeof(Tick), 8u);
    CHECK_EQ(sizeof(Slot), 128u);
    CHECK(max_message_size() <= kMaxPayload);
}

KX_TEST(message_types_and_names) {
    CHECK(NewOrder::kType == MsgType::NewOrder);
    CHECK_EQ(static_cast<int>(MsgType::ExecReport), 100);
    CHECK_EQ(to_string(MsgType::TradePrint), std::string_view{"TradePrint"});
    CHECK_EQ(to_string(static_cast<MsgType>(9999)), std::string_view{"?"});
    const MsgInfo* info = find_message(MsgType::CancelOrder);
    REQUIRE(info != nullptr);
    CHECK_EQ(info->size, sizeof(CancelOrder));
}

KX_TEST(enum_names_and_parsing) {
    CHECK_EQ(to_string(Side::Sell), std::string_view{"Sell"});
    CHECK_EQ(to_string(TimeInForce::FOK), std::string_view{"FOK"});
    CHECK_EQ(to_string(RejectReason::InsufficientCollateral), std::string_view{"InsufficientCollateral"});
    CHECK_EQ(to_string(static_cast<Side>(77)), std::string_view{"?"});
    CHECK(parse_enum<OrderType>("StopLimit") == OrderType::StopLimit);
    CHECK(!parse_enum<OrderType>("Nope").has_value());
}

KX_TEST(visit_fields_in_declaration_order) {
    NewOrder o{};
    o.price = 10'050;
    o.quantity = 3;
    o.side = Side::Buy;
    std::vector<std::string> names;
    visit_fields(o, [&](std::string_view name, const auto&) { names.emplace_back(name); });
    const std::vector<std::string> expected = {"price",          "quantity",   "stop_price",      "display_quantity",
                                               "client_order_id", "expire_time_ns", "symbol_id", "side",
                                               "order_type",     "time_in_force", "flags",     "stp_mode"};
    CHECK(names == expected);

    visit_fields(o, [](std::string_view name, auto& value) {
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(value)>, i64>) {
            if (name == "quantity") {
                value = 99;
            }
        }
    });
    CHECK_EQ(o.quantity, 99);

    ExecReport r{};
    int count = 0;
    visit_fields(r, [&](std::string_view name, const auto&) {
        CHECK(name != "reserved");
        ++count;
    });
    CHECK_EQ(count, 16);
}

KX_TEST(value_initialized_messages_are_all_zero) {
    ExecReport r{};
    const auto* bytes = reinterpret_cast<const unsigned char*>(&r);
    bool zero = true;
    for (std::size_t i = 0; i < sizeof(r); ++i) {
        zero = zero && bytes[i] == 0;
    }
    CHECK(zero);
}

KX_TEST(slots_round_trip_and_dispatch) {
    CancelOrder c{};
    c.client_order_id = 77;
    c.handle = 5;
    const Slot s = make_slot(c, 42);
    CHECK_EQ(s.header.session_id, 42u);
    CHECK(slot_is_well_formed(s));
    REQUIRE(s.as<CancelOrder>() != nullptr);
    CHECK_EQ(s.as<CancelOrder>()->client_order_id, 77u);
    CHECK(s.as<NewOrder>() == nullptr);

    int hits = 0;
    const bool ok = dispatch(s, [&](const auto& msg) {
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(msg)>, CancelOrder>) {
            CHECK_EQ(msg.handle, 5u);
            ++hits;
        }
    });
    CHECK(ok);
    CHECK_EQ(hits, 1);

    Slot bad = s;
    bad.header.length = 3;
    CHECK(!slot_is_well_formed(bad));
    CHECK(!dispatch(bad, [](const auto&) {}));
}

KX_TEST(fixed_strings) {
    Logon l{};
    set_str(l.username, "alice");
    CHECK_EQ(get_str(l.username), std::string_view{"alice"});
    set_str(l.username, "a-very-long-username-that-is-truncated");
    CHECK_EQ(get_str(l.username).size(), 24u);
}
