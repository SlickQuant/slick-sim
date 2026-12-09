#pragma once

#include <common/messages.hpp>
#include <common/order.hpp>
#include <slick/queue.hpp>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slick::sim::order_gateway {

/// Tracks the orders reported to one gateway.
///
/// Order books belong to the exchange thread, so reading them from a gateway's
/// event loop would race. Replaying OrderResponse messages reconstructs each
/// order's identity and state without reading exchange-owned data.
///
/// Each gateway has its own store. slick::queue readers have independent cursors,
/// so draining the store does not disturb request handlers polling for replies.
/// All access stays on the gateway's uWebSockets loop thread; the store has no
/// internal synchronisation.
class OrderStore {
public:
    /// Projection only. For a gateway that already drains the response stream for
    /// its own purposes and can feed apply() from that same read - taking a second
    /// cursor would mean reading every response twice to no benefit.
    OrderStore() = default;
    // last_new_ points into by_order_id_, so a copy would point into the original.
    OrderStore(const OrderStore &) = delete;
    OrderStore &operator=(const OrderStore &) = delete;

    /// Self-draining, with its own cursor. For a gateway that has no continuous
    /// reader of its own and needs to catch up on demand.
    explicit OrderStore(slick::queue<OrderResponse> &response_queue)
        : response_queue_(&response_queue)
        , cursor_(response_queue.initial_reading_index()) {}

    /// Applies every response published since the last call. A no-op on a store
    /// constructed without a queue, whose owner feeds it through apply() instead.
    ///
    /// Bounded per call so a caller on the event loop cannot be stalled indefinitely
    /// by a backlog; whatever is left is picked up by the next drain.
    void drain(int max_batch = 4096) {
        if (response_queue_ == nullptr) {
            return;
        }
        for (int i = 0; i < max_batch; ++i) {
            auto [data, size] = response_queue_->read(cursor_);
            if (data == nullptr) {
                break;
            }
            apply(*data);
        }
    }

    /// The orders belonging to one user, most recently created first.
    std::vector<const Order*> orders_of(std::string_view user_id) const {
        std::vector<const Order*> result;
        auto it = ids_by_user_.find(std::string(user_id));
        if (it == ids_by_user_.end()) {
            return result;
        }
        result.reserve(it->second.size());
        // ids_by_user_ is append-ordered, so walking it backwards yields newest
        // first without having to sort on a timestamp that ties across a batch.
        for (auto id = it->second.rbegin(); id != it->second.rend(); ++id) {
            auto order = by_order_id_.find(*id);
            if (order != by_order_id_.end()) {
                result.push_back(&order->second);
            }
        }
        return result;
    }

    const Order* find(std::string_view order_id) const {
        auto it = by_order_id_.find(std::string(order_id));
        return it == by_order_id_.end() ? nullptr : &it->second;
    }

    size_t size() const noexcept { return by_order_id_.size(); }

    /// Lists an order under `client_order_id` instead of the one its reports carry, for a gateway
    /// that keeps client ids out of the engine. Later reports leave it: identity is fixed at first
    /// sight.
    void set_client_order_id(std::string_view order_id, std::string_view client_order_id) {
        if (auto it = by_order_id_.find(std::string(order_id)); it != by_order_id_.end()) {
            it->second.client_order_id = client_order_id;
        }
    }

