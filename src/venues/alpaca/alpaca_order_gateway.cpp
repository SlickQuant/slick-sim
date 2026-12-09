#include "alpaca_order_gateway.hpp"
#include "alpaca_calendar.hpp"
#include <slick/logger.hpp>
#include <utils/timestamp.hpp>
#include <utils/ws_sockets.hpp>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <optional>

using namespace slick::sim;
using namespace slick::sim::order_gateway;
namespace alp = slick::sim::alpaca;
namespace sdk = alp::sdk;
using json = nlohmann::json;

namespace {

constexpr size_t MAX_BODY = 64 * 1024;
constexpr size_t MAX_KEY_ID = sizeof(AddOrderMessage::user_id) - 1;
constexpr int DEFAULT_LIMIT = 50;
constexpr int MAX_LIMIT = 500;

template <size_t N>
std::string_view wire_view(const char (&field)[N]) noexcept {
    return {field, strnlen(field, N)};
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/// Path segments arrive as sent: the SDK writes "BTC/USD" raw, another client may send "BTC%2FUSD".
std::string percent_decode(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const int hi = text[i] == '%' && i + 2 < text.size() ? hex_value(text[i + 1]) : -1;
        const int lo = hi >= 0 ? hex_value(text[i + 2]) : -1;
        if (lo >= 0) {
            out += static_cast<char>(hi * 16 + lo);
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

bool parse_int(std::string_view text, int &out) noexcept {
    const auto *end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && ptr == end;
}

std::string client_key(std::string_view user, std::string_view client_order_id) {
    std::string key;
    key.reserve(user.size() + 1 + client_order_id.size());
    key.append(user);
    key += '\x1f';
    key.append(client_order_id);
    return key;
}

alp::Error bad_request(std::string message) { return {400, 40010000, std::move(message)}; }
alp::Error timed_out() { return {408, 40810000, "request timed out"}; }
alp::Error not_open(const Order &order) {
    return alp::unprocessable(std::format("order is already in \"{}\" state",
                                          to_string_view(alp::to_alpaca_status(order.status, order.cum_quantity))));
}

json order_json(const Order &order, const alp::VenueConfig &config) {
    return alp::to_alpaca_order(order, config.find(order.symbol.view()));
}

/// The answers of several requests made for one HTTP call, sent as 207 once all are in.
struct Batch {
    json results;
    size_t remaining;
    explicit Batch(size_t count) : results(json::array()), remaining(count) {
        for (size_t i = 0; i < count; ++i) {
            results.push_back(nullptr);
        }
    }
};

constexpr std::string_view AUTHORIZED = R"({"stream":"authorization","data":{"status":"authorized","action":"authenticate"}})";
constexpr std::string_view UNAUTHORIZED = R"({"stream":"authorization","data":{"status":"unauthorized","action":"authenticate"}})";
constexpr std::string_view LISTEN_UNAUTHORIZED = R"({"stream":"authorization","data":{"status":"unauthorized","action":"listen"}})";
constexpr std::string_view LISTENING = R"({"stream":"listening","data":{"streams":["trade_updates"]}})";
constexpr std::string_view NOT_LISTENING = R"({"stream":"listening","data":{"streams":[]}})";

}   // namespace

std::string_view AlpacaOrderGateway::Call::param(std::string_view key) {
    return query.empty() ? std::string_view{} : uWS::getDecodedQueryValue(key, query);
}

AlpacaOrderGateway::AlpacaOrderGateway(const json &config,
                                       std::shared_ptr<const alp::VenueConfig> venue_config,
                                       slick::queue<Request> &request_queue,
                                       slick::queue<OrderResponse> &response_queue)
    : RestWsOrderGateway(Venue::ALPACA, request_queue, response_queue, config.value("port", 4004))
    , venue_config_(std::move(venue_config))
    , accounts_(venue_config_->initial_cash)
    , response_cursor_(response_queue.initial_reading_index())
    , created_ns_(utils::get_current_time_ns())
    , timeout_(config.value("request_timeout_ms", 5000))
{
}

void AlpacaOrderGateway::start() {
    running_.store(true, std::memory_order_release);
    RestWsOrderGateway::start();
}

void AlpacaOrderGateway::stop() {
    running_.store(false, std::memory_order_release);
    if (loop_ != nullptr && thread_.joinable()) {
        // Each stream hears why before the base's stop closes the app under it.
        loop_->defer([this]() { utils::end_sockets(streams_); });
    }
    RestWsOrderGateway::stop();
}

void AlpacaOrderGateway::on_listen_socket(us_listen_socket_t *) {
    schedule_drain();
}

void AlpacaOrderGateway::setup_routes(uWS::App &app) {
    auto on = [this](std::string_view prefix, Handler handler) {
        return [this, prefix, handler](HttpRes *res, uWS::HttpRequest *req) { serve(res, req, prefix, handler); };
    };
    using G = AlpacaOrderGateway;
    app.get("/v2/account", on({}, &G::handle_account));
    app.post("/v2/orders", on({}, &G::handle_submit));
    app.get("/v2/orders", on({}, &G::handle_list_orders));
    app.del("/v2/orders", on({}, &G::handle_cancel_all));
    app.get("/v2/orders:by_client_order_id", on({}, &G::handle_get_by_client_id));
    app.get("/v2/orders/*", on("/v2/orders/", &G::handle_get_order));
    app.patch("/v2/orders/*", on("/v2/orders/", &G::handle_replace));
    app.del("/v2/orders/*", on("/v2/orders/", &G::handle_cancel));
    app.get("/v2/positions", on({}, &G::handle_list_positions));
    app.del("/v2/positions", on({}, &G::handle_close_all));
    // Wildcards, because a crypto symbol arrives as two segments: /v2/positions/BTC/USD.
    app.get("/v2/positions/*", on("/v2/positions/", &G::handle_get_position));
    app.del("/v2/positions/*", on("/v2/positions/", &G::handle_close_position));
    app.get("/v2/assets", on({}, &G::handle_list_assets));
    app.get("/v2/assets/*", on("/v2/assets/", &G::handle_get_asset));
    app.get("/v2/clock", on({}, &G::handle_clock));
    app.get("/v2/calendar", on({}, &G::handle_calendar));

    app.ws<AlpacaStreamData>("/stream", {
        .compression = uWS::DISABLED,
        .maxPayloadLength = 64 * 1024,
        .idleTimeout = 120,
        .maxBackpressure = 16 * 1024 * 1024,
        .open = [this](wsT *ws) { streams_.insert(ws); },
        .message = [this](wsT *ws, std::string_view message, uWS::OpCode) { handle_stream_message(ws, message); },
        .close = [this](wsT *ws, int, std::string_view) {
            unlisten(ws);
            streams_.erase(ws);
        },
    });

    app.any("/*", [](HttpRes *res, uWS::HttpRequest *) { reply_error(res, alp::not_found("endpoint not found")); });
}

// ---------------------------------------------------------------------------------------------
// Plumbing
// ---------------------------------------------------------------------------------------------

bool AlpacaOrderGateway::authenticate(uWS::HttpRequest *req, std::string &user) const {
    const auto key = req->getHeader("apca-api-key-id");
    // A longer key would be cut to fit the wire's user_id, and the user's orders lost under it.
    if (key.size() > MAX_KEY_ID || !venue_config_->authorized(key, req->getHeader("apca-api-secret-key"))) {
        return false;
    }
    user.assign(key);
    return true;
}

void AlpacaOrderGateway::serve(HttpRes *res, uWS::HttpRequest *req, std::string_view prefix, Handler handler) {
    auto call = std::make_shared<Call>();
    if (!authenticate(req, call->user)) {
        reply_error(res, alp::unauthorized());
        return;
    }
    const auto url = req->getUrl();
    if (!prefix.empty() && url.size() > prefix.size()) {
        call->path = percent_decode(url.substr(prefix.size()));
    }
    if (const auto query = req->getQuery(); !query.empty()) {
        call->query.reserve(query.size() + 1);
        call->query += '?';
        call->query += query;
    }

    auto http = std::make_shared<PendingHttp>();
    http->response = res;
    res->onAborted([this, http]() {
        http->aborted = true;
        abandon(http);
    });
    // uWS calls this once with an empty last chunk for a request without a body.
    res->onData([this, http, call, handler](std::string_view chunk, bool last) {
        if (call->refused) {
            return;
        }
        if (call->body.size() + chunk.size() > MAX_BODY) {
            call->refused = true;
            reply_error(http->response, bad_request("request body is too large"));
            return;
        }
        call->body.append(chunk);
        if (last) {
            (this->*handler)(http, *call);
        }
    });
}

void AlpacaOrderGateway::reply(HttpRes *res, int http, std::string_view body) {
    // Corked: a reply from the drain runs outside any socket callback.
    res->cork([res, http, body]() {
        res->writeStatus(alp::status_line(http));
        if (http != 204) {
            res->writeHeader("Content-Type", "application/json");
        }
        res->end(body);
    });
}

void AlpacaOrderGateway::reply_error(HttpRes *res, const alp::Error &error) {
    reply(res, error.http, alp::error_body(error));
}

void AlpacaOrderGateway::await(const HttpPtr &http, uint64_t tag, OrderStatus pending, OnReport on_report) {
    auto id_slot = std::make_shared<PendingResponses::Id>(PendingResponses::kNoId);
    const auto id = pending_.add(
        [tag, pending](const OrderResponse &response) {
            return response.request_tag == tag && response.order_status != pending;
        },
        [this, id_slot, http, on_report = std::move(on_report)](const OrderResponse *response) {
            const auto done = *id_slot;
            std::erase_if(timed_waiters_, [done](const TimedWaiter &waiter) { return waiter.id == done; });
            std::erase(http->ids, done);
            if (!http->aborted) {
                on_report(response);
            }
        });
    *id_slot = id;
    http->ids.push_back(id);
    timed_waiters_.push_back({id, std::chrono::steady_clock::now() + timeout_});
}

void AlpacaOrderGateway::abandon(const HttpPtr &http) {
    for (const auto id : http->ids) {
        pending_.abandon(id);
        std::erase_if(timed_waiters_, [id](const TimedWaiter &waiter) { return waiter.id == id; });
    }
    http->ids.clear();
}

void AlpacaOrderGateway::expire_waiters() {
    const auto now = std::chrono::steady_clock::now();
    std::vector<PendingResponses::Id> due;
    for (const auto &waiter : timed_waiters_) {
        if (waiter.deadline <= now) {
            due.push_back(waiter.id);
        }
    }
    for (const auto id : due) {
        pending_.expire(id);   // its completion untracks it
    }
}

void AlpacaOrderGateway::schedule_drain() {
    if (running_.load(std::memory_order_acquire) && loop_ != nullptr) {
        loop_->defer([this]() { drain(); });
    }
}

void AlpacaOrderGateway::drain() {
    // Bounded so sockets get the loop during a flood; the rest waits for the next pass.
    for (int i = 0; i < 256; ++i) {
        auto [data, size] = response_queue_.read(response_cursor_);
        if (data == nullptr) {
            break;
        }
        const OrderResponse &response = *data;
        const Order *order = orders_.apply(response);
        accounts_.apply(response);
        if (alp::tag_kind(response.request_tag) == alp::RequestKind::NEW) {
            bind_client_id(response);
        }
        pending_.dispatch(response);
        publish_trade_update(response, order);
    }
    if (!timed_waiters_.empty()) {
        expire_waiters();
    }
    schedule_drain();
}

void AlpacaOrderGateway::bind_client_id(const OrderResponse &response) {
    // Only an order's first report finds its tag: PENDING_NEW, or a reject before the engine took it.
    // A copy: OrderResponse is packed, and find() would bind its key reference to the misaligned field.
    const uint64_t tag = response.request_tag;
    auto it = new_client_keys_.find(tag);
    if (it == new_client_keys_.end()) {
        return;
    }
    const auto order_id = wire_view(response.order_id);
    if (response.response_type == MessageType::REJECT || order_id.empty()) {
        by_client_id_.erase(it->second);   // no order holds the id
    } else {
        const std::string_view key = it->second;
        orders_.set_client_order_id(order_id, key.substr(key.find('\x1f') + 1));
        by_client_id_[it->second] = order_id;
    }
    new_client_keys_.erase(it);
}

void AlpacaOrderGateway::publish_trade_update(const OrderResponse &response, const Order *order) {
    auto listening = listeners_.find(wire_view(response.user_id));
    if (listening == listeners_.end() || listening->second.empty()) {
        return;
    }
    // A new order refused while matching (self-match prevention) is rejected without its id. The
    // store found it.
    const bool rejected_new = response.order_id[0] == '\0' && order != nullptr;
    const auto event = rejected_new ? sdk::trade_update_event::rejected : alp::to_trade_update_event(response);
    if (event == sdk::trade_update_event::unknown) {
        return;
    }
    if (order == nullptr) {
        order = orders_.find(wire_view(response.order_id));
    }
    if (order == nullptr) {
        return;   // a reject naming an order this gateway never saw
    }
    const auto symbol = order->symbol.view();
    sdk::trade_update update;
    update.event = event;
    update.order = alp::to_alpaca_order(*order, venue_config_->find(symbol));
    update.execution_id = uuids_.next();
    update.timestamp = static_cast<uint64_t>(response.timestamp);
    if (response.exec_type == ExecType::TRADE) {
        update.price = to_price_double(response.last_fill_price);
        update.qty = to_qty_double(response.last_qty);
        update.position_qty = to_qty_double(accounts_.position_qty(wire_view(response.user_id), symbol));
    }
    const auto frame = alp::dump_json({{"stream", "trade_updates"}, {"data", json(update)}});
    for (auto *ws : listening->second) {
        ws->send(frame, uWS::OpCode::TEXT);
    }
}

// ---------------------------------------------------------------------------------------------
// Orders
// ---------------------------------------------------------------------------------------------

const Order *AlpacaOrderGateway::owned_order(std::string_view order_id, std::string_view user) const {
    const Order *order = order_id.empty() ? nullptr : orders_.find(order_id);
    return order != nullptr && order->user_id.view() == user ? order : nullptr;
}

std::vector<const Order *> AlpacaOrderGateway::open_orders(std::string_view user) const {
    auto orders = orders_.orders_of(user);
    std::erase_if(orders, [](const Order *order) { return !alp::is_open(order->status); });
    return orders;
}

const alp::Asset *AlpacaOrderGateway::find_asset(std::string_view symbol_or_id) const {
    if (const auto *asset = venue_config_->find(symbol_or_id)) {
        return asset;
    }
    for (const auto &asset : venue_config_->assets) {
        if (asset.id == symbol_or_id) {
            return &asset;
        }
    }
    return nullptr;
}

std::variant<sdk::order, alp::Error> AlpacaOrderGateway::order_outcome(const OrderResponse *report) const {
    if (report == nullptr) {
        return timed_out();
    }
    if (report->response_type == MessageType::REJECT || report->order_status == OrderStatus::REJECTED) {
        return alp::reject_error(report->reject_reason);
    }
    if (const Order *order = orders_.find(wire_view(report->order_id))) {
        return alp::to_alpaca_order(*order, venue_config_->find(order->symbol.view()));
    }
    return alp::not_found("order not found");
}

void AlpacaOrderGateway::reply_order(const HttpPtr &http, const OrderResponse *report) const {
    const auto outcome = order_outcome(report);
    if (const auto *order = std::get_if<sdk::order>(&outcome)) {
        reply(http->response, 200, alp::dump_json(*order));
    } else {
        reply_error(http->response, std::get<alp::Error>(outcome));
    }
}

void AlpacaOrderGateway::submit(const HttpPtr &http, const std::string &user, const alp::NewOrder &order,
                                OnReport on_report) {
    const uint64_t tag = alp::make_tag(++next_sequence_, alp::RequestKind::NEW);
    // Reserved until the order's first report (bind_client_id). Alpaca gives every order one.
    auto key = client_key(user, order.client_order_id.empty() ? uuids_.next() : order.client_order_id);
    by_client_id_.try_emplace(key);
    new_client_keys_.emplace(tag, std::move(key));
    await(http, tag, OrderStatus::PENDING_NEW, std::move(on_report));

    const auto index = request_queue_.reserve();
    auto *request = request_queue_[index];
    request->time_stamp = utils::get_current_time_ns();
    request->request_tag = tag;
    request->msg_type = MessageType::NEW_ORDER_SINGLE;
    utils::copy_wire_field(request->symbol, order.asset->symbol);
    // No client order id: the engine's duplicate check is per symbol, and Alpaca's per account.
    request->add_order = AddOrderMessage{};
    utils::copy_wire_field(request->add_order.user_id, user);
    request->add_order.side = order.side;
    request->add_order.type = order.type;
    request->add_order.time_in_force = order.tif;
    request->add_order.price = order.limit_price;
    request->add_order.qty = order.qty;
    request->add_order.expire_time = 0;
    request_queue_.publish(index);
}

void AlpacaOrderGateway::cancel(const HttpPtr &http, const Order &order, OnReport on_report) {
    const uint64_t tag = alp::make_tag(++next_sequence_, alp::RequestKind::CANCEL);
    await(http, tag, OrderStatus::PENDING_CANCEL, std::move(on_report));

    const auto index = request_queue_.reserve();
    auto *request = request_queue_[index];
    request->time_stamp = utils::get_current_time_ns();
    request->request_tag = tag;
    request->msg_type = MessageType::ORDER_CANCEL_REQUEST;
    utils::copy_wire_field(request->symbol, order.symbol.view());
    request->cancel_order = CancelOrderMessage{};
    utils::copy_wire_field(request->cancel_order.user_id, order.user_id.view());
    utils::copy_wire_field(request->cancel_order.order_id, order.order_id.view());
    request_queue_.publish(index);
}

void AlpacaOrderGateway::handle_submit(const HttpPtr &http, Call &call) {
    const auto body = json::parse(call.body, nullptr, false);
    if (!body.is_object()) {
        reply_error(http->response, bad_request("request body format is invalid"));
        return;
    }
    alp::NewOrder order;
    if (auto error = alp::parse_new_order(body, *venue_config_, order)) {
        reply_error(http->response, *error);
        return;
    }
    if (!order.client_order_id.empty() && by_client_id_.contains(client_key(call.user, order.client_order_id))) {
        reply_error(http->response, alp::unprocessable("client_order_id must be unique"));
        return;
    }
    submit(http, call.user, order, [this, http](const OrderResponse *report) { reply_order(http, report); });
}

void AlpacaOrderGateway::handle_replace(const HttpPtr &http, Call &call) {
    const Order *order = owned_order(call.path, call.user);
    if (order == nullptr) {
        reply_error(http->response, alp::not_found("order not found"));
        return;
    }
    if (!alp::is_open(order->status)) {
        reply_error(http->response, not_open(*order));
        return;
    }
    const auto body = json::parse(call.body, nullptr, false);
    if (!body.is_object()) {
        reply_error(http->response, bad_request("request body format is invalid"));
        return;
    }
    const auto *asset = venue_config_->find(order->symbol.view());
    if (asset == nullptr) {
        reply_error(http->response, alp::unprocessable("asset not found"));
        return;
    }
    qty_t qty = 0;
    price_t price = NULL_PRICE;
    if (auto error = alp::parse_replace(body, *order, *asset, qty, price)) {
        reply_error(http->response, *error);
        return;
    }

    const uint64_t tag = alp::make_tag(++next_sequence_, alp::RequestKind::REPLACE);
    await(http, tag, OrderStatus::PENDING_REPLACE, [this, http](const OrderResponse *report) { reply_order(http, report); });

    const auto index = request_queue_.reserve();
    auto *request = request_queue_[index];
    request->time_stamp = utils::get_current_time_ns();
    request->request_tag = tag;
    request->msg_type = MessageType::ORDER_REPLACE_REQUEST;
    utils::copy_wire_field(request->symbol, order->symbol.view());
    request->modify_order = ModifyOrderMessage{};
    utils::copy_wire_field(request->modify_order.user_id, call.user);
    utils::copy_wire_field(request->modify_order.order_id, order->order_id.view());
    request->modify_order.new_price = price;
    request->modify_order.new_qty = qty;
    request_queue_.publish(index);
}

void AlpacaOrderGateway::handle_cancel(const HttpPtr &http, Call &call) {
    const Order *order = owned_order(call.path, call.user);
    if (order == nullptr) {
        reply_error(http->response, alp::not_found("order not found"));
        return;
    }
    if (!alp::is_open(order->status)) {
        reply_error(http->response, not_open(*order));
        return;
    }
    cancel(http, *order, [this, http, id = order->order_id.str()](const OrderResponse *report) {
        if (report == nullptr) {
            reply_error(http->response, timed_out());
        } else if (report->response_type != MessageType::REJECT) {
            reply(http->response, 204, {});
        } else if (const Order *done = orders_.find(id); done != nullptr && !alp::is_open(done->status)) {
            reply_error(http->response, not_open(*done));   // it filled before the cancel arrived
        } else {
            reply_error(http->response, alp::reject_error(report->reject_reason));
        }
    });
}

void AlpacaOrderGateway::handle_cancel_all(const HttpPtr &http, Call &call) {
    const auto orders = open_orders(call.user);
    if (orders.empty()) {
        reply(http->response, 207, "[]");
        return;
    }
    auto batch = std::make_shared<Batch>(orders.size());
    for (size_t i = 0; i < orders.size(); ++i) {
        cancel(http, *orders[i], [this, http, batch, i, id = orders[i]->order_id.str()](const OrderResponse *report) {
            int status = 200;
            if (report == nullptr) {
                status = timed_out().http;
            } else if (report->response_type == MessageType::REJECT) {
                status = alp::reject_error(report->reject_reason).http;
            }
            batch->results[i] = sdk::cancel_order_result{id, static_cast<uint32_t>(status)};
            if (--batch->remaining == 0) {
                reply(http->response, 207, alp::dump_json(batch->results));
            }
        });
    }
}

void AlpacaOrderGateway::handle_list_orders(const HttpPtr &http, Call &call) {
    auto *res = http->response;
    const auto status = call.param("status");
    if (!status.empty() && status != "open" && status != "closed" && status != "all") {
        reply_error(res, alp::unprocessable("invalid status"));
        return;
    }
    int limit = DEFAULT_LIMIT;
    if (const auto text = call.param("limit"); !text.empty() && (!parse_int(text, limit) || limit <= 0)) {
        reply_error(res, alp::unprocessable("invalid limit"));
        return;
    }
    limit = std::min(limit, MAX_LIMIT);
    const auto direction = call.param("direction");
    if (!direction.empty() && direction != "asc" && direction != "desc") {
        reply_error(res, alp::unprocessable("invalid direction"));
        return;
    }
    const auto side = call.param("side");
    if (!side.empty() && side != "buy" && side != "sell") {
        reply_error(res, alp::unprocessable("invalid side"));
        return;
    }
    std::optional<uint64_t> after;
    std::optional<uint64_t> until;
    try {
        if (const auto text = call.param("after"); !text.empty()) {
            after = utils::parse_utc_time_ns(std::string(text));
        }
        if (const auto text = call.param("until"); !text.empty()) {
            until = utils::parse_utc_time_ns(std::string(text));
        }
    } catch (const std::exception &) {
        reply_error(res, alp::unprocessable("invalid timestamp"));
        return;
    }
    std::vector<std::string> symbols;
    for (auto text = call.param("symbols"); !text.empty();) {
        const auto comma = text.find(',');
        const auto piece = text.substr(0, comma);
        const auto *asset = venue_config_->find(piece);
        symbols.emplace_back(asset != nullptr ? std::string_view(asset->symbol) : piece);
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
    }

    auto orders = orders_.orders_of(call.user);   // newest first
    if (direction == "asc") {
        std::reverse(orders.begin(), orders.end());
    }
    const bool want_open = status.empty() || status == "open";
    const bool want_closed = status == "closed";
    json out = json::array();
    for (const Order *order : orders) {
        if (out.size() >= static_cast<size_t>(limit)) {
            break;
        }
        const bool open = alp::is_open(order->status);
        if ((want_open && !open) || (want_closed && open) || (after && order->created_time <= *after) ||
            (until && order->created_time >= *until)) {
            continue;
        }
        const auto symbol = order->symbol.view();
        if ((!symbols.empty() && std::find(symbols.begin(), symbols.end(), symbol) == symbols.end()) ||
            (!side.empty() && to_string_view(alp::to_alpaca(order->side)) != side)) {
            continue;
        }
        out.push_back(order_json(*order, *venue_config_));
    }
    reply(res, 200, alp::dump_json(out));
}

void AlpacaOrderGateway::handle_get_order(const HttpPtr &http, Call &call) {
    const Order *order = owned_order(call.path, call.user);
    if (order == nullptr) {
        reply_error(http->response, alp::not_found("order not found"));
        return;
    }
    reply(http->response, 200, alp::dump_json(order_json(*order, *venue_config_)));
}

void AlpacaOrderGateway::handle_get_by_client_id(const HttpPtr &http, Call &call) {
    auto it = by_client_id_.find(client_key(call.user, call.param("client_order_id")));
    const Order *order = it == by_client_id_.end() ? nullptr : owned_order(it->second, call.user);
    if (order == nullptr) {
        reply_error(http->response, alp::not_found("order not found"));
        return;
    }
    reply(http->response, 200, alp::dump_json(order_json(*order, *venue_config_)));
}

// ---------------------------------------------------------------------------------------------
// Positions
// ---------------------------------------------------------------------------------------------

void AlpacaOrderGateway::handle_list_positions(const HttpPtr &http, Call &call) {
    reply(http->response, 200, alp::dump_json(accounts_.to_alpaca_positions(call.user, *venue_config_)));
}

void AlpacaOrderGateway::handle_get_position(const HttpPtr &http, Call &call) {
    const auto *asset = find_asset(call.path);
    const auto *position = asset != nullptr ? accounts_.position(call.user, asset->symbol) : nullptr;
    if (position == nullptr) {
        reply_error(http->response, alp::not_found("position does not exist"));
        return;
    }
    reply(http->response, 200, alp::dump_json(accounts_.to_alpaca_position(asset->symbol, *position, *venue_config_)));
}

namespace {

/// A market order taking `qty` off a position of `position` (signed).
alp::NewOrder closing_order(const alp::Asset &asset, qty_t position, qty_t qty) {
    alp::NewOrder order;
    order.asset = &asset;
    order.side = position > 0 ? Side::SELL : Side::BUY;
    order.type = OrderType::MARKET;
    order.tif = asset.is_crypto() ? TimeInForce::GOOD_TILL_CANCEL : TimeInForce::DAY;
    order.qty = qty;
    return order;
}

}   // namespace

void AlpacaOrderGateway::handle_close_position(const HttpPtr &http, Call &call) {
    auto *res = http->response;
    const auto *asset = find_asset(call.path);
    const auto *position = asset != nullptr ? accounts_.position(call.user, asset->symbol) : nullptr;
    if (position == nullptr) {
        reply_error(res, alp::not_found("position does not exist"));
        return;
    }
    const qty_t held = position->qty < 0 ? -position->qty : position->qty;
    const auto qty_text = call.param("qty");
    const auto percentage_text = call.param("percentage");
    qty_t qty = held;
    if (!qty_text.empty() && !percentage_text.empty()) {
        reply_error(res, alp::unprocessable("only one of qty or percentage may be specified"));
        return;
    }
    if (!qty_text.empty()) {
        if (!alp::parse_fixed(qty_text, qty) || qty <= 0) {
            reply_error(res, alp::unprocessable("invalid qty"));
            return;
        }
        if (qty > held) {
            reply_error(res, {403, 40310000, std::format("insufficient qty available for order (requested: {}, available: {})",
                                                         to_qty_string(qty), to_qty_string(held))});
            return;
        }
    } else if (!percentage_text.empty()) {
        int64_t percentage = 0;
        if (!alp::parse_fixed(percentage_text, percentage) || percentage <= 0 ||
            percentage > 100LL * DOUBLE_MULTIPLIER) {
            reply_error(res, alp::unprocessable("invalid percentage"));
            return;
        }
        // In double: held x percentage at 1e8 scale each overflows int64.
        qty = static_cast<qty_t>(static_cast<double>(held) * (static_cast<double>(percentage) / (100.0 * DOUBLE_MULTIPLIER)));
        const qty_t step = asset->min_trade_increment > 0 ? asset->min_trade_increment
                         : asset->fractionable            ? 1
                                                          : DOUBLE_MULTIPLIER;
        qty -= qty % step;
        if (qty <= 0) {
            reply_error(res, alp::unprocessable("percentage leaves nothing to close"));
            return;
        }
    }
    submit(http, call.user, closing_order(*asset, position->qty, qty),
           [this, http](const OrderResponse *report) { reply_order(http, report); });
}

void AlpacaOrderGateway::handle_close_all(const HttpPtr &http, Call &call) {
    if (call.param("cancel_orders") != "true") {
        close_positions(http, call.user);
        return;
    }
    // Cancel first: a closing order crossing the user's own resting order would be refused as a
    // wash trade.
    const auto orders = open_orders(call.user);
    if (orders.empty()) {
        close_positions(http, call.user);
        return;
    }
    auto remaining = std::make_shared<size_t>(orders.size());
    for (const Order *order : orders) {
        cancel(http, *order, [this, http, remaining, user = call.user](const OrderResponse *) {
            if (--*remaining == 0) {
                close_positions(http, user);
            }
        });
    }
}

void AlpacaOrderGateway::close_positions(const HttpPtr &http, const std::string &user) {
    std::vector<std::pair<const alp::Asset *, qty_t>> closing;
    if (const auto *positions = accounts_.positions_of(user)) {
        for (const auto &[symbol, position] : *positions) {
            if (const auto *asset = venue_config_->find(symbol)) {
                closing.emplace_back(asset, position.qty);
            }
        }
    }
    if (closing.empty()) {
        reply(http->response, 207, "[]");
        return;
    }
    auto batch = std::make_shared<Batch>(closing.size());
    for (size_t i = 0; i < closing.size(); ++i) {
        const auto [asset, held] = closing[i];
        submit(http, user, closing_order(*asset, held, held < 0 ? -held : held),
               [this, http, batch, i, symbol = asset->symbol](const OrderResponse *report) {
                   auto outcome = order_outcome(report);
                   if (auto *order = std::get_if<sdk::order>(&outcome)) {
                       batch->results[i] = sdk::close_position_result{symbol, 200, std::move(*order)};
                   } else {
                       // Alpaca sends the refusal as the body, which the SDK's result leaves out.
                       const auto &error = std::get<alp::Error>(outcome);
                       batch->results[i] = sdk::close_position_result{symbol, static_cast<uint32_t>(error.http), {}};
                       batch->results[i]["body"] = alp::error_json(error);
                   }
                   if (--batch->remaining == 0) {
                       reply(http->response, 207, alp::dump_json(batch->results));
                   }
               });
    }
}

// ---------------------------------------------------------------------------------------------
// Account and reference data
// ---------------------------------------------------------------------------------------------

void AlpacaOrderGateway::handle_account(const HttpPtr &http, Call &call) {
    reply(http->response, 200,
          alp::dump_json(accounts_.to_alpaca_account(call.user, *venue_config_, created_ns_, utils::get_current_time_ns())));
}

void AlpacaOrderGateway::handle_list_assets(const HttpPtr &http, Call &call) {
    // Every configured asset is active.
    const auto status = call.param("status");
    const auto asset_class = call.param("asset_class");
    json out = json::array();
    if (status.empty() || status == "active") {
        for (const auto &asset : venue_config_->assets) {
            if (asset_class.empty() || to_string_view(asset.asset_class) == asset_class) {
                out.push_back(asset.to_alpaca());
            }
        }
    }
    reply(http->response, 200, alp::dump_json(out));
}

void AlpacaOrderGateway::handle_get_asset(const HttpPtr &http, Call &call) {
    const auto *asset = find_asset(call.path);
    if (asset == nullptr) {
        reply_error(http->response, alp::not_found("asset not found"));
        return;
    }
    reply(http->response, 200, alp::dump_json(asset->to_alpaca()));
}

void AlpacaOrderGateway::handle_clock(const HttpPtr &http, Call &) {
    reply(http->response, 200,
          alp::dump_json(alp::market_clock_at(utils::get_current_time_ns(), venue_config_->clock_is_open)));
}

void AlpacaOrderGateway::handle_calendar(const HttpPtr &http, Call &call) {
    const auto start = call.param("start");
    const auto rows = alp::calendar_days(utils::get_current_time_ns(), start, call.param("end"));
    if (!rows) {
        reply_error(http->response, alp::unprocessable("invalid date range"));
        return;
    }
    reply(http->response, 200, alp::dump_json(*rows));
}

// ---------------------------------------------------------------------------------------------
// Trade stream
// ---------------------------------------------------------------------------------------------

void AlpacaOrderGateway::unlisten(wsT *ws) {
    auto *data = ws->getUserData();
    if (!data->listening) {
        return;
    }
    data->listening = false;
    if (auto it = listeners_.find(data->user_id); it != listeners_.end()) {
        it->second.erase(ws);
        if (it->second.empty()) {
            listeners_.erase(it);
        }
    }
}

void AlpacaOrderGateway::handle_stream_message(wsT *ws, std::string_view message) {
    auto *data = ws->getUserData();
    try {
        const auto msg = json::parse(message, nullptr, false);
        if (!msg.is_object()) {
            ws->send(R"({"stream":"error","data":{"error_message":"invalid syntax"}})", uWS::OpCode::TEXT);
            return;
        }
        const auto action = msg.value("action", std::string());
        const auto payload = msg.find("data");
        const bool has_payload = payload != msg.end() && payload->is_object();

        if (action == "auth" || action == "authenticate") {
            auto key = msg.value("key", std::string());
            auto secret = msg.value("secret", std::string());
            if (has_payload) {   // the older {"action":"authenticate","data":{key_id,secret_key}}
                key = payload->value("key_id", key);
                secret = payload->value("secret_key", secret);
            }
            if (key.size() > MAX_KEY_ID || !venue_config_->authorized(key, secret)) {
                ws->send(UNAUTHORIZED, uWS::OpCode::TEXT);
                return;
            }
            const bool listening = data->listening;
            unlisten(ws);   // a new key moves the listener to its user
            data->user_id = std::move(key);
            if (listening) {
                data->listening = true;
                listeners_[data->user_id].insert(ws);
            }
            ws->send(AUTHORIZED, uWS::OpCode::TEXT);
            return;
        }
        if (action == "listen") {
            if (data->user_id.empty()) {
                ws->send(LISTEN_UNAUTHORIZED, uWS::OpCode::TEXT);
                return;
            }
            bool want = false;
            if (has_payload) {
                if (auto streams = payload->find("streams"); streams != payload->end() && streams->is_array()) {
                    for (const auto &stream : *streams) {
                        want = want || (stream.is_string() && stream.get_ref<const std::string &>() == "trade_updates");
                    }
                }
            }
            if (want && !data->listening) {
                data->listening = true;
                listeners_[data->user_id].insert(ws);
            } else if (!want) {
                unlisten(ws);
            }
            ws->send(want ? LISTENING : NOT_LISTENING, uWS::OpCode::TEXT);
            return;
        }
        ws->send(R"({"stream":"error","data":{"error_message":"unknown action"}})", uWS::OpCode::TEXT);
    } catch (const json::exception &) {
        ws->send(R"({"stream":"error","data":{"error_message":"invalid syntax"}})", uWS::OpCode::TEXT);
    }
}
