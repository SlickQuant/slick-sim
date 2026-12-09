#pragma once

#include "alpaca_config.hpp"
#include "alpaca_sdk.hpp"
#include <common/messages.hpp>
#include <common/order.hpp>
#include <nlohmann/json.hpp>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>

/// Alpaca trading API translation: request bodies in, alpaca-cpp orders and trade-update events
/// out. No I/O and no state, so every rule here is unit-testable.
namespace slick::sim::alpaca {

using json = nlohmann::json;

/// An error answered as `{"code":..,"message":..}`. Never 5xx: the SDK retries those, which
/// would submit an order twice.
struct Error {
    int http = 422;
    int code = 42210000;
    std::string message;
};

[[nodiscard]] Error unauthorized();
[[nodiscard]] Error not_found(std::string message);
[[nodiscard]] Error unprocessable(std::string message);
/// "422 Unprocessable Entity" and the like, for uWS writeStatus().
[[nodiscard]] std::string_view status_line(int http) noexcept;
[[nodiscard]] json error_json(const Error &error);
[[nodiscard]] std::string error_body(const Error &error);

/// The engine's reason for refusing a request, as the HTTP error Alpaca would give.
[[nodiscard]] Error reject_error(OrdRejectReason reason);

/// What a request is, carried in the low bits of its `request_tag` so every report it produces
/// says so: a cancel reject and a replace reject are otherwise the same REJECT report.
enum class RequestKind : uint8_t { NEW = 0, REPLACE = 1, CANCEL = 2 };

constexpr uint64_t make_tag(uint64_t sequence, RequestKind kind) noexcept {
    return (sequence << 2) | static_cast<uint64_t>(kind);
}
constexpr RequestKind tag_kind(uint64_t tag) noexcept { return static_cast<RequestKind>(tag & 3); }

/// A validated POST /v2/orders body.
struct NewOrder {
    const Asset *asset = nullptr;
    Side side = Side::BUY;
    OrderType type = OrderType::LIMIT;
    TimeInForce tif = TimeInForce::DAY;
    qty_t qty = 0;
    price_t limit_price = NULL_PRICE;
    std::string client_order_id;   ///< empty: the gateway generates one
};

/// Validates an order body, read as the SDK's order_request. On failure returns the error and
/// leaves `out` unspecified.
[[nodiscard]] std::optional<Error> parse_new_order(const json &body, const VenueConfig &config, NewOrder &out);

/// Validates a PATCH body against the order it amends. A field the body leaves out keeps the
/// order's current value.
[[nodiscard]] std::optional<Error> parse_replace(const json &body, const Order &order, const Asset &asset,
                                                 qty_t &qty, price_t &price);

/// Checks a size and a limit price against the asset's increments and minimum.
[[nodiscard]] std::optional<Error> check_increments(const Asset &asset, qty_t qty, price_t price);

[[nodiscard]] sdk::order_side to_alpaca(Side side) noexcept;
[[nodiscard]] sdk::order_type to_alpaca(OrderType type) noexcept;
[[nodiscard]] sdk::time_in_force to_alpaca(TimeInForce tif) noexcept;
/// The engine amends in place, so a replaced order is still working: it reads as new or
/// partially_filled, never as the terminal `replaced`.
[[nodiscard]] sdk::order_status to_alpaca_status(OrderStatus status, qty_t cum_qty) noexcept;
/// Whether `GET /v2/orders?status=open` lists it.
[[nodiscard]] bool is_open(OrderStatus status) noexcept;

/// An order as Alpaca reports it. `asset` may be null for an order on an unlisted symbol.
[[nodiscard]] sdk::order to_alpaca_order(const Order &order, const Asset *asset);

/// The trade_updates event a report becomes, or `unknown` for one that is not sent: a new-order
/// reject, already answered by the REST call, and reports Alpaca has no event for.
[[nodiscard]] sdk::trade_update_event to_trade_update_event(const OrderResponse &response) noexcept;

/// Random version-4 UUIDs for generated client order ids and execution ids.
class UuidGenerator {
public:
    UuidGenerator() : engine_(std::random_device{}()) {}
    std::string next();

private:
    std::mt19937_64 engine_;
};

/// nlohmann's dump() throws on invalid UTF-8, which client ids can carry.
[[nodiscard]] inline std::string dump_json(const json &value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

}   // namespace slick::sim::alpaca
