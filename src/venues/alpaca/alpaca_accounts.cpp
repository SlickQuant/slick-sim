#include "alpaca_accounts.hpp"
#include <cmath>
#include <cstring>
#include <format>

namespace slick::sim::alpaca {

namespace {

/// Dollar amounts to the cent, as Alpaca reports them. The SDK writes -0 as 0.
double cents(double value) {
    return std::round(value * 100) / 100;
}

/// A price on the 1e-8 grid the engine trades on.
double on_grid(double price) {
    return to_price_double(to_price_t(price));
}

std::string_view view_of(const char *field, size_t size) {
    return std::string_view(field, strnlen(field, size));
}

}   // namespace

bool Accounts::apply(const OrderResponse &response) {
    if (response.exec_type != ExecType::TRADE || response.last_qty <= 0) {
        return false;
    }
    const std::string user(view_of(response.user_id, sizeof(response.user_id)));
    const std::string symbol(view_of(response.symbol, sizeof(response.symbol)));
    const double price = to_price_double(response.last_fill_price);
    last_price_[symbol] = price;

    auto [book_it, created] = books_.try_emplace(user);
    Book &book = book_it->second;
    if (created) {
        book.cash = initial_cash_;
    }

    const qty_t delta = response.side == Side::SELL ? -response.last_qty : response.last_qty;
    book.cash -= to_qty_double(delta) * price;

    Position &position = book.positions[symbol];
    const qty_t before = position.qty;
    const qty_t after = before + delta;
    if (before == 0 || (before > 0) == (delta > 0)) {
        // Opening or adding: the average blends in the new fill.
        position.avg_entry_price = (position.avg_entry_price * to_qty_double(before) + price * to_qty_double(delta))
                                 / to_qty_double(after);
    } else if ((before > 0) != (after > 0) && after != 0) {
        // Through zero: what is left opened at this fill.
        position.avg_entry_price = price;
    }
    position.qty = after;
    if (after == 0) {
        book.positions.erase(symbol);
    }
    return true;
}

const Accounts::Position *Accounts::position(std::string_view user_id, std::string_view symbol) const {
    auto book = books_.find(std::string(user_id));
    if (book == books_.end()) {
        return nullptr;
    }
    auto it = book->second.positions.find(symbol);
    return it == book->second.positions.end() ? nullptr : &it->second;
}

qty_t Accounts::position_qty(std::string_view user_id, std::string_view symbol) const {
    const auto *found = position(user_id, symbol);
    return found ? found->qty : 0;
}

double Accounts::cash(std::string_view user_id) const {
    auto book = books_.find(std::string(user_id));
    return book == books_.end() ? initial_cash_ : book->second.cash;
}

double Accounts::last_price(std::string_view symbol) const {
    auto it = last_price_.find(std::string(symbol));
    return it == last_price_.end() ? 0.0 : it->second;
}

const std::map<std::string, Accounts::Position, std::less<>> *Accounts::positions_of(std::string_view user_id) const {
    auto book = books_.find(std::string(user_id));
    return book == books_.end() ? nullptr : &book->second.positions;
}

sdk::position Accounts::to_alpaca_position(std::string_view symbol, const Position &position,
                                           const VenueConfig &config) const {
    const Asset *asset = config.find(symbol);
    const double qty = to_qty_double(position.qty);
    const double current = last_price(symbol) > 0 ? last_price(symbol) : position.avg_entry_price;
    const double cost_basis = qty * position.avg_entry_price;
    const double market_value = qty * current;
    const double unrealized = market_value - cost_basis;
    sdk::position out;
    out.asset_id = asset ? asset->id : stable_uuid(symbol);
    out.symbol = symbol;
    out.exchange = asset ? asset->exchange : sdk::asset_exchange::nasdaq;
    out.asset_class = asset ? asset->asset_class : sdk::asset_class::us_equity;
    out.asset_marginable = asset ? asset->marginable : false;
    out.qty = qty;
    out.qty_available = qty;
    out.avg_entry_price = on_grid(position.avg_entry_price);
    out.side = position.qty < 0 ? sdk::position_side::short_ : sdk::position_side::long_;
    out.market_value = cents(market_value);
    out.cost_basis = cents(cost_basis);
    out.unrealized_pl = cents(unrealized);
    out.unrealized_intraday_pl = out.unrealized_pl;
    // Every digit, as Alpaca sends a ratio.
    out.unrealized_plpc = cost_basis != 0 ? unrealized / std::abs(cost_basis) : 0.0;
    out.unrealized_intraday_plpc = out.unrealized_plpc;
    out.current_price = on_grid(current);
    out.lastday_price = out.current_price;
    return out;
}

std::vector<sdk::position> Accounts::to_alpaca_positions(std::string_view user_id, const VenueConfig &config) const {
    std::vector<sdk::position> out;
    if (const auto *positions = positions_of(user_id)) {
        out.reserve(positions->size());
        for (const auto &[symbol, position] : *positions) {
            out.push_back(to_alpaca_position(symbol, position, config));
        }
    }
    return out;
}

sdk::account Accounts::to_alpaca_account(std::string_view user_id, const VenueConfig &config,
                                         uint64_t created_ns, uint64_t now_ns) const {
    double long_value = 0;
    double short_value = 0;
    if (const auto *positions = positions_of(user_id)) {
        for (const auto &[symbol, position] : *positions) {
            const double current = last_price(symbol) > 0 ? last_price(symbol) : position.avg_entry_price;
            const double value = to_qty_double(position.qty) * current;
            (value >= 0 ? long_value : short_value) += value;
        }
    }
    const double cash_now = cents(cash(user_id));
    const double equity = cents(cash(user_id) + long_value + short_value);
    sdk::account out;
    out.id = stable_uuid(std::string("account:") + std::string(user_id));
    out.account_number = std::format("PA{:010}", std::hash<std::string_view>{}(user_id) % 10'000'000'000ull);
    out.status = sdk::account_status::active;
    out.crypto_status = sdk::account_status::active;
    out.currency = "USD";
    out.cash = cash_now;
    out.buying_power = cash_now;
    out.regt_buying_power = cash_now;
    out.effective_buying_power = cash_now;
    out.non_marginable_buying_power = cash_now;
    out.options_buying_power = cash_now;
    out.portfolio_value = equity;
    out.equity = equity;
    out.last_equity = cents(config.initial_cash);
    out.long_market_value = cents(long_value);
    out.short_market_value = cents(short_value);
    out.position_market_value = cents(long_value - short_value);
    out.multiplier = 1;
    out.shorting_enabled = true;
    out.options_approved_level = sdk::options_approved_level::disabled;
    out.options_trading_level = sdk::options_approved_level::disabled;
    out.created_at = created_ns;
    out.balance_asof = now_ns;
    return out;
}

}   // namespace slick::sim::alpaca
