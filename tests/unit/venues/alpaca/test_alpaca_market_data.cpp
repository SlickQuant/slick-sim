#include <gtest/gtest.h>
#include <venues/alpaca/alpaca_market_data.hpp>
#include <utils/timestamp.hpp>
#include <nlohmann/json.hpp>
#include <vector>

using namespace slick::sim;
using namespace slick::sim::alpaca;

namespace {

constexpr int64_t M = DOUBLE_MULTIPLIER;

/// A snapshot frame's levels: bids first, then asks, each as (price, qty) in whole units x 100.
std::vector<MDLevel> levels(std::initializer_list<std::pair<int64_t, int64_t>> bids,
                            std::initializer_list<std::pair<int64_t, int64_t>> asks) {
    std::vector<MDLevel> out;
    for (const auto &list : {bids, asks}) {
        for (const auto &[price, qty] : list) {
            MDLevel level{};
            level.price = price * M / 100;
            level.qty = qty * M / 100;
            out.push_back(level);
        }
    }
    return out;
}

const uint64_t T = utils::parse_utc_time_ns("2026-12-04T14:30:00.5Z");
const std::string TS = R"("t":"2026-12-04T14:30:00.500000000Z")";

}   // namespace

TEST(AlpacaBookMirrorTest, TracksTheTopOfBook) {
    BookMirror book;
    const auto snapshot = levels({{9900, 300}, {10000, 500}}, {{10100, 200}});
    book.reset(snapshot.data(), 2, 1);
    EXPECT_EQ(book.top(), (Quote{100 * M, 5 * M, 101 * M, 2 * M}));

    book.apply(Side::BUY, 100 * M, 0);   // the best bid goes
    EXPECT_EQ(book.top().bid_price, 99 * M);
    book.apply(Side::SELL, 1005 * M / 10, M);
    EXPECT_EQ(book.top().ask_price, 1005 * M / 10);
    EXPECT_EQ(book.asks().size(), 2u);
}

TEST(AlpacaBookMirrorTest, DiffReportsChangedAddedAndRemovedLevels) {
    BookMirror book;
    const auto before = levels({{10000, 500}, {9900, 300}}, {{10100, 200}});
    book.reset(before.data(), 2, 1);

    const auto after = levels({{10000, 500}, {9900, 400}}, {{10150, 100}});
    std::vector<LevelChange> changes;
    book.diff_and_reset(after.data(), 2, 1, changes);
    ASSERT_EQ(changes.size(), 3u);
    EXPECT_EQ(changes[0].side, Side::BUY);
    EXPECT_EQ(changes[0].price, 99 * M);
    EXPECT_EQ(changes[0].qty, 4 * M);
    EXPECT_EQ(changes[1].side, Side::SELL);
    EXPECT_EQ(changes[1].price, 1015 * M / 10);
    EXPECT_EQ(changes[1].qty, M);
    EXPECT_EQ(changes[2].price, 101 * M);
    EXPECT_EQ(changes[2].qty, 0);   // removed
    EXPECT_EQ(book.top().ask_price, 1015 * M / 10);
}

TEST(AlpacaMessagesTest, QuotesDifferByAssetClass) {
    const Quote quote{100 * M, 5 * M, 1005 * M / 10, M / 4};
    std::string out;
    write_quote(out, "AAPL", quote, T, false);
    EXPECT_EQ(out, R"({"T":"q","S":"AAPL","bp":100,"bs":5,"ap":100.5,"as":0.25,"bx":"V","ax":"V","c":["R"],"z":"C",)" + TS + "}");

    out.clear();
    write_quote(out, "BTC/USD", quote, T, true);
    EXPECT_EQ(out, R"({"T":"q","S":"BTC/USD","bp":100,"bs":5,"ap":100.5,"as":0.25,)" + TS + "}");
    EXPECT_FALSE(nlohmann::json::parse(out).is_discarded());
}

TEST(AlpacaMessagesTest, TradesCarryTheTakerSideOnCrypto) {
    std::string out;
    write_trade(out, "BTC/USD", 7, 1005 * M / 10, M / 4, Side::SELL, T, true);
    EXPECT_EQ(out, R"({"T":"t","S":"BTC/USD","i":7,"p":100.5,"s":0.25,"tks":"S",)" + TS + "}");

    out.clear();
    write_trade(out, "AAPL", 8, 100 * M, 3 * M, Side::BUY, T, false);
    EXPECT_EQ(out, R"({"T":"t","S":"AAPL","i":8,"p":100,"s":3,"x":"V","c":["@"],"z":"C",)" + TS + "}");
}

TEST(AlpacaMessagesTest, OrderbooksSendAbsoluteSizes) {
    const std::vector<LevelChange> changes = {
        {Side::BUY, 99 * M, 4 * M},
        {Side::SELL, 1015 * M / 10, M},
        {Side::SELL, 101 * M, 0},
    };
    std::string out;
    write_orderbook(out, "BTC/USD", changes, T, false);
    EXPECT_EQ(out, R"({"T":"o","S":"BTC/USD",)" + TS +
                       R"(,"b":[{"p":99,"s":4}],"a":[{"p":101.5,"s":1},{"p":101,"s":0}]})");

    BookMirror book;
    const auto snapshot = levels({{9900, 300}, {10000, 500}}, {{10200, 100}, {10100, 200}});
    book.reset(snapshot.data(), 2, 2);
    out.clear();
    write_orderbook(out, "BTC/USD", book, T);
    EXPECT_EQ(out, R"({"T":"o","S":"BTC/USD",)" + TS +
                       R"(,"b":[{"p":100,"s":5},{"p":99,"s":3}],"a":[{"p":101,"s":2},{"p":102,"s":1}],"r":true})");
    EXPECT_FALSE(nlohmann::json::parse(out).is_discarded());
}
