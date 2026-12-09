// The Alpaca venue driven by the unmodified alpaca-cpp SDK: REST through trading_client and the
// account stream through the SDK's own stream_base. Each test trades its own asset, and users
// are split so no test sees another's orders or positions (see AlpacaEnvironment).

#include "alpaca_environment.hpp"

#include <alpaca/error.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using namespace slick::sim::integration::alpaca_e2e;
namespace ap = ::alpaca;

namespace {

/// Starts `user`'s trade-update stream and waits until it is listening. A test waits for its last
/// update before the stream goes: the SDK's shutdown() returns while a late frame may still be in
/// handle_payload, which then writes to a destroyed stream (a crash, or a service thread stuck for
/// every later stream).
std::unique_ptr<TradeUpdates> listen(const std::string& user) {
    auto stream = std::make_unique<TradeUpdates>(env().trade_stream_url(), creds(user));
    EXPECT_TRUE(stream->start()) << user << "'s trade stream never started listening";
    return stream;
}

/// The first update for `order_id` with `event`.
std::optional<ap::trade_update> wait_event(TradeUpdates& stream, const std::string& order_id,
                                           ap::trade_update_event event) {
    return stream.updates.wait_for(
        [&](const ap::trade_update& update) { return update.order.id == order_id && update.event == event; });
}

/// The HTTP status `call` failed with, 0 when it succeeded.
template <typename Call>
uint32_t status_of(Call&& call) {
    try {
        call();
    } catch (const ap::api_error& error) {
        return error.http_status;
    }
    return 0;
}

ap::order_request limit(const std::string& symbol, double qty, ap::order_side side, double price,
                        const std::string& client_order_id = {}) {
    auto request = ap::order_request::limit(symbol, qty, side, price, ap::time_in_force::gtc);
    if (!client_order_id.empty()) {
        request.client_order_id = client_order_id;
    }
    return request;
}

}  // namespace

TEST(AlpacaTrading, AccountAssetsClockAndCalendar) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto client = env().client("alice");

    const auto account = client->get_account();
    EXPECT_EQ(account.status, ap::account_status::active);
    EXPECT_EQ(account.currency, "USD");
    EXPECT_GT(account.cash, 0.);

    const auto assets = client->list_assets();
    const auto listed = [&](const std::string& symbol) {
        return std::ranges::any_of(assets, [&](const ap::asset& asset) { return asset.symbol == symbol; });
    };
    EXPECT_TRUE(listed("AAPL"));
    EXPECT_TRUE(listed("BTC/USD"));
    ap::asset_query crypto_only;
    crypto_only.asset_class = ap::asset_class::crypto;
    for (const auto& asset : client->list_assets(crypto_only)) {
        EXPECT_EQ(asset.asset_class, ap::asset_class::crypto) << asset.symbol;
    }

    // The path is not encoded, so "BTC/USD" arrives as two segments; the alias works too.
    const auto btc = client->get_asset("BTC/USD");
    EXPECT_EQ(btc.symbol, "BTC/USD");
    EXPECT_EQ(btc.asset_class, ap::asset_class::crypto);
    EXPECT_EQ(client->get_asset("BTCUSD").id, btc.id);
    EXPECT_EQ(status_of([&] { client->get_asset("NOPE"); }), 404u);

    const auto clock = client->get_clock();
    EXPECT_TRUE(clock.is_open);
    EXPECT_GT(clock.timestamp, 0u);
    EXPECT_GT(clock.next_close, clock.timestamp);

    ap::calendar_query week;
    week.start = "2026-11-30";
    week.end = "2026-12-06";
    const auto days = client->get_calendar(week);
    ASSERT_EQ(days.size(), 5u);   // Monday to Friday
    EXPECT_EQ(days.front().date, "2026-11-30");
    EXPECT_EQ(days.front().open, "09:30");
    EXPECT_EQ(days.back().close, "16:00");
}

