#include <gtest/gtest.h>
#include <venues/alpaca/alpaca_orders.hpp>
#include <utils/timestamp.hpp>
#include <cstring>
#include <set>
#include <utility>

using namespace slick::sim;
using namespace slick::sim::alpaca;

namespace {

constexpr int64_t M = DOUBLE_MULTIPLIER;

class AlpacaOrdersTest : public ::testing::Test {
protected:
    std::shared_ptr<const VenueConfig> config_ = VenueConfig::from_json(json::parse(R"({
        "assets": [
            {"symbol": "AAPL"},
            {"symbol": "LOCK", "fractionable": false},
            {"symbol": "HALT", "tradable": false},
            {"symbol": "BTC/USD", "min_order_size": "0.0001", "min_trade_increment": "0.0001", "price_increment": "0.5"}
        ]
    })"));

    std::optional<Error> parse(const char *text, NewOrder &out) const {
        return parse_new_order(json::parse(text), *config_, out);
    }

    /// A resting limit order: 10 AAPL at 100, 4 filled.
    static Order working_order() {
        Order order;
        order.order_id = "oid-1";
        order.client_order_id = "cid-1";
        order.symbol = "AAPL";
        order.side = Side::SELL;
        order.type = OrderType::LIMIT;
        order.time_in_force = TimeInForce::DAY;
        order.quantity = 10 * M;
        order.cum_quantity = 4 * M;
        order.leaves_quantity = 6 * M;
        order.price = 100 * M;
        order.avg_fill_price = 100 * M;
        order.status = OrderStatus::PARTIALLY_FILLED;
        return order;
    }
};

}   // namespace

TEST_F(AlpacaOrdersTest, ParsesLimitAndMarketOrders) {
    NewOrder order;
    ASSERT_FALSE(parse(R"({"symbol":"AAPL","side":"buy","type":"limit","time_in_force":"gtc","qty":"10",
                           "limit_price":"150.25","client_order_id":"c1"})", order));
    EXPECT_EQ(order.asset, config_->find("AAPL"));
    EXPECT_EQ(order.side, Side::BUY);
    EXPECT_EQ(order.type, OrderType::LIMIT);
    EXPECT_EQ(order.tif, TimeInForce::GOOD_TILL_CANCEL);
    EXPECT_EQ(order.qty, 10 * M);
    EXPECT_EQ(order.limit_price, 15025 * M / 100);
    EXPECT_EQ(order.client_order_id, "c1");

    ASSERT_FALSE(parse(R"({"symbol":"BTCUSD","side":"sell","type":"market","time_in_force":"ioc","qty":0.5})", order));
    EXPECT_EQ(order.asset, config_->find("BTC/USD"));
    EXPECT_EQ(order.type, OrderType::MARKET);
    EXPECT_EQ(order.limit_price, NULL_PRICE);
    EXPECT_EQ(order.qty, M / 2);
    EXPECT_TRUE(order.client_order_id.empty());

    // Below $1 an equity may quote in 0.0001, and a fractional DAY order is fine.
    EXPECT_FALSE(parse(R"({"symbol":"AAPL","side":"buy","type":"limit","time_in_force":"day","qty":"0.5",
                           "limit_price":"0.5001"})", order));
}

