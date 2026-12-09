#include <gtest/gtest.h>
#include <venues/alpaca/alpaca_accounts.hpp>
#include <venues/alpaca/alpaca_exchange.hpp>
#include <venues/alpaca/alpaca_orders.hpp>
#include <common/market_data.hpp>
#include <common/symbol_manager.hpp>
#include <order_gateway/order_store.hpp>
#include <utils/fixed_string.hpp>
#include <utils/timestamp.hpp>
#include <nlohmann/json.hpp>
#include <format>
#include <stdexcept>
#include "../../test_helpers.hpp"

using namespace slick::sim;
using namespace slick::sim::test;
using namespace slick::sim::exch;
using namespace slick::sim::alpaca;

namespace {

constexpr int64_t M = DOUBLE_MULTIPLIER;

/// The event a report becomes, as the trade stream spells it.
std::string_view trade_update_event(const OrderResponse &report) {
    return to_string_view(to_trade_update_event(report));
}

class TestableAlpacaExchange : public AlpacaExchange {
public:
    using AlpacaExchange::AlpacaExchange;
    void process() { processRequest(); }
};

/// Symbols are process-wide and stay bound to the first exchange that lists them, so every
/// exchange here lists its own.
json base_config(const std::string &stock, const std::string &crypto) {
    auto config = json::parse(R"({
        "request_queue_size": 4096,
        "response_queue_size": 4096,
        "md_queue_size": 1048576,
        "order_gateway": {"port": 4004},
        "md_publisher": {"port": 5002}
    })");
    config["assets"] = json::array({{{"symbol", stock}}, {{"symbol", crypto}}});
    return config;
}

std::string fresh_symbol() {
    static int next = 0;
    return std::format("AX{}", ++next);
}

Request header(const char *symbol, MessageType type, uint64_t tag) {
    Request request;
    utils::copy_wire_field(request.symbol, symbol);
    request.msg_type = type;
    request.request_tag = tag;
    request.time_stamp = utils::get_current_time_ns();
    return request;
}

Request new_order(const char *user, const char *symbol, Side side, OrderType type, price_t price, qty_t qty,
                  uint64_t sequence) {
    Request request = header(symbol, MessageType::NEW_ORDER_SINGLE, make_tag(sequence, RequestKind::NEW));
    request.add_order = AddOrderMessage{};
    utils::copy_wire_field(request.add_order.user_id, user);
    utils::copy_wire_field(request.add_order.client_order_id, std::format("{}-{}", user, sequence));
    request.add_order.side = side;
    request.add_order.type = type;
    request.add_order.time_in_force = type == OrderType::MARKET ? TimeInForce::IMMEDIATE_OR_CANCEL : TimeInForce::GOOD_TILL_CANCEL;
    request.add_order.price = price;
    request.add_order.qty = qty;
    return request;
}

class AlpacaExchangeTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto config = base_config(stock_, crypto_);
        config["request_queue_shm_name"] = "alpaca_test_req";
        config["response_queue_shm_name"] = "alpaca_test_resp";
        config["md_queue_shm_name"] = "alpaca_test_md";
        exchange_ = makeTestExchange<TestableAlpacaExchange>(config);
        responses_ = std::make_unique<OrderResponseCollector>(exchange_->response_queue());
        md_ = std::make_unique<MarketDataCollector>(exchange_->md_queue());
    }

    std::vector<OrderResponse> send(const Request &request) {
        auto &queue = exchange_->request_queue();
        const auto index = queue.reserve();
        *queue[index] = request;
        queue.publish(index);
        exchange_->process();
        return responses_->collect();
    }

    /// The reports a request produced, folded the way the gateway folds them.
    std::vector<OrderResponse> trade(const Request &request) {
        auto reports = send(request);
        for (const auto &report : reports) {
            store_.apply(report);
            accounts_.apply(report);
        }
        return reports;
    }

    static std::string id_of(const std::vector<OrderResponse> &reports) {
        for (const auto &report : reports) {
            if (report.order_id[0] != '\0') {
                return report.order_id;
            }
        }
        return {};
    }

    MarketDataUpdate *subscribe(const char *symbol, AlpacaChannel channel) {
        Request request = header(symbol, MessageType::MD_SUBSCRIPTION, 0);
        request.md_subscription.channel = static_cast<uint8_t>(channel);
        request.md_subscription.client = nullptr;
        send(request);
        const auto frames = md_->collect(MDUpdateType::SUB_RESPONSE);
        return frames.empty() ? nullptr : frames.back();
    }

    const std::string stock_ = fresh_symbol();
    const std::string crypto_ = stock_ + "/USD";
    TestExchangePtr<TestableAlpacaExchange> exchange_;
    std::unique_ptr<OrderResponseCollector> responses_;
    std::unique_ptr<MarketDataCollector> md_;
    order_gateway::OrderStore store_;
    Accounts accounts_{100000.0};
};

}   // namespace