TEST(AlpacaTrading, LimitOrderRestsListsAndCancels) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto client = env().client("alice");
    const auto stream = listen("alice");

    const auto placed = client->submit_order(limit("ORDR", 10, ap::order_side::buy, 100, "ordr-1"));
    ASSERT_FALSE(placed.id.empty());
    EXPECT_EQ(placed.client_order_id, "ordr-1");
    EXPECT_EQ(placed.status, ap::order_status::new_);
    EXPECT_EQ(placed.qty, 10.);
    EXPECT_EQ(placed.limit_price, 100.);
    EXPECT_GT(placed.created_at, 0u);
    EXPECT_TRUE(wait_event(*stream, placed.id, ap::trade_update_event::new_order));

    ap::order_query open;
    open.status = ap::order_status_filter::open;
    open.symbols = {"ORDR"};
    const auto listed = client->list_orders(open);
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed.front().id, placed.id);
    EXPECT_EQ(client->get_order(placed.id).client_order_id, "ordr-1");
    EXPECT_EQ(client->get_order_by_client_order_id("ordr-1").id, placed.id);
    // Client order ids are unique per account.
    EXPECT_EQ(status_of([&] { client->submit_order(limit("ORDR", 1, ap::order_side::buy, 99, "ordr-1")); }), 422u);

    client->cancel_order(placed.id);
    EXPECT_TRUE(wait_event(*stream, placed.id, ap::trade_update_event::canceled));
    EXPECT_EQ(client->get_order(placed.id).status, ap::order_status::canceled);
    EXPECT_TRUE(client->list_orders(open).empty());
    EXPECT_EQ(status_of([&] { client->cancel_order(placed.id); }), 422u);
    EXPECT_EQ(status_of([&] { client->cancel_order("00000000-0000-0000-0000-000000000000"); }), 404u);
    // Another account cannot see the order.
    EXPECT_EQ(status_of([&] { env().client("bob")->get_order(placed.id); }), 404u);
}

TEST(AlpacaTrading, CrossFillsBothSidesAndMovesPositions) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto alice = env().client("alice");
    const auto bob = env().client("bob");
    const auto alice_stream = listen("alice");
    const auto bob_stream = listen("bob");
    const double alice_cash = alice->get_account().cash;
    const double bob_cash = bob->get_account().cash;

    const auto ask = alice->submit_order(limit("XING", 5, ap::order_side::sell, 50));
    const auto lift = bob->submit_order(ap::order_request::market("XING", 5, ap::order_side::buy));

    const auto sold = wait_event(*alice_stream, ask.id, ap::trade_update_event::fill);
    const auto bought = wait_event(*bob_stream, lift.id, ap::trade_update_event::fill);
    ASSERT_TRUE(sold && bought);
    EXPECT_EQ(sold->price, 50.);
    EXPECT_EQ(sold->qty, 5.);
    EXPECT_EQ(sold->position_qty, -5.);
    EXPECT_EQ(sold->order.status, ap::order_status::filled);
    EXPECT_EQ(bought->position_qty, 5.);
    EXPECT_EQ(bought->order.filled_qty, 5.);
    EXPECT_EQ(bought->order.filled_avg_price, 50.);

    const auto long_position = bob->get_position("XING");
    EXPECT_EQ(long_position.side, ap::position_side::long_);
    EXPECT_EQ(long_position.qty, 5.);
    EXPECT_EQ(long_position.avg_entry_price, 50.);
    EXPECT_EQ(alice->get_position("XING").side, ap::position_side::short_);
    EXPECT_DOUBLE_EQ(alice->get_account().cash - alice_cash, 250.);
    EXPECT_DOUBLE_EQ(bob->get_account().cash - bob_cash, -250.);
    const auto positions = bob->list_positions();
    EXPECT_TRUE(std::ranges::any_of(positions, [](const ap::position& p) { return p.symbol == "XING"; }));
}

