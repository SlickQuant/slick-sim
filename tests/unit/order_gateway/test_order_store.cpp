#include <gtest/gtest.h>
#include <order_gateway/order_store.hpp>
#include <common/messages.hpp>
#include <common/order.hpp>
#include <cstring>
#include <memory>
#include <string>
#include "../test_helpers.hpp"

using namespace slick::sim;
using namespace slick::sim::test;
using namespace slick::sim::order_gateway;

namespace {

OrderResponse makeResponse(const std::string &order_id,
                           const std::string &user_id,
                           const std::string &symbol,
                           ExecType exec_type,
                           OrderStatus status) {
    OrderResponse r{};
    utils::copy_wire_field(r.order_id, order_id);
    utils::copy_wire_field(r.user_id, user_id);
    utils::copy_wire_field(r.symbol, symbol);
    utils::copy_wire_field(r.client_order_id, "coid-" + order_id);
    r.response_type = MessageType::EXECUTION_REPORT;
    r.exec_type = exec_type;
    r.order_status = status;
    r.order_type = OrderType::LIMIT;
    r.time_in_force = TimeInForce::GOOD_TILL_CANCEL;
    r.side = Side::BUY;
    r.price = kPrice100;
    r.qty = kQty10;
    r.leaves_qty = kQty10;
    r.cum_qty = 0;
    return r;
}

// The queue is only needed to construct the store; most of these drive apply()
// directly, which is the unit under test.
class OrderStoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        queue_ = makeTestQueue<OrderResponse>(1024, "test_order_store");
        store_ = std::make_unique<OrderStore>(*queue_);
    }
    TestQueuePtr<OrderResponse> queue_;
    std::unique_ptr<OrderStore> store_;
};

}  // namespace

TEST_F(OrderStoreTest, FirstReportCreatesTheOrderWithItsIdentity) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::PENDING_NEW));

    ASSERT_EQ(store_->size(), 1u);
    const Order *order = store_->find("ord-1");
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->user_id.view(), "alice");
    EXPECT_EQ(order->symbol.view(), "BTC-USD");
    EXPECT_EQ(order->client_order_id.view(), "coid-ord-1");
    EXPECT_EQ(order->status, OrderStatus::PENDING_NEW);
}

// Later reports update the same order rather than accumulating duplicates. That
// collapsing is the whole point of the projection.
TEST_F(OrderStoreTest, SubsequentReportsUpdateInPlace) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::PENDING_NEW));
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::NEW));

    EXPECT_EQ(store_->size(), 1u) << "an update created a second order";
    EXPECT_EQ(store_->find("ord-1")->status, OrderStatus::NEW);
}

TEST_F(OrderStoreTest, FillsAccumulateCountAndLastFillDetails) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::PENDING_NEW));

    auto partial = makeResponse("ord-1", "alice", "BTC-USD",
                                ExecType::TRADE, OrderStatus::PARTIALLY_FILLED);
    partial.last_fill_price = kPrice100;
    partial.last_qty = kQty3;
    partial.cum_qty = kQty3;
    partial.leaves_qty = kQty10 - kQty3;
    partial.avg_fill_price = kPrice100;
    partial.timestamp = 5000;
    store_->apply(partial);

    auto rest = partial;
    rest.order_status = OrderStatus::FILLED;
    rest.last_qty = kQty10 - kQty3;
    rest.cum_qty = kQty10;
    rest.leaves_qty = 0;
    rest.timestamp = 6000;
    store_->apply(rest);

    const Order *order = store_->find("ord-1");
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->num_fills, 2u) << "the fill count is derived from the stream";
    EXPECT_EQ(order->cum_quantity, kQty10);
    EXPECT_EQ(order->leaves_quantity, 0);
    EXPECT_EQ(order->status, OrderStatus::FILLED);
    ASSERT_TRUE(order->last_fill_time.has_value());
    EXPECT_EQ(order->last_fill_time.value(), 6000u);
}

// Acks and cancels are not fills and must not inflate the count.
TEST_F(OrderStoreTest, NonTradeReportsDoNotCountAsFills) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::PENDING_NEW));
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::NEW));
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::CANCELED, OrderStatus::CANCELED));

    EXPECT_EQ(store_->find("ord-1")->num_fills, 0u);
    EXPECT_EQ(store_->find("ord-1")->status, OrderStatus::CANCELED);
}

// The listing is per user: one client must never be shown another client's orders.
TEST_F(OrderStoreTest, OrdersAreScopedToTheirOwner) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD",
                               ExecType::NEW, OrderStatus::NEW));
    store_->apply(makeResponse("ord-2", "bob", "BTC-USD",
                               ExecType::NEW, OrderStatus::NEW));
    store_->apply(makeResponse("ord-3", "alice", "ETH-USD",
                               ExecType::NEW, OrderStatus::NEW));

    auto alice = store_->orders_of("alice");
    ASSERT_EQ(alice.size(), 2u);
    for (const Order *o : alice) {
        EXPECT_EQ(o->user_id.view(), "alice");
    }

    EXPECT_EQ(store_->orders_of("bob").size(), 1u);
    EXPECT_TRUE(store_->orders_of("nobody").empty());
}

