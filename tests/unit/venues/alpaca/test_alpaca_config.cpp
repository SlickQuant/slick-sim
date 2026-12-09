#include <gtest/gtest.h>
#include <venues/alpaca/alpaca_config.hpp>
#include <nlohmann/json.hpp>
#include <stdexcept>

using namespace slick::sim;
using namespace slick::sim::alpaca;
using json = nlohmann::json;

namespace {

constexpr int64_t M = DOUBLE_MULTIPLIER;

json sample() {
    return json::parse(R"({
        "assets": [
            {"symbol": "AAPL"},
            {"symbol": "BTC/USD", "min_order_size": "0.0001", "min_trade_increment": 0.0001, "price_increment": "1"},
            {"symbol": "XYZ", "class": "us_equity", "fractionable": false, "tradable": false, "exchange": "NYSE"}
        ],
        "api_keys": {"alice": "s1"},
        "account": {"initial_cash": 50000},
        "clock": {"is_open": false}
    })");
}

}   // namespace

TEST(AlpacaConfigTest, ParsesAssetsWithClassDefaults) {
    const auto config = VenueConfig::from_json(sample());
    ASSERT_EQ(config->assets.size(), 3u);

    const Asset *aapl = config->find("AAPL");
    ASSERT_NE(aapl, nullptr);
    EXPECT_EQ(aapl->asset_class, sdk::asset_class::us_equity);
    EXPECT_EQ(aapl->exchange, sdk::asset_exchange::nasdaq);
    EXPECT_TRUE(aapl->shortable);
    EXPECT_TRUE(aapl->fractionable);
    EXPECT_EQ(aapl->id, stable_uuid("AAPL"));

    const Asset *btc = config->find("BTC/USD");
    ASSERT_NE(btc, nullptr);
    EXPECT_TRUE(btc->is_crypto());
    EXPECT_EQ(btc->exchange, sdk::asset_exchange::crypto);
    EXPECT_FALSE(btc->shortable);
    EXPECT_FALSE(btc->marginable);
    EXPECT_EQ(btc->min_order_size, 10'000);
    EXPECT_EQ(btc->min_trade_increment, 10'000);
    EXPECT_EQ(btc->price_increment, M);
    EXPECT_EQ(config->find("BTCUSD"), btc);   // the alias Alpaca also accepts
    EXPECT_EQ(config->find("ETH/USD"), nullptr);

    const Asset *xyz = config->find("XYZ");
    ASSERT_NE(xyz, nullptr);
    EXPECT_FALSE(xyz->tradable);
    EXPECT_FALSE(xyz->fractionable);
    EXPECT_EQ(xyz->exchange, sdk::asset_exchange::nyse);

    EXPECT_DOUBLE_EQ(config->initial_cash, 50000.0);
    EXPECT_FALSE(config->clock_is_open);
}

TEST(AlpacaConfigTest, AssetJsonCarriesCryptoIncrements) {
    const auto config = VenueConfig::from_json(sample());
    const json aapl = config->find("AAPL")->to_alpaca();
    EXPECT_EQ(aapl["class"], "us_equity");
    EXPECT_EQ(aapl["exchange"], "NASDAQ");
    EXPECT_EQ(aapl["status"], "active");
    EXPECT_EQ(aapl["maintenance_margin_requirement"], 30);
    EXPECT_FALSE(aapl.contains("min_order_size"));

    const json btc = config->find("BTC/USD")->to_alpaca();
    EXPECT_EQ(btc["class"], "crypto");
    EXPECT_EQ(btc["exchange"], "CRYPTO");
    EXPECT_EQ(btc["margin_requirement_long"], "100");
    EXPECT_EQ(btc["min_order_size"], "0.0001");
    EXPECT_EQ(btc["price_increment"], "1");
}

TEST(AlpacaConfigTest, TickFollowsTheSubPennyRule) {
    const auto config = VenueConfig::from_json(sample());
    const Asset *aapl = config->find("AAPL");
    EXPECT_EQ(aapl->tick_for(5 * M), M / 100);
    EXPECT_EQ(aapl->tick_for(M), M / 100);
    EXPECT_EQ(aapl->tick_for(M / 2), M / 10'000);
    EXPECT_EQ(config->find("BTC/USD")->tick_for(M / 2), M);
}

TEST(AlpacaConfigTest, AuthorizesConfiguredKeysOnly) {
    const auto config = VenueConfig::from_json(sample());
    EXPECT_TRUE(config->authorized("alice", "s1"));
    EXPECT_FALSE(config->authorized("alice", "wrong"));
    EXPECT_FALSE(config->authorized("bob", "s1"));
    EXPECT_FALSE(config->authorized("", ""));

    const auto open = VenueConfig::from_json(json::parse(R"({"assets":[]})"));
    EXPECT_TRUE(open->authorized("anyone", ""));
    EXPECT_FALSE(open->authorized("", "x"));
}

TEST(AlpacaConfigTest, RejectsBadConfig) {
    for (const char *text : {
             R"({"assets":{}})",
             R"({"assets":[{"symbol":""}]})",
             R"({"assets":[{"symbol":"A B"}]})",
             R"({"assets":[{"symbol":"ABCDEFGHIJKLMNOPQRSTUVWXYZ012345"}]})",
             R"({"assets":[{"symbol":"AAPL"},{"symbol":"AAPL"}]})",
             R"({"assets":[{"symbol":"AAPL","class":"option"}]})",
             R"({"assets":[{"symbol":"AAPL","class":"us_option"}]})",
             R"({"assets":[{"symbol":"AAPL","exchange":"IEX"}]})",
             R"({"assets":[{"symbol":"AAPL","exchange":""}]})",
             R"({"assets":[{"symbol":"BTC/USD","min_order_size":"-1"}]})",
             R"({"assets":[{"symbol":"BTC/USD","min_order_size":-1}]})",
             R"({"assets":[{"symbol":"BTC/USD","price_increment":"abc"}]})",
             R"({"api_keys":{"alice":5}})",
             R"({"api_keys":{"0123456789012345678901234567890123456789":"s"}})",
         }) {
        EXPECT_THROW(VenueConfig::from_json(json::parse(text)), std::runtime_error) << text;
    }
}

TEST(AlpacaConfigTest, StableUuidIsDeterministicAndShaped) {
    const auto id = stable_uuid("AAPL");
    EXPECT_EQ(id, stable_uuid("AAPL"));
    EXPECT_NE(id, stable_uuid("MSFT"));
    ASSERT_EQ(id.size(), 36u);
    for (const size_t dash : {8u, 13u, 18u, 23u}) {
        EXPECT_EQ(id[dash], '-');
    }
    EXPECT_EQ(id[14], '4');
}

TEST(AlpacaConfigTest, ParseFixedIsStrict) {
    int64_t value = 0;
    EXPECT_TRUE(parse_fixed("10", value));
    EXPECT_EQ(value, 10 * M);
    EXPECT_TRUE(parse_fixed("0.5", value));
    EXPECT_EQ(value, M / 2);
    EXPECT_TRUE(parse_fixed("123.45678901", value));
    EXPECT_EQ(value, 123 * M + 45'678'901);
    EXPECT_TRUE(parse_fixed("1.000000000", value));   // zeros past the 8th place are exact
    EXPECT_EQ(value, M);

    for (const char *bad : {"", ".", "-1", "1e5", "1.2.3", " 1", "1.000000001", "99999999999"}) {
        EXPECT_FALSE(parse_fixed(bad, value)) << bad;
    }
}