TEST_F(AlpacaOrdersTest, RejectsWhatTheEngineCannotDo) {
    const std::pair<const char *, const char *> cases[] = {
        {R"({"side":"buy","type":"market","time_in_force":"day","qty":"1"})", "symbol is required"},
        {R"({"symbol":"MSFT","side":"buy","type":"market","time_in_force":"day","qty":"1"})", "asset \"MSFT\" not found"},
        {R"({"symbol":"HALT","side":"buy","type":"market","time_in_force":"day","qty":"1"})", "asset HALT is not tradable"},
        {R"({"symbol":"AAPL","side":"short","type":"market","time_in_force":"day","qty":"1"})", "invalid side short"},
        {R"({"symbol":"AAPL","side":"buy","type":"stop","time_in_force":"day","qty":"1"})",
         "order type stop is not supported by the simulator"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","order_class":"bracket","time_in_force":"day","qty":"1"})",
         "order_class bracket is not supported by the simulator"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"opg","qty":"1"})",
         "time_in_force opg is not supported by the simulator"},
        {R"({"symbol":"BTC/USD","side":"buy","type":"market","time_in_force":"day","qty":"1"})", "invalid crypto time_in_force"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","notional":"100"})",
         "notional orders are not supported by the simulator"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day"})", "qty is required"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"0"})", "qty must be > 0"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"-1"})", "qty must be > 0"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":-1})", "qty must be > 0"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"abc"})", "invalid qty"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":true})", "invalid qty"},
        // Finer than the engine's 1e-8 grid, and past what its fixed point holds.
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"0.000000001"})", "invalid qty"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"1e11"})", "invalid qty"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":1e-9})", "invalid qty"},
        {R"({"symbol":"AAPL","side":"buy","type":"limit","time_in_force":"day","qty":"1","limit_price":"1.000000001"})",
         "invalid limit_price"},
        {R"({"symbol":"AAPL","side":"buy","type":"twap","time_in_force":"day","qty":"1"})", "invalid type twap"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"gtd","qty":"1"})", "invalid time_in_force gtd"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","qty":"1"})", "time_in_force is required"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"gtc","qty":"0.5"})",
         "fractional orders must be DAY orders"},
        {R"({"symbol":"AAPL","side":"buy","type":"limit","time_in_force":"day","qty":"1"})",
         "limit_price is required for limit orders"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"1","limit_price":"1"})",
         "limit_price is not allowed for market orders"},
        {R"({"symbol":"AAPL","side":"buy","type":"market","time_in_force":"day","qty":"1",
             "client_order_id":"0123456789012345678901234567890123456"})",
         "client_order_id must be no more than 36 characters"},
        {R"({"symbol":"LOCK","side":"buy","type":"market","time_in_force":"day","qty":"0.5"})", "asset LOCK is not fractionable"},
        {R"({"symbol":"BTC/USD","side":"buy","type":"market","time_in_force":"gtc","qty":"0.00005"})", "qty must be >= 0.0001"},
        {R"({"symbol":"BTC/USD","side":"buy","type":"market","time_in_force":"gtc","qty":"0.00015"})",
         "qty must be a multiple of 0.0001"},
        {R"({"symbol":"BTC/USD","side":"buy","type":"limit","time_in_force":"gtc","qty":"1","limit_price":"100.25"})",
         "limit_price must be a multiple of 0.5"},
        {R"({"symbol":"AAPL","side":"buy","type":"limit","time_in_force":"day","qty":"1","limit_price":"1.001"})",
         "invalid limit_price 1.001. sub-penny increment does not fulfill minimum pricing criteria"},
    };
    for (const auto &[body, message] : cases) {
        NewOrder order;
        const auto error = parse(body, order);
        ASSERT_TRUE(error) << body;
        EXPECT_EQ(error->http, 422) << body;
        EXPECT_EQ(error->message, message) << body;
    }
}

// The SDK's std::stod read the number at the front of a string, so "2shares" made an order for 2.
TEST_F(AlpacaOrdersTest, NumbersMustBeWholePlainDecimals) {
    for (const char *qty : {"2shares", " 2", "2 ", "+2", "0x10", "1e2", "inf", "nan", "2..5", "-abc", ""}) {
        NewOrder order;
        const json body = {{"symbol", "AAPL"}, {"side", "buy"}, {"type", "market"}, {"time_in_force", "day"}, {"qty", qty}};
        const auto error = parse_new_order(body, *config_, order);
        ASSERT_TRUE(error) << qty;
        EXPECT_EQ(error->http, 422) << qty;
        EXPECT_EQ(error->message, "invalid qty") << qty;
    }
    NewOrder order;
    const auto error = parse(R"({"symbol":"AAPL","side":"buy","type":"limit","time_in_force":"day","qty":"1",
                                 "limit_price":"100.01oops"})", order);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->message, "invalid limit_price");

    const Order working = working_order();
    const Asset &aapl = *config_->find("AAPL");
    qty_t qty = 0;
    price_t price = 0;
    const std::pair<const char *, const char *> replaces[] = {
        {R"({"qty":"3units"})", "invalid qty"},
        {R"({"limit_price":"101x"})", "invalid limit_price"},
    };
    for (const auto &[body, message] : replaces) {
        const auto replace_error = parse_replace(json::parse(body), working, aapl, qty, price);
        ASSERT_TRUE(replace_error) << body;
        EXPECT_EQ(replace_error->http, 422) << body;
        EXPECT_EQ(replace_error->message, message) << body;
    }
}