TEST(AlpacaTrading, ReplaceKeepsTheOrderId) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto client = env().client("bob");
    const auto stream = listen("bob");

    const auto placed = client->submit_order(limit("REPL", 10, ap::order_side::buy, 20));
    ap::replace_order_request change;
    change.qty = 12;
    change.limit_price = 21;
    const auto replaced = client->replace_order(placed.id, change);
    // The engine amends in place; real Alpaca would answer with a new order.
    EXPECT_EQ(replaced.id, placed.id);
    EXPECT_EQ(replaced.qty, 12.);
    EXPECT_EQ(replaced.limit_price, 21.);
    const auto event = wait_event(*stream, placed.id, ap::trade_update_event::replaced);
    ASSERT_TRUE(event);
    EXPECT_EQ(event->order.limit_price, 21.);
    EXPECT_EQ(client->get_order(placed.id).qty, 12.);

    // Fractional equity orders are DAY only, and replace used to skip that check.
    ap::replace_order_request fractional;
    fractional.qty = 12.5;
    try {
        client->replace_order(placed.id, fractional);
        ADD_FAILURE() << "a GTC equity order took a fractional qty";
    } catch (const ap::api_error& error) {
        EXPECT_EQ(error.http_status, 422u);
        EXPECT_EQ(error.message, "fractional orders must be DAY orders");
    }
    EXPECT_EQ(client->get_order(placed.id).qty, 12.);

    client->cancel_order(placed.id);
    EXPECT_EQ(status_of([&] { client->replace_order(placed.id, change); }), 422u);
    EXPECT_TRUE(wait_event(*stream, placed.id, ap::trade_update_event::canceled));
}

TEST(AlpacaTrading, RejectsAreClientErrors) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto client = env().client("carol");

    auto stop = ap::order_request::market("REJT", 1, ap::order_side::buy);
    stop.type = ap::order_type::stop;
    stop.stop_price = 10;
    EXPECT_EQ(status_of([&] { client->submit_order(stop); }), 422u);
    EXPECT_EQ(status_of([&] { client->submit_order(limit("NOPE", 1, ap::order_side::buy, 10)); }), 422u);
    EXPECT_EQ(status_of([&] { client->submit_order(limit("REJT", 1, ap::order_side::buy, 10, std::string(37, 'x'))); }),
              422u);
    EXPECT_EQ(status_of([&] { client->submit_order(limit("REJT", 1, ap::order_side::buy, 10.001)); }), 422u);
    // Crypto takes gtc or ioc only.
    EXPECT_EQ(status_of([&] {
                  client->submit_order(ap::order_request::limit("BTC/USD", 1, ap::order_side::buy, 10, ap::time_in_force::day));
              }),
              422u);

    ap::order_query all;
    all.status = ap::order_status_filter::all;
    all.symbols = {"REJT"};
    EXPECT_TRUE(client->list_orders(all).empty());

    ap::trading_client wrong_secret(ap::credentials{"carol", "not-carols"}, env().rest_url(), 0);
    wrong_secret.set_retry_policy({1, 0, 0});
    EXPECT_EQ(status_of([&] { wrong_secret.get_account(); }), 401u);

    TradeUpdates stream(env().trade_stream_url(), ap::credentials{"carol", "not-carols"});
    EXPECT_FALSE(stream.connect(3s));
    EXPECT_TRUE(stream.errors.wait_for([](const ap::stream_error& error) { return error.code == 401; }));
}

// Self-match prevention refuses a new order after the engine acked it, and the reject carries no
// order id. The order stayed pending_new in every open listing.
TEST(AlpacaTrading, WashTradeRejectClosesTheOrder) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto client = env().client("carol");
    const auto stream = listen("carol");

    const auto resting = client->submit_order(limit("SELF", 5, ap::order_side::sell, 40));
    EXPECT_EQ(status_of([&] { client->submit_order(limit("SELF", 5, ap::order_side::buy, 40, "self-1")); }), 403u);

    const auto rejected = client->get_order_by_client_order_id("self-1");
    EXPECT_EQ(rejected.status, ap::order_status::rejected);
    // The pending report had no time_in_force, so the order was stored as DAY.
    EXPECT_EQ(rejected.time_in_force, ap::time_in_force::gtc);
    const auto update = wait_event(*stream, rejected.id, ap::trade_update_event::rejected);
    ASSERT_TRUE(update);
    EXPECT_EQ(update->order.time_in_force, ap::time_in_force::gtc);
    ap::order_query open;
    open.status = ap::order_status_filter::open;
    open.symbols = {"SELF"};
    const auto listed = client->list_orders(open);
    ASSERT_EQ(listed.size(), 1u);
    EXPECT_EQ(listed.front().id, resting.id);
    client->cancel_order(resting.id);
    EXPECT_TRUE(wait_event(*stream, resting.id, ap::trade_update_event::canceled));
}