TEST_F(AlpacaExchangeTest, ListsEveryConfiguredAsset) {
    EXPECT_EQ(exchange_->venueConfig().assets.size(), 2u);
    for (const auto &name : {stock_, crypto_}) {
        auto *symbol = SymbolManager::instance().getSymbol(name, Venue::ALPACA);
        ASSERT_NE(symbol, nullptr) << name;
        EXPECT_NE(symbol->order_book_, nullptr) << name;
    }
}

TEST_F(AlpacaExchangeTest, RefusesALiveFeedAndBadAssets) {
    const auto other = fresh_symbol();
    auto feed = base_config(other, other + "/USD");
    feed["md_feeds"] = json::array({{{"type", "alpaca_ws"}, {"enabled", true}}});
    EXPECT_THROW(TestableAlpacaExchange{feed}, std::runtime_error);

    auto bad = base_config(other, other + "/USD");
    bad["assets"][0]["class"] = "future";
    EXPECT_THROW(TestableAlpacaExchange{bad}, std::runtime_error);

    auto off = base_config(other, other + "/USD");
    off["md_feeds"] = json::array({{{"type", "alpaca_ws"}, {"enabled", false}}});
    EXPECT_NO_THROW(TestableAlpacaExchange{off});

    // A second instance listing this one's asset would take over its book.
    EXPECT_THROW(TestableAlpacaExchange{base_config(stock_, fresh_symbol() + "/USD")}, std::runtime_error);
}

TEST_F(AlpacaExchangeTest, ClientsTradeAgainstEachOther) {
    const auto rest = trade(new_order("alice", stock_.c_str(), Side::SELL, OrderType::LIMIT, 100 * M, 10 * M, 1));
    ASSERT_FALSE(rest.empty());
    EXPECT_EQ(rest.back().order_status, OrderStatus::NEW);
    EXPECT_EQ(rest.back().request_tag, make_tag(1, RequestKind::NEW));
    const auto alice_id = id_of(rest);

    const auto take = trade(new_order("bob", stock_.c_str(), Side::BUY, OrderType::MARKET, NULL_PRICE, 4 * M, 2));
    bool bob_filled = false;
    for (const auto &report : take) {
        if (std::string_view(report.user_id) == "bob" && report.exec_type == ExecType::TRADE) {
            bob_filled = true;
            EXPECT_EQ(report.order_status, OrderStatus::FILLED);
            EXPECT_EQ(trade_update_event(report), "fill");
        }
    }
    EXPECT_TRUE(bob_filled);

    const Order *resting = store_.find(alice_id);
    ASSERT_NE(resting, nullptr);
    EXPECT_EQ(resting->status, OrderStatus::PARTIALLY_FILLED);
    EXPECT_EQ(resting->cum_quantity, 4 * M);
    EXPECT_EQ(accounts_.position_qty("alice", stock_.c_str()), -4 * M);
    EXPECT_EQ(accounts_.position_qty("bob", stock_.c_str()), 4 * M);
    EXPECT_DOUBLE_EQ(accounts_.cash("bob"), 99600.0);
}

