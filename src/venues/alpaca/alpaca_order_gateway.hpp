#pragma once

#include "alpaca_accounts.hpp"
#include "alpaca_config.hpp"
#include "alpaca_orders.hpp"
#include <order_gateway/order_store.hpp>
#include <order_gateway/pending_responses.hpp>
#include <order_gateway/rest_ws_order_gateway.hpp>
#include <utils/fixed_string.hpp>
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace slick::sim::order_gateway {

struct AlpacaStreamData {
    std::string user_id;   ///< set once authorized
    bool listening = false;
};

/// Alpaca's trading API: REST under /v2 and the trade_updates socket on /stream, on one port as
/// Alpaca serves them. Everything runs on the gateway's loop thread. A drain rescheduled with
/// loop_->defer reads each report once, folds it into the order store and the accounts, answers
/// the REST request waiting on it and pushes the trade update.
class AlpacaOrderGateway : public RestWsOrderGateway {
    using HttpRes = uWS::HttpResponse<false>;
    using wsT = uWS::WebSocket<false, true, AlpacaStreamData>;

public:
    AlpacaOrderGateway(const nlohmann::json &config,
                       std::shared_ptr<const alpaca::VenueConfig> venue_config,
                       slick::queue<Request> &request_queue,
                       slick::queue<OrderResponse> &response_queue);
    /// The base destructor would run the base stop(), which leaves the drain rescheduling itself
    /// and the loop never exits.
    ~AlpacaOrderGateway() override { stop(); }

    std::string_view type() const noexcept override { return "REST"; }
    void start() override;
    void stop() override;

private:
    /// One HTTP request whose answer may wait on reports. uWS frees `response` when the client
    /// goes away, so `aborted` is checked before any late write.
    struct PendingHttp {
        HttpRes *response = nullptr;
        bool aborted = false;
        std::vector<PendingResponses::Id> ids;
    };
    /// What a handler needs from the request, copied out: uWS's request object is gone by the
    /// time the body has arrived.
    struct Call {
        std::string user;
        std::string path;    ///< the decoded URL after the route's prefix
        std::string query;   ///< raw, with its '?'; param() decodes in place, so once per key
        std::string body;
        bool refused = false;   ///< answered before the body ended

        std::string_view param(std::string_view key);
    };
    struct TimedWaiter {
        PendingResponses::Id id;
        std::chrono::steady_clock::time_point deadline;
    };
    using HttpPtr = std::shared_ptr<PendingHttp>;
    using Handler = void (AlpacaOrderGateway::*)(const HttpPtr &, Call &);
    /// Called with the report that settled a request, or nullptr when it timed out.
    using OnReport = std::function<void(const OrderResponse *)>;

    void setup_routes(uWS::App &app) override;
    void on_listen_socket(us_listen_socket_t *listen_socket) override;
    /// Authenticates, collects the body, then runs `handler`.
    void serve(HttpRes *res, uWS::HttpRequest *req, std::string_view prefix, Handler handler);
    bool authenticate(uWS::HttpRequest *req, std::string &user) const;

    void handle_submit(const HttpPtr &http, Call &call);
    void handle_replace(const HttpPtr &http, Call &call);
    void handle_cancel(const HttpPtr &http, Call &call);
    void handle_cancel_all(const HttpPtr &http, Call &call);
    void handle_list_orders(const HttpPtr &http, Call &call);
    void handle_get_order(const HttpPtr &http, Call &call);
    void handle_get_by_client_id(const HttpPtr &http, Call &call);
    void handle_list_positions(const HttpPtr &http, Call &call);
    void handle_get_position(const HttpPtr &http, Call &call);
    void handle_close_position(const HttpPtr &http, Call &call);
    void handle_close_all(const HttpPtr &http, Call &call);
    void handle_account(const HttpPtr &http, Call &call);
    void handle_list_assets(const HttpPtr &http, Call &call);
    void handle_get_asset(const HttpPtr &http, Call &call);
    void handle_clock(const HttpPtr &http, Call &call);
    void handle_calendar(const HttpPtr &http, Call &call);

    void handle_stream_message(wsT *ws, std::string_view message);
    void unlisten(wsT *ws);

    /// Publishes a new order; `on_report` gets its first report past PENDING_NEW.
    void submit(const HttpPtr &http, const std::string &user, const alpaca::NewOrder &order, OnReport on_report);
    /// Publishes a cancel; `on_report` gets CANCELED or the reject.
    void cancel(const HttpPtr &http, const Order &order, OnReport on_report);
    /// Closes every position of the user with market orders, answering 207.
    void close_positions(const HttpPtr &http, const std::string &user);
    /// What a settled order request came to: the order, or the error to answer with.
    std::variant<alpaca::sdk::order, alpaca::Error> order_outcome(const OrderResponse *report) const;
    void reply_order(const HttpPtr &http, const OrderResponse *report) const;
    /// The user's order, or null when it is unknown or someone else's.
    const Order *owned_order(std::string_view order_id, std::string_view user) const;
    std::vector<const Order *> open_orders(std::string_view user) const;
    const alpaca::Asset *find_asset(std::string_view symbol_or_id) const;

    void await(const HttpPtr &http, uint64_t tag, OrderStatus pending, OnReport on_report);
    void abandon(const HttpPtr &http);
    void schedule_drain();
    void drain();
    void expire_waiters();
    /// Indexes a new order's client id on its first report, or frees the id on a reject.
    void bind_client_id(const OrderResponse &response);
    /// `order` is what the store changed for this report, if anything.
    void publish_trade_update(const OrderResponse &response, const Order *order);

    static void reply(HttpRes *res, int http, std::string_view body);
    static void reply_error(HttpRes *res, const alpaca::Error &error);

    std::shared_ptr<const alpaca::VenueConfig> venue_config_;
    OrderStore orders_;   ///< projection, fed by drain()
    alpaca::Accounts accounts_;
    alpaca::UuidGenerator uuids_;
    PendingResponses pending_;
    std::vector<TimedWaiter> timed_waiters_;
    /// user + '\x1f' + client_order_id -> order id, for lookups and the uniqueness check. Empty
    /// while the order is in flight, so a second submit with the same id is refused meanwhile.
    std::unordered_map<std::string, std::string> by_client_id_;
    /// A new order's tag -> its by_client_id_ key, until the order's first report. Client ids stay
    /// out of the engine, whose duplicate check is per symbol rather than per account.
    std::unordered_map<uint64_t, std::string> new_client_keys_;
    std::unordered_map<std::string, std::unordered_set<wsT *>, utils::StringViewHash, utils::StringViewEq> listeners_;
    std::unordered_set<wsT *> streams_;   ///< every /stream socket, closed on stop()
    uint64_t response_cursor_ = 0;
    uint64_t next_sequence_ = 0;
    uint64_t created_ns_ = 0;   ///< the accounts' created_at
    std::chrono::milliseconds timeout_{5000};
    std::atomic_bool running_{false};
};

}   // namespace slick::sim::order_gateway