// The engine checked client order ids per symbol, so a second account's order reusing one got 422.
TEST(AlpacaTrading, ClientOrderIdsArePerAccount) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto alice = env().client("alice");
    const auto bob = env().client("bob");

    const auto first = alice->submit_order(limit("SHRD", 1, ap::order_side::buy, 10, "shared"));
    const auto second = bob->submit_order(limit("SHRD", 1, ap::order_side::buy, 9, "shared"));
    EXPECT_EQ(second.client_order_id, "shared");
    EXPECT_EQ(alice->get_order_by_client_order_id("shared").id, first.id);
    EXPECT_EQ(bob->get_order_by_client_order_id("shared").id, second.id);
    EXPECT_EQ(status_of([&] { bob->submit_order(limit("SHRD", 1, ap::order_side::buy, 8, "shared")); }), 422u);

    // Without one, the gateway makes one up and indexes it.
    const auto unnamed = bob->submit_order(limit("SHRD", 1, ap::order_side::buy, 8));
    ASSERT_FALSE(unnamed.client_order_id.empty());
    EXPECT_EQ(bob->get_order_by_client_order_id(unnamed.client_order_id).id, unnamed.id);
    EXPECT_EQ(bob->get_order(unnamed.id).client_order_id, unnamed.client_order_id);

    alice->cancel_order(first.id);
    bob->cancel_all_orders();
}

TEST(AlpacaTrading, CancelAllAnswersPerOrder) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto client = env().client("dave");
    const auto first = client->submit_order(limit("CNCL", 1, ap::order_side::buy, 10));
    const auto second = client->submit_order(limit("CNCL", 1, ap::order_side::sell, 12));

    const auto results = client->cancel_all_orders();
    ASSERT_EQ(results.size(), 2u);
    for (const auto& result : results) {
        EXPECT_TRUE(result.id == first.id || result.id == second.id) << result.id;
        EXPECT_EQ(result.status, 200u);
    }
    EXPECT_EQ(client->get_order(first.id).status, ap::order_status::canceled);
    EXPECT_EQ(client->get_order(second.id).status, ap::order_status::canceled);
    EXPECT_TRUE(client->cancel_all_orders().empty());
}

TEST(AlpacaTrading, ClosePositionByPercentageThenAll) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto maker = env().client("carol");
    const auto client = env().client("erin");
    const auto stream = listen("erin");

    maker->submit_order(limit("CLOS", 10, ap::order_side::sell, 30));
    maker->submit_order(limit("CLOS", 10, ap::order_side::buy, 29));
    const auto entry = client->submit_order(ap::order_request::market("CLOS", 10, ap::order_side::buy));
    ASSERT_TRUE(wait_event(*stream, entry.id, ap::trade_update_event::fill));
    EXPECT_EQ(client->get_position("CLOS").qty, 10.);

    ap::close_position_request half;
    half.percentage = 50;
    const auto closing = client->close_position("CLOS", half);
    EXPECT_EQ(closing.side, ap::order_side::sell);
    EXPECT_EQ(closing.qty, 5.);
    ASSERT_TRUE(wait_event(*stream, closing.id, ap::trade_update_event::fill));
    EXPECT_EQ(client->get_position("CLOS").qty, 5.);

    ap::close_position_request too_much;
    too_much.qty = 6;
    EXPECT_EQ(status_of([&] { client->close_position("CLOS", too_much); }), 403u);

    const auto results = client->close_all_positions();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results.front().symbol, "CLOS");
    EXPECT_EQ(results.front().status, 200u);
    ASSERT_TRUE(stream->updates.wait_for([](const ap::trade_update& update) {
        return update.event == ap::trade_update_event::fill && update.position_qty == 0.;
    }));
    EXPECT_EQ(status_of([&] { client->get_position("CLOS"); }), 404u);
}