// The venue reads every body shape the SDK writes for the orders it supports.
TEST_F(AlpacaOrdersTest, ReadsWhatTheSdkWrites) {
    NewOrder order;
    const auto limit = sdk::order_request::limit("BTC/USD", 0.0015, sdk::order_side::sell, 64000.5, sdk::time_in_force::gtc);
    ASSERT_FALSE(parse_new_order(limit.to_json(), *config_, order));
    EXPECT_EQ(order.asset, config_->find("BTC/USD"));
    EXPECT_EQ(order.side, Side::SELL);
    EXPECT_EQ(order.type, OrderType::LIMIT);
    EXPECT_EQ(order.tif, TimeInForce::GOOD_TILL_CANCEL);
    EXPECT_EQ(order.qty, 15 * M / 10'000);
    EXPECT_EQ(order.limit_price, 640005 * M / 10);

    auto market = sdk::order_request::market("AAPL", 3, sdk::order_side::buy);
    market.client_order_id = "mine";
    ASSERT_FALSE(parse_new_order(market.to_json(), *config_, order));
    EXPECT_EQ(order.type, OrderType::MARKET);
    EXPECT_EQ(order.tif, TimeInForce::DAY);
    EXPECT_EQ(order.qty, 3 * M);
    EXPECT_EQ(order.client_order_id, "mine");

    const auto stop = parse_new_order(sdk::order_request::stop("AAPL", 1, sdk::order_side::sell, 90).to_json(), *config_, order);
    ASSERT_TRUE(stop);
    EXPECT_EQ(stop->message, "order type stop is not supported by the simulator");

    sdk::replace_order_request amend;
    amend.limit_price = 101.25;
    qty_t qty = 0;
    price_t price = 0;
    ASSERT_FALSE(parse_replace(amend.to_json(), working_order(), *config_->find("AAPL"), qty, price));
    EXPECT_EQ(price, 10125 * M / 100);
}

TEST_F(AlpacaOrdersTest, ReplaceKeepsWhatTheBodyLeavesOut) {
    const Order order = working_order();
    const Asset &aapl = *config_->find("AAPL");
    qty_t qty = 0;
    price_t price = 0;

    ASSERT_FALSE(parse_replace(json::parse(R"({"limit_price":"101.5"})"), order, aapl, qty, price));
    EXPECT_EQ(qty, 10 * M);
    EXPECT_EQ(price, 1015 * M / 10);

    ASSERT_FALSE(parse_replace(json::parse(R"({"qty":"6","time_in_force":"day"})"), order, aapl, qty, price));
    EXPECT_EQ(qty, 6 * M);
    EXPECT_EQ(price, 100 * M);

    const std::pair<const char *, const char *> cases[] = {
        {R"({"qty":"4"})", "qty must be greater than the filled qty"},
        {R"({"stop_price":"99"})", "stop and trailing orders are not supported by the simulator"},
        {R"({"client_order_id":"other"})", "the simulator keeps an order's client_order_id on replace"},
        {R"({"time_in_force":"gtc"})", "the simulator keeps an order's time_in_force on replace"},
        {R"({"limit_price":"100.001"})", "invalid limit_price 100.001. sub-penny increment does not fulfill minimum pricing criteria"},
    };
    for (const auto &[body, message] : cases) {
        const auto error = parse_replace(json::parse(body), order, aapl, qty, price);
        ASSERT_TRUE(error) << body;
        EXPECT_EQ(error->message, message) << body;
    }

    Order market = order;
    market.type = OrderType::MARKET;
    const auto error = parse_replace(json::parse(R"({"limit_price":"101"})"), market, aapl, qty, price);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->message, "limit_price can only be replaced on a limit order");
}