    /// Folds one execution report into the order it describes, creating it on first
    /// sight, and returns that order, or nullptr when the report changed none. Public so
    /// tests can drive it without standing up a queue.
    const Order* apply(const OrderResponse &response) {
        std::string order_id(response.order_id,
                             ::strnlen(response.order_id, sizeof(response.order_id)));
        // A cancel or replace reject names its target but describes the request, not the order.
        // Folding it in marked a working or filled order REJECTED, and an unknown id became a ghost
        // order. A new-order reject names no order.
        if (response.response_type == MessageType::REJECT) {
            if (order_id.empty()) {
                return rejectLastNew(response);
            }
            reopenAfterReplaceReject(order_id, response);
            return nullptr;
        }
        if (order_id.empty()) {
            return nullptr;
        }

        auto [it, inserted] = by_order_id_.try_emplace(order_id);
        Order &order = it->second;

        if (inserted) {
            // Identity and creation are fixed at first sight; every later report for
            // this order repeats them, and PENDING_NEW is always the first.
            order.order_id = order_id;
            order.symbol = response.symbol;
            order.user_id = response.user_id;
            order.client_order_id = response.client_order_id;
            order.created_time = response.creation_time;
            order.product_type = ProductType::SPOT;
            ids_by_user_[order.user_id.str()].push_back(order_id);
            last_new_ = &order;   // node-based map: the pointer stays valid
        }

        order.request_tag = response.request_tag;
        order.side = response.side;
        order.type = response.order_type;
        order.time_in_force = response.time_in_force;
        order.status = response.order_status;
        order.post_only = response.post_only;
        order.price = response.price;
        order.quantity = response.qty;
        order.leaves_quantity = response.leaves_qty;
        order.cum_quantity = response.cum_qty;
        order.avg_fill_price = response.avg_fill_price;
        order.last_update_time = response.timestamp;
        order.pending_cancel = response.order_status == OrderStatus::PENDING_CANCEL;

        if (response.exec_type == ExecType::TRADE) {
            // num_fills is counted here rather than read off the report, because the
            // report has no such field - the fill count is a property of the stream.
            // Each response is consumed once, so this cannot double count.
            order.last_fill_price = response.last_fill_price;
            order.last_fill_qty = response.last_qty;
            // Copy first: optional's operator= binds a reference, and timestamp is a packed,
            // misaligned field (UBSan halts on the reference).
            order.last_fill_time = uint64_t{response.timestamp};
            ++order.num_fills;
        }

        order.filled_value = to_price_double(response.avg_fill_price)
                           * to_qty_double(response.cum_qty);

        if (response.order_status == OrderStatus::REJECTED) {
            order.reject_message = error_message_of(response);
        } else if (response.order_status == OrderStatus::CANCELED) {
            order.cancel_message = error_message_of(response);
        }
        return &order;
    }

private:
    /// A replace is acked as PENDING_REPLACE and the engine sends no report when it then refuses the
    /// amendment, only this reject, so the order stayed pending_replace for good. The reject carries
    /// the replace's tag, which the PENDING_REPLACE report left on the order.
    void reopenAfterReplaceReject(const std::string &order_id, const OrderResponse &response) {
        auto it = by_order_id_.find(order_id);
        if (it == by_order_id_.end()) {
            return;
        }
        Order &order = it->second;
        if (order.status == OrderStatus::PENDING_REPLACE && response.request_tag != 0 &&
            order.request_tag == response.request_tag) {
            order.status = order.cum_quantity > 0 ? OrderStatus::PARTIALLY_FILLED : OrderStatus::NEW;
        }
    }

    /// The engine reports a new order as PENDING_NEW, with its id, before matching it. A refusal
    /// found while matching, such as self-match prevention, comes back as a reject without the id,
    /// which left the order open here for good. One request's reports are contiguous, so that order
    /// is the last one created, still tagged with the reject's request. An untagged reject is
    /// skipped: a duplicate client order id would otherwise close the order it duplicates.
    Order* rejectLastNew(const OrderResponse &response) {
        Order *order = last_new_;
        const uint64_t tag = response.request_tag;
        if (order == nullptr || tag == 0 || order->request_tag != tag ||
            order->user_id.view() != std::string_view(response.user_id,
                                                      ::strnlen(response.user_id, sizeof(response.user_id))) ||
            order->status == OrderStatus::FILLED || order->status == OrderStatus::CANCELED ||
            order->status == OrderStatus::REJECTED) {
            return nullptr;
        }
        last_new_ = nullptr;
        order->status = OrderStatus::REJECTED;
        order->leaves_quantity = 0;
        order->pending_cancel = false;
        order->last_update_time = response.timestamp;
        order->reject_message = error_message_of(response);
        return order;
    }

    /// The fixed 256-byte wire field may lack a terminator. Producers clear its first byte when no
    /// message is present, but an older writer or torn report can leave it full. Bound the copy so
    /// the store and its JSON listing cannot include bytes beyond the field.
    static std::string error_message_of(const OrderResponse &response) {
        return std::string(response.error_message,
                           strnlen(response.error_message, sizeof(response.error_message)));
    }

    slick::queue<OrderResponse> *response_queue_ = nullptr;
    uint64_t cursor_ = 0;

    std::unordered_map<std::string, Order> by_order_id_;
    /// Append-ordered per user, so listings keep a stable, meaningful sequence.
    std::unordered_map<std::string, std::vector<std::string>> ids_by_user_;
    /// The order the last PENDING_NEW created. See rejectLastNew().
    Order *last_new_ = nullptr;
};

}   // end namespace slick::sim::order_gateway
