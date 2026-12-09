#pragma once

#include "alpaca_sdk.hpp"
#include <common/types.hpp>
#include <nlohmann/json.hpp>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slick::sim::alpaca {

/// One tradable instrument from the venue's `assets` config.
struct Asset {
    std::string id;         ///< UUID, from config or derived from the symbol
    std::string symbol;     ///< "AAPL", "BTC/USD"
    std::string name;
    sdk::asset_exchange exchange = sdk::asset_exchange::nasdaq;
    sdk::asset_class asset_class = sdk::asset_class::us_equity;   ///< us_equity or crypto
    bool tradable = true;
    bool marginable = true;
    bool shortable = true;
    bool easy_to_borrow = true;
    bool fractionable = true;
    qty_t min_order_size = 0;        ///< 0: none
    qty_t min_trade_increment = 0;   ///< qty step, 0: none
    price_t price_increment = 0;     ///< 0: the equity sub-penny rule (0.01 at $1 and up, else 0.0001)

    [[nodiscard]] bool is_crypto() const noexcept { return asset_class == sdk::asset_class::crypto; }
    /// The tick a limit price must sit on.
    [[nodiscard]] price_t tick_for(price_t price) const noexcept;
    /// As `GET /v2/assets` lists it.
    [[nodiscard]] sdk::asset to_alpaca() const;
};

/// Venue-level config the gateway, publisher and exchange share. Built once before any thread
/// starts and never written again, so every thread reads it without synchronisation.
struct VenueConfig {
    std::vector<Asset> assets;
    /// key id -> secret. Empty accepts any non-empty key id with any secret.
    std::unordered_map<std::string, std::string> api_keys;
    double initial_cash = 100000.0;
    bool clock_is_open = true;

    /// By "BTC/USD" or "BTCUSD".
    [[nodiscard]] const Asset *find(std::string_view symbol) const;
    [[nodiscard]] bool authorized(std::string_view key_id, std::string_view secret) const;

    /// Reads `assets`, `api_keys`, `account.initial_cash` and `clock.is_open` from the venue's
    /// block. Throws std::runtime_error on a bad entry.
    static std::shared_ptr<const VenueConfig> from_json(const nlohmann::json &config);

private:
    std::unordered_map<std::string, size_t> by_symbol_;
};

/// A UUID-shaped id that is the same for the same seed on every run.
[[nodiscard]] std::string stable_uuid(std::string_view seed);

/// Parses a plain non-negative decimal ("10", "0.5", "123.45") into 1e-8 fixed point. False for
/// anything else, or for a nonzero digit past the 8th decimal place.
[[nodiscard]] bool parse_fixed(std::string_view text, int64_t &out) noexcept;

}   // namespace slick::sim::alpaca