// Replace skipped submit's rule that fractional equity orders are DAY: a GTC order took qty 0.5.
TEST_F(AlpacaOrdersTest, ReplaceKeepsFractionalEquityOrdersDay) {
    Order order = working_order();
    const Asset &aapl = *config_->find("AAPL");
    qty_t qty = 0;
    price_t price = 0;
    ASSERT_FALSE(parse_replace(json::parse(R"({"qty":"10.5"})"), order, aapl, qty, price));
    EXPECT_EQ(qty, 105 * M / 10);

    order.time_in_force = TimeInForce::GOOD_TILL_CANCEL;
    const auto error = parse_replace(json::parse(R"({"qty":"10.5"})"), order, aapl, qty, price);
    ASSERT_TRUE(error);
    EXPECT_EQ(error->http, 422);
    EXPECT_EQ(error->message, "fractional orders must be DAY orders");
    EXPECT_FALSE(parse_replace(json::parse(R"({"qty":"11"})"), order, aapl, qty, price));
}

TEST_F(AlpacaOrdersTest, OrderJsonUsesStringNumbersAndRfc3339) {
    Order order = working_order();
    order.avg_fill_price = 15025 * M / 100;
    order.created_time = utils::parse_utc_time_ns("2026-12-04T14:30:00.5Z");
    order.last_update_time = utils::parse_utc_time_ns("2026-12-04T14:31:00Z");

    const json open = to_alpaca_order(order, config_->find("AAPL"));
    EXPECT_EQ(open["id"], "oid-1");
    EXPECT_EQ(open["client_order_id"], "cid-1");
    EXPECT_EQ(open["symbol"], "AAPL");
    EXPECT_EQ(open["asset_id"], config_->find("AAPL")->id);
    EXPECT_EQ(open["asset_class"], "us_equity");
    EXPECT_EQ(open["qty"], "10");
    EXPECT_EQ(open["filled_qty"], "4");
    EXPECT_EQ(open["filled_avg_price"], "150.25");
    EXPECT_EQ(open["limit_price"], "100");
    EXPECT_EQ(open["created_at"], "2026-12-04T14:30:00.500000000Z");
    EXPECT_EQ(open["updated_at"], "2026-12-04T14:31:00.000000000Z");
    EXPECT_TRUE(open["filled_at"].is_null());
    EXPECT_TRUE(open["canceled_at"].is_null());
    EXPECT_EQ(open["status"], "partially_filled");
    EXPECT_EQ(open["type"], "limit");
    EXPECT_EQ(open["order_type"], "limit");
    EXPECT_EQ(open["side"], "sell");
    EXPECT_EQ(open["time_in_force"], "day");
    EXPECT_EQ(open["order_class"], "simple");

    order.type = OrderType::MARKET;
    order.price = NULL_PRICE;
    order.cum_quantity = 0;
    order.status = OrderStatus::CANCELED;
    const json canceled = to_alpaca_order(order, nullptr);
    EXPECT_TRUE(canceled["limit_price"].is_null());
    EXPECT_TRUE(canceled["filled_avg_price"].is_null());
    EXPECT_EQ(canceled["asset_id"], "");
    EXPECT_EQ(canceled["canceled_at"], "2026-12-04T14:31:00.000000000Z");
    EXPECT_EQ(canceled["status"], "canceled");
}

// Prices go out with every digit the engine holds, and read back as the same fixed point.
TEST_F(AlpacaOrdersTest, OrderJsonKeepsEveryDigitOfAPrice) {
    Order order = working_order();
    order.avg_fill_price = 15012345678;   // 150.12345678
    order.price = 15012345679;
    const json body = to_alpaca_order(order, config_->find("AAPL"));
    EXPECT_EQ(body["filled_avg_price"], "150.12345678");
    EXPECT_EQ(body["limit_price"], "150.12345679");
    const auto back = body.get<sdk::order>();
    EXPECT_EQ(to_price_t(back.filled_avg_price.value_or(0)), order.avg_fill_price);
    EXPECT_EQ(to_price_t(back.limit_price.value_or(0)), order.price);
}