TEST_F(OrderStoreTest, ListingIsNewestFirst) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD", ExecType::NEW, OrderStatus::NEW));
    store_->apply(makeResponse("ord-2", "alice", "BTC-USD", ExecType::NEW, OrderStatus::NEW));
    store_->apply(makeResponse("ord-3", "alice", "BTC-USD", ExecType::NEW, OrderStatus::NEW));

    auto orders = store_->orders_of("alice");
    ASSERT_EQ(orders.size(), 3u);
    EXPECT_EQ(orders[0]->order_id.view(), "ord-3");
    EXPECT_EQ(orders[1]->order_id.view(), "ord-2");
    EXPECT_EQ(orders[2]->order_id.view(), "ord-1");
}

// A response carrying no order id describes nothing that can be listed.
TEST_F(OrderStoreTest, ResponsesWithoutAnOrderIdAreIgnored) {
    store_->apply(makeResponse("", "alice", "BTC-USD", ExecType::NEW, OrderStatus::NEW));
    EXPECT_EQ(store_->size(), 0u);
}

TEST_F(OrderStoreTest, RejectAndCancelMessagesAreRetained) {
    auto rejected = makeResponse("ord-1", "alice", "BTC-USD",
                                 ExecType::REJECTED, OrderStatus::REJECTED);
    utils::copy_wire_field(rejected.error_message, "insufficient funds");
    store_->apply(rejected);
    EXPECT_EQ(store_->find("ord-1")->reject_message, "insufficient funds");

    auto canceled = makeResponse("ord-2", "alice", "BTC-USD",
                                 ExecType::CANCELED, OrderStatus::CANCELED);
    utils::copy_wire_field(canceled.error_message, "user requested");
    store_->apply(canceled);
    EXPECT_EQ(store_->find("ord-2")->cancel_message, "user requested");
}

// A rejected cancel or replace carries the target's id. It used to overwrite the order's status
// with REJECTED, and an unknown id created a ghost order in the owner's listing.
TEST_F(OrderStoreTest, CancelAndReplaceRejectsLeaveOrdersAlone) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD", ExecType::TRADE, OrderStatus::FILLED));

    auto cancel_reject = makeResponse("ord-1", "alice", "BTC-USD", ExecType::REJECTED, OrderStatus::REJECTED);
    cancel_reject.response_type = MessageType::REJECT;
    store_->apply(cancel_reject);
    EXPECT_EQ(store_->find("ord-1")->status, OrderStatus::FILLED);

    auto unknown = makeResponse("no-such-order", "alice", "BTC-USD", ExecType::REJECTED, OrderStatus::REJECTED);
    unknown.response_type = MessageType::REJECT;
    store_->apply(unknown);
    EXPECT_EQ(store_->find("no-such-order"), nullptr);
    EXPECT_EQ(store_->orders_of("alice").size(), 1u);
}

// A refused amendment sends no report after PENDING_REPLACE, only the reject. The order is still
// working, so the store must not leave it pending_replace.
TEST_F(OrderStoreTest, AReplaceRejectReopensThePendingReplaceOrder) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD", ExecType::NEW, OrderStatus::NEW));
    auto pending = makeResponse("ord-1", "alice", "BTC-USD", ExecType::PENDING_REPLACE, OrderStatus::PENDING_REPLACE);
    pending.request_tag = 9;
    store_->apply(pending);
    ASSERT_EQ(store_->find("ord-1")->status, OrderStatus::PENDING_REPLACE);

    auto other = makeResponse("ord-1", "alice", "BTC-USD", ExecType::REJECTED, OrderStatus::REJECTED);
    other.response_type = MessageType::REJECT;
    other.request_tag = 8;
    store_->apply(other);
    EXPECT_EQ(store_->find("ord-1")->status, OrderStatus::PENDING_REPLACE);   // not this replace's

    auto reject = makeResponse("ord-1", "alice", "BTC-USD", ExecType::REJECTED, OrderStatus::REJECTED);
    reject.response_type = MessageType::REJECT;
    reject.request_tag = 9;
    EXPECT_EQ(store_->apply(reject), nullptr);
    EXPECT_EQ(store_->find("ord-1")->status, OrderStatus::NEW);
}

namespace {

OrderResponse makeNewOrderReject(const std::string &user_id, uint64_t request_tag) {
    auto reject = makeResponse("", user_id, "BTC-USD", ExecType::REJECTED, OrderStatus::REJECTED);
    reject.response_type = MessageType::REJECT;
    reject.request_tag = request_tag;
    return reject;
}

}  // namespace

