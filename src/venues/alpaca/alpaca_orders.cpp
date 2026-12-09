#include "alpaca_orders.hpp"
#include <format>

namespace slick::sim::alpaca {

namespace {

constexpr size_t MAX_CLIENT_ORDER_ID = sizeof(AddOrderMessage::client_order_id) - 1;
/// From here a qty or price overflows the engine's 1e-8 fixed point.
constexpr double MAX_DECIMAL = 9e10;

/// A decimal on the engine's 1e-8 grid, read from the body itself: the SDK's double keeps what
/// std::stod reads, so "2shares" would be 2. A string must be a whole plain decimal, and a JSON
/// number must land back on itself on the grid. Unset when the body left it out.
std::optional<Error> fixed_field(const json &body, const char *key, std::optional<int64_t> &out) {
    out.reset();
    const auto it = body.find(key);
    if (it == body.end() || it->is_null()) {
        return std::nullopt;
    }
    int64_t fixed = 0;
    if (it->is_string()) {
        const std::string_view text = it->get_ref<const std::string &>();
        const bool negative = text.starts_with('-');
        if (!parse_fixed(negative ? text.substr(1) : text, fixed)) {
            return unprocessable(std::format("invalid {}", key));
        }
        if (negative) {
            fixed = 0;
        }
    } else if (it->is_number()) {
        const double value = it->get<double>();
        if (value > 0) {
            fixed = value < MAX_DECIMAL ? to_qty_t(value) : 0;
            if (to_qty_double(fixed) != value) {
                return unprocessable(std::format("invalid {}", key));
            }
        }
    } else {
        return unprocessable(std::format("invalid {}", key));
    }
    if (fixed <= 0) {
        return unprocessable(std::format("{} must be > 0", key));
    }
    out = fixed;
    return std::nullopt;
}

/// The error for a field the SDK read as `unknown`: left out, or a value Alpaca does not have.
Error unknown_value(const json &body, const char *key) {
    const auto it = body.find(key);
    if (it == body.end() || it->is_null()) {
        return unprocessable(std::format("{} is required", key));
    }
    return unprocessable(std::format("invalid {} {}", key, it->is_string() ? it->get<std::string>() : dump_json(*it)));
}

Error unsupported(std::string_view what, std::string_view value) {
    return unprocessable(std::format("{} {} is not supported by the simulator", what, value));
}

/// Alpaca takes fractional equity orders as DAY only, on submit and on replace.
std::optional<Error> check_fractional_tif(const Asset &asset, qty_t qty, TimeInForce tif) {
    if (!asset.is_crypto() && qty % DOUBLE_MULTIPLIER != 0 && tif != TimeInForce::DAY) {
        return unprocessable("fractional orders must be DAY orders");
    }
    return std::nullopt;
}

/// The SDK's reading of a body. It never throws on a field: a value it cannot read is left
/// unset, or `unknown` for an enum.
template <typename Request>
std::optional<Error> read_body(const json &body, Request &out) {
    if (!body.is_object()) {
        return unprocessable("request body must be an object");
    }
    try {
        out = body.get<Request>();
    } catch (const json::exception &) {
        return unprocessable("request body format is invalid");
    }
    return std::nullopt;
}

}   // namespace

Error unauthorized() { return {401, 40110000, "request is not authorized"}; }
Error not_found(std::string message) { return {404, 40410000, std::move(message)}; }
Error unprocessable(std::string message) { return {422, 42210000, std::move(message)}; }

std::string_view status_line(int http) noexcept {
    switch (http) {
    case 200: return "200 OK";
    case 204: return "204 No Content";
    case 207: return "207 Multi-Status";
    case 400: return "400 Bad Request";
    case 401: return "401 Unauthorized";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 408: return "408 Request Timeout";
    default: return "422 Unprocessable Entity";
    }
}

json error_json(const Error &error) {
    return {{"code", error.code}, {"message", error.message}};
}

std::string error_body(const Error &error) {
    return dump_json(error_json(error));
}

Error reject_error(OrdRejectReason reason) {
    switch (reason) {
    case OrdRejectReason::SMP:
        return {403, 40310000, "potential wash trade detected. use complex orders"};
    case OrdRejectReason::UNKNOWN_ORDER:
        return not_found("order not found");
    case OrdRejectReason::UNKNOWN_CONTRACT:
        return unprocessable("asset not found");
    case OrdRejectReason::CLIENT_ORDER_ID_ALREADY_EXISTS:
        return unprocessable("client_order_id must be unique");
    case OrdRejectReason::MARKET_CLOSED:
    case OrdRejectReason::MARKET_HALTED:
        return {403, 40310000, "market is not open for trading"};
    default:
        return unprocessable(std::format("order rejected: {}", to_string(reason)));
    }
}

std::optional<Error> check_increments(const Asset &asset, qty_t qty, price_t price) {
    if (!asset.fractionable && qty % DOUBLE_MULTIPLIER != 0) {
        return unprocessable(std::format("asset {} is not fractionable", asset.symbol));
    }
    if (asset.min_order_size > 0 && qty < asset.min_order_size) {
        return unprocessable(std::format("qty must be >= {}", to_qty_string(asset.min_order_size)));
    }
    if (asset.min_trade_increment > 0 && qty % asset.min_trade_increment != 0) {
        return unprocessable(std::format("qty must be a multiple of {}", to_qty_string(asset.min_trade_increment)));
    }
    if (price != NULL_PRICE && price % asset.tick_for(price) != 0) {
        if (asset.price_increment > 0) {
            return unprocessable(std::format("limit_price must be a multiple of {}", to_price_string(asset.price_increment)));
        }
        return unprocessable(std::format(
            "invalid limit_price {}. sub-penny increment does not fulfill minimum pricing criteria", to_price_string(price)));
    }
    return std::nullopt;
}

std::optional<Error> parse_new_order(const json &body, const VenueConfig &config, NewOrder &out) {
    sdk::order_request request;
    if (auto error = read_body(body, request)) {
        return error;
    }
    if (request.symbol.empty()) {
        return unprocessable("symbol is required");
    }
    out.asset = config.find(request.symbol);
    if (out.asset == nullptr) {
        return unprocessable(std::format("asset \"{}\" not found", request.symbol));
    }
    const Asset &asset = *out.asset;
    if (!asset.tradable) {
        return unprocessable(std::format("asset {} is not tradable", asset.symbol));
    }

    switch (request.side) {
    case sdk::order_side::buy: out.side = Side::BUY; break;
    case sdk::order_side::sell: out.side = Side::SELL; break;
    default: return unknown_value(body, "side");
    }

    switch (request.type) {
    case sdk::order_type::market: out.type = OrderType::MARKET; break;
    case sdk::order_type::limit: out.type = OrderType::LIMIT; break;
    case sdk::order_type::unknown: return unknown_value(body, "type");
    default: return unsupported("order type", sdk::to_string_view(request.type));
    }

    if (request.order_class && *request.order_class != sdk::order_class::simple) {
        if (*request.order_class == sdk::order_class::unknown) {
            return unknown_value(body, "order_class");
        }
        return unsupported("order_class", sdk::to_string_view(*request.order_class));
    }

    switch (request.time_in_force) {
    case sdk::time_in_force::day: out.tif = TimeInForce::DAY; break;
    case sdk::time_in_force::gtc: out.tif = TimeInForce::GOOD_TILL_CANCEL; break;
    case sdk::time_in_force::ioc: out.tif = TimeInForce::IMMEDIATE_OR_CANCEL; break;
    case sdk::time_in_force::fok: out.tif = TimeInForce::FILL_OR_KILL; break;
    case sdk::time_in_force::unknown: return unknown_value(body, "time_in_force");
    default: return unsupported("time_in_force", sdk::to_string_view(request.time_in_force));
    }
    if (asset.is_crypto() && out.tif != TimeInForce::GOOD_TILL_CANCEL && out.tif != TimeInForce::IMMEDIATE_OR_CANCEL) {
        return unprocessable("invalid crypto time_in_force");
    }

    if (request.notional) {
        return unprocessable("notional orders are not supported by the simulator");
    }
    std::optional<int64_t> qty;
    if (auto error = fixed_field(body, "qty", qty)) {
        return error;
    }
    if (!qty) {
        return unprocessable("qty is required");
    }
    out.qty = *qty;
    if (auto error = check_fractional_tif(asset, out.qty, out.tif)) {
        return error;
    }

    std::optional<int64_t> limit_price;
    if (auto error = fixed_field(body, "limit_price", limit_price)) {
        return error;
    }
    if (out.type == OrderType::LIMIT) {
        if (!limit_price) {
            return unprocessable("limit_price is required for limit orders");
        }
        out.limit_price = *limit_price;
    } else {
        if (limit_price) {
            return unprocessable("limit_price is not allowed for market orders");
        }
        out.limit_price = NULL_PRICE;
    }

    out.client_order_id = request.client_order_id.value_or(std::string());
    if (out.client_order_id.size() > MAX_CLIENT_ORDER_ID) {
        return unprocessable(std::format("client_order_id must be no more than {} characters", MAX_CLIENT_ORDER_ID));
    }
    return check_increments(asset, out.qty, out.limit_price);
}

std::optional<Error> parse_replace(const json &body, const Order &order, const Asset &asset, qty_t &qty, price_t &price) {
    sdk::replace_order_request request;
    if (auto error = read_body(body, request)) {
        return error;
    }
    if (request.stop_price || request.trail) {
        return unprocessable("stop and trailing orders are not supported by the simulator");
    }
    if (request.client_order_id) {
        return unprocessable("the simulator keeps an order's client_order_id on replace");
    }
    if (request.time_in_force && *request.time_in_force != to_alpaca(order.time_in_force)) {
        return unprocessable("the simulator keeps an order's time_in_force on replace");
    }

    std::optional<int64_t> new_qty;
    if (auto error = fixed_field(body, "qty", new_qty)) {
        return error;
    }
    std::optional<int64_t> new_price;
    if (auto error = fixed_field(body, "limit_price", new_price)) {
        return error;
    }
    if (new_price && order.type != OrderType::LIMIT) {
        return unprocessable("limit_price can only be replaced on a limit order");
    }
    qty = new_qty.value_or(order.quantity);
    price = new_price.value_or(order.price);
    if (qty <= order.cum_quantity) {
        return unprocessable("qty must be greater than the filled qty");
    }
    if (auto error = check_fractional_tif(asset, qty, order.time_in_force)) {
        return error;
    }
    return check_increments(asset, qty, price);
}

sdk::order_side to_alpaca(Side side) noexcept { return side == Side::SELL ? sdk::order_side::sell : sdk::order_side::buy; }

sdk::order_type to_alpaca(OrderType type) noexcept {
    switch (type) {
    case OrderType::MARKET: return sdk::order_type::market;
    case OrderType::STOP: return sdk::order_type::stop;
    case OrderType::STOP_LIMIT: return sdk::order_type::stop_limit;
    default: return sdk::order_type::limit;
    }
}

sdk::time_in_force to_alpaca(TimeInForce tif) noexcept {
    switch (tif) {
    case TimeInForce::GOOD_TILL_CANCEL: return sdk::time_in_force::gtc;
    case TimeInForce::IMMEDIATE_OR_CANCEL: return sdk::time_in_force::ioc;
    case TimeInForce::FILL_OR_KILL: return sdk::time_in_force::fok;
    case TimeInForce::AT_THE_OPENING: return sdk::time_in_force::opg;
    default: return sdk::time_in_force::day;
    }
}

sdk::order_status to_alpaca_status(OrderStatus status, qty_t cum_qty) noexcept {
    switch (status) {
    case OrderStatus::NEW: return sdk::order_status::new_;
    case OrderStatus::PARTIALLY_FILLED: return sdk::order_status::partially_filled;
    case OrderStatus::FILLED: return sdk::order_status::filled;
    case OrderStatus::DONE_FOR_DAY: return sdk::order_status::done_for_day;
    case OrderStatus::CANCELED: return sdk::order_status::canceled;
    case OrderStatus::REPLACED: return cum_qty > 0 ? sdk::order_status::partially_filled : sdk::order_status::new_;
    case OrderStatus::PENDING_CANCEL: return sdk::order_status::pending_cancel;
    case OrderStatus::STOPPED: return sdk::order_status::stopped;
    case OrderStatus::REJECTED: return sdk::order_status::rejected;
    case OrderStatus::SUSPENDED: return sdk::order_status::suspended;
    case OrderStatus::PENDING_NEW: return sdk::order_status::pending_new;
    case OrderStatus::CALCULATED: return sdk::order_status::calculated;
    case OrderStatus::EXPIRED: return sdk::order_status::expired;
    case OrderStatus::ACCEPTED_FOR_BIDDING: return sdk::order_status::accepted_for_bidding;
    case OrderStatus::PENDING_REPLACE: return sdk::order_status::pending_replace;
    }
    return sdk::order_status::new_;
}

bool is_open(OrderStatus status) noexcept {
    switch (status) {
    case OrderStatus::FILLED:
    case OrderStatus::CANCELED:
    case OrderStatus::EXPIRED:
    case OrderStatus::REJECTED:
    case OrderStatus::DONE_FOR_DAY:
        return false;
    default:
        return true;
    }
}

sdk::order to_alpaca_order(const Order &order, const Asset *asset) {
    const auto status = order.status;
    // 0 is no time: the SDK writes it as null.
    const auto at = [status](OrderStatus when, uint64_t ns) { return status == when ? ns : 0; };
    sdk::order out;
    out.id = order.order_id.view();
    out.client_order_id = order.client_order_id.view();
    out.symbol = order.symbol.view();
    if (asset != nullptr) {
        out.asset_id = asset->id;
    }
    out.asset_class = asset != nullptr ? asset->asset_class : sdk::asset_class::us_equity;
    out.side = to_alpaca(order.side);
    out.type = to_alpaca(order.type);
    out.order_class = sdk::order_class::simple;
    out.time_in_force = to_alpaca(order.time_in_force);
    out.status = to_alpaca_status(status, order.cum_quantity);

    out.qty = to_qty_double(order.quantity);
    out.filled_qty = to_qty_double(order.cum_quantity);
    if (order.cum_quantity > 0 && order.avg_fill_price != NULL_PRICE && order.avg_fill_price != 0) {
        out.filled_avg_price = to_price_double(order.avg_fill_price);
    }
    if (order.type != OrderType::MARKET && order.price != NULL_PRICE && order.price != 0) {
        out.limit_price = to_price_double(order.price);
    }

    out.created_at = order.created_time;
    out.submitted_at = order.created_time;
    out.updated_at = order.last_update_time;
    out.filled_at = at(OrderStatus::FILLED, order.last_fill_time.value_or(0));
    out.expired_at = at(OrderStatus::EXPIRED, order.last_update_time);
    out.canceled_at = at(OrderStatus::CANCELED, order.last_update_time);
    out.failed_at = at(OrderStatus::REJECTED, order.last_update_time);
    return out;
}

sdk::trade_update_event to_trade_update_event(const OrderResponse &response) noexcept {
    using event = sdk::trade_update_event;
    if (response.order_id[0] == '\0') {
        return event::unknown;
    }
    if (response.response_type == MessageType::REJECT) {
        switch (tag_kind(response.request_tag)) {
        case RequestKind::REPLACE: return event::order_replace_rejected;
        case RequestKind::CANCEL: return event::order_cancel_rejected;
        case RequestKind::NEW: return event::unknown;
        }
        return event::unknown;
    }
    switch (response.exec_type) {
    case ExecType::TRADE:
        return response.order_status == OrderStatus::FILLED ? event::fill : event::partial_fill;
    case ExecType::NEW:
        return response.order_status == OrderStatus::PENDING_NEW ? event::pending_new : event::new_order;
    case ExecType::CANCELED: return event::canceled;
    case ExecType::REPLACED: return event::replaced;
    case ExecType::PENDING_CANCEL: return event::pending_cancel;
    case ExecType::PENDING_REPLACE: return event::pending_replace;
    case ExecType::EXPIRED: return event::expired;
    case ExecType::REJECTED: return event::rejected;
    default: return event::unknown;
    }
}

std::string UuidGenerator::next() {
    const uint64_t a = engine_();
    const uint64_t b = engine_();
    return std::format("{:08x}-{:04x}-4{:03x}-{:04x}-{:012x}", a >> 32, (a >> 16) & 0xffff, a & 0xfff,
                       0x8000 | ((b >> 48) & 0x3fff), b & 0xffffffffffffull);
}

}   // namespace slick::sim::alpaca