TEST(AlpacaMappingTest, ReplacedStillReadsAsWorking) {
    EXPECT_EQ(to_alpaca_status(OrderStatus::REPLACED, 0), sdk::order_status::new_);
    EXPECT_EQ(to_alpaca_status(OrderStatus::REPLACED, M), sdk::order_status::partially_filled);
    EXPECT_EQ(to_alpaca_status(OrderStatus::PENDING_NEW, 0), sdk::order_status::pending_new);
    EXPECT_TRUE(is_open(OrderStatus::REPLACED));
    EXPECT_TRUE(is_open(OrderStatus::PENDING_CANCEL));
    for (const auto status : {OrderStatus::FILLED, OrderStatus::CANCELED, OrderStatus::REJECTED, OrderStatus::EXPIRED}) {
        EXPECT_FALSE(is_open(status));
    }
}

TEST(AlpacaMappingTest, TradeUpdateEvents) {
    const auto trade_update_event = [](const OrderResponse &response) {
        return to_string_view(to_trade_update_event(response));
    };
    OrderResponse response{};
    response.exec_type = ExecType::NEW;
    response.order_status = OrderStatus::NEW;
    EXPECT_EQ(trade_update_event(response), "");   // a new-order reject has no id

    std::memcpy(response.order_id, "o1", 3);
    EXPECT_EQ(trade_update_event(response), "new");
    response.order_status = OrderStatus::PENDING_NEW;
    EXPECT_EQ(trade_update_event(response), "pending_new");
    response.exec_type = ExecType::TRADE;
    response.order_status = OrderStatus::PARTIALLY_FILLED;
    EXPECT_EQ(trade_update_event(response), "partial_fill");
    response.order_status = OrderStatus::FILLED;
    EXPECT_EQ(trade_update_event(response), "fill");
    response.exec_type = ExecType::CANCELED;
    EXPECT_EQ(trade_update_event(response), "canceled");
    response.exec_type = ExecType::REPLACED;
    EXPECT_EQ(trade_update_event(response), "replaced");
    response.exec_type = ExecType::PENDING_CANCEL;
    EXPECT_EQ(trade_update_event(response), "pending_cancel");

    // A cancel reject and a replace reject differ only in the request kind the tag carries.
    response.response_type = MessageType::REJECT;
    response.request_tag = make_tag(7, RequestKind::CANCEL);
    EXPECT_EQ(trade_update_event(response), "order_cancel_rejected");
    response.request_tag = make_tag(7, RequestKind::REPLACE);
    EXPECT_EQ(trade_update_event(response), "order_replace_rejected");
    response.request_tag = make_tag(7, RequestKind::NEW);
    EXPECT_EQ(trade_update_event(response), "");
}

TEST(AlpacaMappingTest, TagCarriesRequestKind) {
    EXPECT_EQ(tag_kind(make_tag(12345, RequestKind::NEW)), RequestKind::NEW);
    EXPECT_EQ(tag_kind(make_tag(12345, RequestKind::REPLACE)), RequestKind::REPLACE);
    EXPECT_EQ(tag_kind(make_tag(12345, RequestKind::CANCEL)), RequestKind::CANCEL);
    EXPECT_NE(make_tag(1, RequestKind::CANCEL), make_tag(2, RequestKind::NEW));
}

TEST(AlpacaMappingTest, RejectsBecomeAlpacaErrors) {
    const auto smp = reject_error(OrdRejectReason::SMP);
    EXPECT_EQ(smp.http, 403);
    EXPECT_EQ(error_body(smp), R"({"code":40310000,"message":"potential wash trade detected. use complex orders"})");
    EXPECT_EQ(reject_error(OrdRejectReason::UNKNOWN_ORDER).http, 404);
    EXPECT_EQ(reject_error(OrdRejectReason::UNKNOWN_CONTRACT).http, 422);
    EXPECT_EQ(reject_error(OrdRejectReason::CLIENT_ORDER_ID_ALREADY_EXISTS).message, "client_order_id must be unique");
    EXPECT_EQ(unauthorized().http, 401);
    EXPECT_EQ(status_line(207), "207 Multi-Status");
    EXPECT_EQ(status_line(422), "422 Unprocessable Entity");
}

TEST(AlpacaMappingTest, UuidsAreVersion4AndDistinct) {
    UuidGenerator uuids;
    std::set<std::string> seen;
    for (int i = 0; i < 100; ++i) {
        const auto id = uuids.next();
        ASSERT_EQ(id.size(), 36u);
        EXPECT_EQ(id[14], '4');
        EXPECT_TRUE(seen.insert(id).second);
    }
}