// The engine acks a new order as PENDING_NEW, with its id, before matching it. Self-match
// prevention then rejects the request without the id, and the order stayed pending_new for good.
TEST_F(OrderStoreTest, ARejectAfterTheAckClosesTheNewOrder) {
    auto pending = makeResponse("ord-1", "alice", "BTC-USD", ExecType::NEW, OrderStatus::PENDING_NEW);
    pending.request_tag = 7;
    store_->apply(pending);

    auto reject = makeNewOrderReject("alice", 7);
    utils::copy_wire_field(reject.error_message, "self match");
    const Order *order = store_->apply(reject);

    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order, store_->find("ord-1"));
    EXPECT_EQ(order->status, OrderStatus::REJECTED);
    EXPECT_EQ(order->leaves_quantity, 0);
    EXPECT_EQ(order->reject_message, "self match");
    EXPECT_EQ(store_->size(), 1u);
    EXPECT_EQ(store_->apply(reject), nullptr);   // already closed
}

// Another request's reject, another user's, or an untagged one must leave the order open. Untagged
// requests can't be told apart: a duplicate client order id would close the order it duplicates.
TEST_F(OrderStoreTest, AnUnrelatedNewOrderRejectLeavesTheLastOrderOpen) {
    auto pending = makeResponse("ord-1", "alice", "BTC-USD", ExecType::NEW, OrderStatus::PENDING_NEW);
    pending.request_tag = 7;
    store_->apply(pending);
    EXPECT_EQ(store_->apply(makeNewOrderReject("alice", 8)), nullptr);
    EXPECT_EQ(store_->apply(makeNewOrderReject("bob", 7)), nullptr);

    store_->apply(makeResponse("ord-2", "alice", "BTC-USD", ExecType::NEW, OrderStatus::PENDING_NEW));
    EXPECT_EQ(store_->apply(makeNewOrderReject("alice", 0)), nullptr);

    EXPECT_EQ(store_->find("ord-1")->status, OrderStatus::PENDING_NEW);
    EXPECT_EQ(store_->find("ord-2")->status, OrderStatus::PENDING_NEW);
}

// A gateway that keeps client ids out of the engine names the order itself. Later reports, which
// carry the engine's (empty or other) id, must not undo that.
TEST_F(OrderStoreTest, AClientOrderIdSetAfterTheFirstReportSticks) {
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD", ExecType::NEW, OrderStatus::PENDING_NEW));
    store_->set_client_order_id("ord-1", "mine");
    store_->set_client_order_id("no-such-order", "theirs");
    store_->apply(makeResponse("ord-1", "alice", "BTC-USD", ExecType::NEW, OrderStatus::NEW));

    EXPECT_EQ(store_->find("ord-1")->client_order_id.view(), "mine");
    EXPECT_EQ(store_->size(), 1u);
}

// Some writers leave the fixed 256-byte wire field unterminated. An unbounded C-string copy could
// include bytes beyond the slot in the stored order and JSON listing, where invalid UTF-8 made
// dump() throw in a uWebSockets callback. Keep the read inside the field.
TEST_F(OrderStoreTest, AMessageFieldWithNoTerminatorIsReadWithinItsBuffer) {
    auto canceled = makeResponse("ord-1", "alice", "BTC-USD",
                                 ExecType::CANCELED, OrderStatus::CANCELED);
    std::memset(canceled.error_message, 0xAB, sizeof(canceled.error_message));

    store_->apply(canceled);

    const Order *order = store_->find("ord-1");
    ASSERT_NE(order, nullptr);
    EXPECT_EQ(order->cancel_message.size(), sizeof(canceled.error_message));
}

// drain() is how the gateway actually feeds the store, and its cursor must advance
// so a second drain does not replay what it already consumed.
TEST_F(OrderStoreTest, DrainConsumesFromTheResponseQueueExactlyOnce) {
    for (int i = 1; i <= 3; ++i) {
        auto index = queue_->reserve();
        *(*queue_)[index] = makeResponse("q-ord-" + std::to_string(i), "carol",
                                         "BTC-USD", ExecType::NEW, OrderStatus::NEW);
        queue_->publish(index);
    }

    store_->drain();
    EXPECT_EQ(store_->orders_of("carol").size(), 3u);

    store_->drain();
    EXPECT_EQ(store_->orders_of("carol").size(), 3u);
    EXPECT_EQ(store_->find("q-ord-1")->num_fills, 0u);
}

// The WS gateway already drains the response stream for its own dispatch, so its
// store is fed through apply() and holds no cursor. drain() must be harmless there
// rather than silently taking a second pass over the queue.
TEST(OrderStoreProjectionOnlyTest, DrainIsANoOpWithoutAQueue) {
    OrderStore store;

    store.apply(makeResponse("ord-1", "alice", "BTC-USD",
                             ExecType::NEW, OrderStatus::NEW));
    ASSERT_EQ(store.size(), 1u);

    store.drain();

    EXPECT_EQ(store.size(), 1u);
    EXPECT_EQ(store.orders_of("alice").size(), 1u);
}
