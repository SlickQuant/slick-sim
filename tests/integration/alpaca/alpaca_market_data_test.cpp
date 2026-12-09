// The Alpaca market-data streams driven by the SDK: stock_data_stream as shipped (it takes a URL)
// and crypto_data_stream's protocol through CryptoData (the SDK's hard-codes Alpaca's host).

#include "alpaca_environment.hpp"

#include <alpaca/streaming/stock_data_stream.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using namespace slick::sim::integration::alpaca_e2e;
namespace ap = ::alpaca;

namespace {

bool has(const std::vector<std::string>& symbols, const std::string& symbol) {
    return std::ranges::find(symbols, symbol) != symbols.end();
}

/// A level in `levels` at `price` with `size`.
bool has_level(const std::vector<ap::orderbook_level>& levels, double price, double size) {
    return std::ranges::any_of(levels, [&](const ap::orderbook_level& l) { return l.price == price && l.size == size; });
}

/// A stock stream that sends `frame` in place of its auth, to say what the SDK never would.
class RawAuth : public ap::detail::data_stream_base {
public:
    RawAuth(const std::string& url, std::string frame)
        : data_stream_base(url, slick::sim::integration::alpaca_e2e::creds("alice")), frame_(std::move(frame)) {
        set_reconnect_policy({.enabled = false});
        on_error([this](const ap::stream_error& error) { errors.push(error); });
    }
    ~RawAuth() override { shutdown(); }

    Inbox<ap::stream_error> errors;

protected:
    std::string auth_frame() const override { return frame_; }
    void dispatch(std::string_view, const nlohmann::json&) override {}

private:
    std::string frame_;
};

}  // namespace

TEST(AlpacaMarketData, StockQuotesAndTrades) {
    REQUIRE_ALPACA_ENVIRONMENT();
    ap::stock_data_stream stream(creds("alice"), env().data_url("/v2/iex"));
    stream.set_reconnect_policy({.enabled = false});
    Inbox<std::pair<std::string, ap::quote>> quotes;
    Inbox<std::pair<std::string, ap::trade>> trades;
    Inbox<ap::subscriptions> echoes;
    stream.on_quote([&](const std::string& symbol, const ap::quote& q) { quotes.push({symbol, q}); });
    stream.on_trade([&](const std::string& symbol, const ap::trade& t) { trades.push({symbol, t}); });
    stream.on_subscription([&](const ap::subscriptions& s) { echoes.push(s); });
    ASSERT_TRUE(stream.connect(5s));

    stream.subscribe_quotes({"QUOT"});
    stream.subscribe_trades({"QUOT"});
    // The echo follows the engine request, so every order below reaches the book after it.
    ASSERT_TRUE(echoes.wait_for([](const ap::subscriptions& s) { return has(s.quotes, "QUOT") && has(s.trades, "QUOT"); }));

    const auto alice = env().client("alice");
    const auto bob = env().client("bob");
    alice->submit_order(ap::order_request::limit("QUOT", 10, ap::order_side::buy, 10, ap::time_in_force::gtc));
    bob->submit_order(ap::order_request::limit("QUOT", 10, ap::order_side::sell, 11, ap::time_in_force::gtc));
    const auto top = quotes.wait_for([](const auto& entry) {
        const auto& q = entry.second;
        return entry.first == "QUOT" && q.bid_price == 10. && q.bid_size == 10. && q.ask_price == 11. &&
               q.ask_size == 10.;
    });
    ASSERT_TRUE(top) << "no quote with both sides";
    EXPECT_GT(top->second.timestamp, 0u);

    env().client("carol")->submit_order(ap::order_request::market("QUOT", 4, ap::order_side::buy));
    const auto print = trades.wait_for([](const auto& entry) { return entry.first == "QUOT"; });
    ASSERT_TRUE(print);
    EXPECT_EQ(print->second.price, 11.);
    EXPECT_EQ(print->second.size, 4.);
    EXPECT_TRUE(quotes.wait_for([](const auto& entry) { return entry.second.ask_size == 6.; }))
        << "the lifted ask did not shrink";
}

TEST(AlpacaMarketData, CryptoOrderbookResetThenDiffs) {
    REQUIRE_ALPACA_ENVIRONMENT();
    CryptoData stream(env().data_url("/v1beta3/crypto/us"), creds("alice"));
    ASSERT_TRUE(stream.connect(5s));
    stream.subscribe_orderbooks({"SOL/USD"});
    // The first frame is the whole book, flagged as a reset; here it is still empty.
    ASSERT_TRUE(stream.books.wait_for([](const auto& entry) { return entry.first == "SOL/USD" && entry.second.reset; }));

    const auto client = env().client("alice");
    const auto bid = client->submit_order(
        ap::order_request::limit("SOL/USD", 1.5, ap::order_side::buy, 20.25, ap::time_in_force::gtc));
    const auto added = stream.books.wait_for([](const auto& entry) {
        return !entry.second.reset && has_level(entry.second.bids, 20.25, 1.5);
    });
    ASSERT_TRUE(added) << "no diff adding the bid";
    EXPECT_TRUE(added->second.asks.empty());

    client->cancel_order(bid.id);
    // A removed level arrives at size 0.
    EXPECT_TRUE(stream.books.wait_for([](const auto& entry) { return has_level(entry.second.bids, 20.25, 0.); }));
}

TEST(AlpacaMarketData, StreamsRefuseABadKey) {
    REQUIRE_ALPACA_ENVIRONMENT();
    ap::stock_data_stream stream(ap::credentials{"alice", "not-alices"}, env().data_url("/v2/iex"));
    stream.set_reconnect_policy({.enabled = false});
    Inbox<ap::stream_error> errors;
    stream.on_error([&](const ap::stream_error& error) { errors.push(error); });
    EXPECT_FALSE(stream.connect(3s));
    const auto error = errors.wait_for([](const ap::stream_error&) { return true; });
    ASSERT_TRUE(error);
    EXPECT_EQ(error->code, 402);
}

// A field of the wrong type threw inside the socket callback, which ended the simulator.
TEST(AlpacaMarketData, MalformedFramesGetAnError) {
    REQUIRE_ALPACA_ENVIRONMENT();
    for (const char* frame : {R"({"action":123})", R"({"action":"auth","key":1,"secret":[]})"}) {
        RawAuth stream(env().data_url("/v2/iex"), frame);
        EXPECT_FALSE(stream.connect(1s)) << frame;
        const auto error = stream.errors.wait_for([](const ap::stream_error&) { return true; });
        ASSERT_TRUE(error) << frame;
        EXPECT_EQ(error->code, 400) << frame;
    }
    EXPECT_TRUE(env().sim().running());
    EXPECT_TRUE(env().client("alice")->get_clock().is_open);
}
