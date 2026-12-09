#include <gtest/gtest.h>
#include <venues/alpaca/alpaca_accounts.hpp>
#include <utils/fixed_string.hpp>

using namespace slick::sim;
using namespace slick::sim::alpaca;
using json = nlohmann::json;

namespace {

OrderResponse fill(const char *user, const char *symbol, Side side, double qty, double price) {
    OrderResponse response{};
    utils::copy_wire_field(response.user_id, user);
    utils::copy_wire_field(response.symbol, symbol);
    response.exec_type = ExecType::TRADE;
    response.side = side;
    response.last_qty = to_qty_t(qty);
    response.last_fill_price = to_price_t(price);
    return response;
}

class AlpacaAccountsTest : public ::testing::Test {
protected:
    std::shared_ptr<const VenueConfig> config_ =
        VenueConfig::from_json(json::parse(R"({"assets":[{"symbol":"AAPL"},{"symbol":"BTC/USD"}]})"));
    Accounts accounts_{100000.0};
};

}   // namespace

TEST_F(AlpacaAccountsTest, IgnoresAnythingButFills) {
    OrderResponse ack = fill("alice", "AAPL", Side::BUY, 10, 100);
    ack.exec_type = ExecType::NEW;
    EXPECT_FALSE(accounts_.apply(ack));
    EXPECT_DOUBLE_EQ(accounts_.cash("alice"), 100000.0);
    EXPECT_EQ(accounts_.position("alice", "AAPL"), nullptr);
}

TEST_F(AlpacaAccountsTest, BuysBlendTheAverageAndSellsKeepIt) {
    ASSERT_TRUE(accounts_.apply(fill("alice", "AAPL", Side::BUY, 10, 100)));
    ASSERT_TRUE(accounts_.apply(fill("alice", "AAPL", Side::BUY, 10, 110)));
    const auto *position = accounts_.position("alice", "AAPL");
    ASSERT_NE(position, nullptr);
    EXPECT_EQ(position->qty, to_qty_t(20));
    EXPECT_DOUBLE_EQ(position->avg_entry_price, 105.0);
    EXPECT_DOUBLE_EQ(accounts_.cash("alice"), 97900.0);

    accounts_.apply(fill("alice", "AAPL", Side::SELL, 5, 120));
    EXPECT_EQ(accounts_.position_qty("alice", "AAPL"), to_qty_t(15));
    EXPECT_DOUBLE_EQ(accounts_.position("alice", "AAPL")->avg_entry_price, 105.0);
    EXPECT_DOUBLE_EQ(accounts_.cash("alice"), 98500.0);
    EXPECT_DOUBLE_EQ(accounts_.last_price("AAPL"), 120.0);
}

TEST_F(AlpacaAccountsTest, FlippingThroughZeroRestartsTheAverage) {
    accounts_.apply(fill("alice", "AAPL", Side::BUY, 10, 100));
    accounts_.apply(fill("alice", "AAPL", Side::SELL, 15, 120));
    const auto *position = accounts_.position("alice", "AAPL");
    ASSERT_NE(position, nullptr);
    EXPECT_EQ(position->qty, to_qty_t(-5));
    EXPECT_DOUBLE_EQ(position->avg_entry_price, 120.0);

    const json body = accounts_.to_alpaca_position("AAPL", *position, *config_);
    EXPECT_EQ(body["side"], "short");
    EXPECT_EQ(body["qty"], "-5");
    EXPECT_EQ(body["avg_entry_price"], "120");
}

TEST_F(AlpacaAccountsTest, FlatPositionsDisappear) {
    accounts_.apply(fill("alice", "BTC/USD", Side::BUY, 0.5, 60000));
    accounts_.apply(fill("alice", "BTC/USD", Side::SELL, 0.5, 61000));
    EXPECT_EQ(accounts_.position("alice", "BTC/USD"), nullptr);
    EXPECT_TRUE(accounts_.to_alpaca_positions("alice", *config_).empty());
    EXPECT_DOUBLE_EQ(accounts_.cash("alice"), 100500.0);
}

TEST_F(AlpacaAccountsTest, EquityMarksPositionsAtTheLastTrade) {
    accounts_.apply(fill("alice", "AAPL", Side::BUY, 10, 100));
    accounts_.apply(fill("bob", "AAPL", Side::SELL, 10, 100));
    accounts_.apply(fill("carol", "AAPL", Side::BUY, 1, 110));   // moves the mark to 110

    const json alice = accounts_.to_alpaca_account("alice", *config_, 0, 0);
    EXPECT_EQ(alice["id"], stable_uuid("account:alice"));
    EXPECT_EQ(alice["status"], "ACTIVE");
    EXPECT_EQ(alice["cash"], "99000");
    EXPECT_EQ(alice["buying_power"], "99000");
    EXPECT_EQ(alice["long_market_value"], "1100");
    EXPECT_EQ(alice["short_market_value"], "0");
    EXPECT_EQ(alice["equity"], "100100");
    EXPECT_EQ(alice["options_approved_level"], 0);

    const json bob = accounts_.to_alpaca_account("bob", *config_, 0, 0);
    EXPECT_EQ(bob["short_market_value"], "-1100");
    EXPECT_EQ(bob["equity"], "99900");

    const json positions = accounts_.to_alpaca_positions("bob", *config_);
    ASSERT_EQ(positions.size(), 1u);
    EXPECT_EQ(positions[0]["symbol"], "AAPL");
    EXPECT_EQ(positions[0]["exchange"], "NASDAQ");
    EXPECT_EQ(positions[0]["current_price"], "110");
    EXPECT_EQ(positions[0]["market_value"], "-1100");
    EXPECT_EQ(positions[0]["cost_basis"], "-1000");
    EXPECT_EQ(positions[0]["unrealized_pl"], "-100");
    EXPECT_EQ(positions[0]["unrealized_plpc"], "-0.1");

    // A user with no fills starts with the configured cash.
    EXPECT_EQ(json(accounts_.to_alpaca_account("dave", *config_, 0, 0))["equity"], "100000");
}

// Money goes out to the cent, as Alpaca sends it, and a P/L ratio with every digit.
TEST_F(AlpacaAccountsTest, RatiosKeepEveryDigitAndMoneyTheCent) {
    accounts_.apply(fill("alice", "AAPL", Side::BUY, 3, 33.333));   // cash 99900.001
    EXPECT_EQ(json(accounts_.to_alpaca_account("alice", *config_, 0, 0))["cash"], "99900");

    accounts_.apply(fill("bob", "BTC/USD", Side::BUY, 1, 3));
    accounts_.apply(fill("carol", "BTC/USD", Side::BUY, 1, 4));   // marks bob's coin at 4
    const json position = accounts_.to_alpaca_position("BTC/USD", *accounts_.position("bob", "BTC/USD"), *config_);
    EXPECT_EQ(position["unrealized_pl"], "1");
    EXPECT_EQ(position["unrealized_plpc"], "0.3333333333333333");
    EXPECT_EQ(std::stod(position["unrealized_plpc"].get<std::string>()), 1.0 / 3);
}