TEST_F(AlpacaExchangeTest, ReplaceKeepsTheOrderId) {
    const auto alice_id = id_of(trade(new_order("alice", stock_.c_str(), Side::BUY, OrderType::LIMIT, 99 * M, 5 * M, 1)));
    ASSERT_FALSE(alice_id.empty());

    Request replace = header(stock_.c_str(), MessageType::ORDER_REPLACE_REQUEST, make_tag(2, RequestKind::REPLACE));
    replace.modify_order = ModifyOrderMessage{};
    utils::copy_wire_field(replace.modify_order.user_id, "alice");
    utils::copy_wire_field(replace.modify_order.order_id, alice_id);
    replace.modify_order.new_price = 98 * M;
    replace.modify_order.new_qty = 6 * M;
    const auto reports = trade(replace);
    ASSERT_FALSE(reports.empty());
    EXPECT_EQ(trade_update_event(reports.back()), "replaced");
    EXPECT_EQ(std::string_view(reports.back().order_id), alice_id);

    const Order *order = store_.find(alice_id);
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->price, 98 * M);
    EXPECT_EQ(order->quantity, 6 * M);
    EXPECT_EQ(to_alpaca_status(order->status, order->cum_quantity), sdk::order_status::new_);
    EXPECT_TRUE(is_open(order->status));
}

TEST_F(AlpacaExchangeTest, CancelRejectsSayWhichRequestFailed) {
    const auto alice_id = id_of(trade(new_order("alice", stock_.c_str(), Side::BUY, OrderType::LIMIT, 99 * M, 5 * M, 1)));

    Request cancel = header(stock_.c_str(), MessageType::ORDER_CANCEL_REQUEST, make_tag(2, RequestKind::CANCEL));
    cancel.cancel_order = CancelOrderMessage{};
    utils::copy_wire_field(cancel.cancel_order.user_id, "alice");
    utils::copy_wire_field(cancel.cancel_order.order_id, alice_id);
    auto reports = trade(cancel);
    ASSERT_FALSE(reports.empty());
    EXPECT_EQ(reports.back().order_status, OrderStatus::CANCELED);
    EXPECT_EQ(trade_update_event(reports.back()), "canceled");

    // The order is gone, so a second cancel is refused, and the reject must not touch the order.
    cancel.request_tag = make_tag(3, RequestKind::CANCEL);
    reports = trade(cancel);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].response_type, MessageType::REJECT);
    EXPECT_EQ(trade_update_event(reports[0]), "order_cancel_rejected");
    EXPECT_EQ(reject_error(reports[0].reject_reason).http, 404);
    EXPECT_EQ(store_.find(alice_id)->status, OrderStatus::CANCELED);
}

TEST_F(AlpacaExchangeTest, SubscriptionsAnswerPerChannel) {
    trade(new_order("alice", crypto_.c_str(), Side::BUY, OrderType::LIMIT, 99 * M, 2 * M, 1));
    trade(new_order("alice", crypto_.c_str(), Side::SELL, OrderType::LIMIT, 101 * M, 3 * M, 2));

    for (const auto channel : {AlpacaChannel::QUOTES, AlpacaChannel::ORDERBOOKS}) {
        auto *update = subscribe(crypto_.c_str(), channel);
        ASSERT_NE(update, nullptr);
        auto *response = reinterpret_cast<MDSubscriptionResponse *>(update->data);
        EXPECT_EQ(response->channel, static_cast<uint8_t>(channel));
        EXPECT_EQ(response->reject_reason, MDSubscriptionRejectReason::NONE);
        auto *snapshot = reinterpret_cast<BookSnapshot *>(response->data);
        const uint32_t bids = snapshot->num_bid;
        const uint32_t asks = snapshot->num_ask;
        EXPECT_EQ(bids, 1u);
        EXPECT_EQ(asks, 1u);
        const price_t best_bid = snapshot->levels[0].price;
        EXPECT_EQ(best_bid, 99 * M);
    }

    auto *trades = subscribe(crypto_.c_str(), AlpacaChannel::TRADES);
    ASSERT_NE(trades, nullptr);
    EXPECT_EQ(reinterpret_cast<MDSubscriptionResponse *>(trades->data)->channel,
              static_cast<uint8_t>(AlpacaChannel::TRADES));

    auto *unknown = subscribe("NOPE", AlpacaChannel::QUOTES);
    ASSERT_NE(unknown, nullptr);
    EXPECT_EQ(reinterpret_cast<MDSubscriptionResponse *>(unknown->data)->reject_reason,
              MDSubscriptionRejectReason::UNKNOWN_CONTRACT);
}
