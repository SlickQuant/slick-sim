#pragma once

#include "alpaca_config.hpp"
#include "alpaca_sdk.hpp"
#include <common/messages.hpp>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slick::sim::alpaca {

/// Cash and positions per user, folded from the fills in the report stream. Money is held in
/// double: a fixed-point cost basis is qty x price at 1e16 scale and would overflow.
///
/// Gateway loop thread only, like OrderStore.
class Accounts {
public:
    struct Position {
        qty_t qty = 0;               ///< signed: negative is short
        double avg_entry_price = 0;
    };

    explicit Accounts(double initial_cash) : initial_cash_(initial_cash) {}

    /// Applies a TRADE report; anything else is ignored. Returns whether it was a fill.
    bool apply(const OrderResponse &response);

    /// The user's position in `symbol`, 0 when flat.
    [[nodiscard]] qty_t position_qty(std::string_view user_id, std::string_view symbol) const;
    [[nodiscard]] const Position *position(std::string_view user_id, std::string_view symbol) const;
    [[nodiscard]] double cash(std::string_view user_id) const;
    /// The last fill price on `symbol` across every user, or 0 before the first.
    [[nodiscard]] double last_price(std::string_view symbol) const;

    [[nodiscard]] sdk::account to_alpaca_account(std::string_view user_id, const VenueConfig &config,
                                                 uint64_t created_ns, uint64_t now_ns) const;
    [[nodiscard]] sdk::position to_alpaca_position(std::string_view symbol, const Position &position,
                                                   const VenueConfig &config) const;
    /// Every open position of the user, by symbol.
    [[nodiscard]] std::vector<sdk::position> to_alpaca_positions(std::string_view user_id, const VenueConfig &config) const;
    /// The user's open positions, for closing them all.
    [[nodiscard]] const std::map<std::string, Position, std::less<>> *positions_of(std::string_view user_id) const;

private:
    struct Book {
        double cash = 0;
        std::map<std::string, Position, std::less<>> positions;
    };

    double initial_cash_;
    std::unordered_map<std::string, Book> books_;
    std::unordered_map<std::string, double> last_price_;
};

}   // namespace slick::sim::alpaca
