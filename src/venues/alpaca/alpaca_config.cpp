#include "alpaca_config.hpp"
#include <common/messages.hpp>
#include <algorithm>
#include <format>
#include <stdexcept>

namespace slick::sim::alpaca {

namespace {

uint64_t fnv1a(std::string_view text, uint64_t hash) noexcept {
    for (const char c : text) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 0x100000001b3ull;
    }
    return hash;
}

/// A decimal config value given as a string ("0.0001") or a number.
int64_t fixed_from_json(const nlohmann::json &entry, const char *key, const std::string &symbol) {
    if (!entry.contains(key)) {
        return 0;
    }
    const auto &value = entry[key];
    int64_t out = 0;
    if (value.is_string()) {
        if (parse_fixed(value.get_ref<const std::string &>(), out)) {
            return out;
        }
    } else if (value.is_number() && value.get<double>() >= 0) {
        return to_qty_t(value.get<double>());
    }
    throw std::runtime_error(std::format("alpaca asset {}: '{}' must be a non-negative decimal", symbol, key));
}

}   // namespace

price_t Asset::tick_for(price_t price) const noexcept {
    if (price_increment > 0) {
        return price_increment;
    }
    return price >= to_price_t(1.0) ? to_price_t(0.01) : to_price_t(0.0001);
}

sdk::asset Asset::to_alpaca() const {
    sdk::asset out;
    out.id = id;
    out.symbol = symbol;
    out.name = name;
    out.asset_class = asset_class;
    out.exchange = exchange;
    out.status = sdk::asset_status::active;
    out.tradable = tradable;
    out.marginable = marginable;
    out.shortable = shortable;
    out.easy_to_borrow = easy_to_borrow;
    out.fractionable = fractionable;
    // Alpaca's terms: 30% of a marginable stock, the whole price of anything else.
    const double margin = marginable ? 30. : 100.;
    out.maintenance_margin_requirement = margin;
    out.margin_requirement_long = margin;
    out.margin_requirement_short = margin;
    if (is_crypto()) {
        out.min_order_size = to_qty_double(min_order_size);
        out.min_trade_increment = to_qty_double(min_trade_increment);
        out.price_increment = to_price_double(price_increment);
    }
    return out;
}

const Asset *VenueConfig::find(std::string_view symbol) const {
    auto it = by_symbol_.find(std::string(symbol));
    return it == by_symbol_.end() ? nullptr : &assets[it->second];
}

bool VenueConfig::authorized(std::string_view key_id, std::string_view secret) const {
    if (key_id.empty()) {
        return false;
    }
    if (api_keys.empty()) {
        return true;
    }
    auto it = api_keys.find(std::string(key_id));
    return it != api_keys.end() && it->second == secret;
}

std::shared_ptr<const VenueConfig> VenueConfig::from_json(const nlohmann::json &config) {
    auto out = std::make_shared<VenueConfig>();

    const auto assets = config.value("assets", nlohmann::json::array());
    if (!assets.is_array()) {
        throw std::runtime_error("alpaca: 'assets' must be an array");
    }
    out->assets.reserve(assets.size());
    for (const auto &entry : assets) {
        Asset asset;
        asset.symbol = entry.value("symbol", std::string());
        // Market data is written without escaping, so a symbol is limited to characters JSON
        // never escapes.
        const bool plain = std::all_of(asset.symbol.begin(), asset.symbol.end(), [](char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '/' || c == '.' || c == '-' || c == '_';
        });
        if (asset.symbol.empty() || asset.symbol.size() >= sizeof(Request::symbol) || !plain) {
            throw std::runtime_error(std::format("alpaca: asset symbol '{}' must be 1 to {} letters, digits or /.-_",
                                                 asset.symbol, sizeof(Request::symbol) - 1));
        }
        const auto cls = entry.value("class", std::string(asset.symbol.find('/') != std::string::npos ? "crypto" : "us_equity"));
        asset.asset_class = sdk::to_asset_class(cls);
        if (asset.asset_class != sdk::asset_class::us_equity && !asset.is_crypto()) {
            throw std::runtime_error(std::format("alpaca asset {}: class '{}' must be us_equity or crypto", asset.symbol, cls));
        }
        const bool crypto = asset.is_crypto();
        asset.id = entry.value("id", stable_uuid(asset.symbol));
        asset.name = entry.value("name", asset.symbol);
        const auto exchange = entry.value("exchange", std::string(crypto ? "CRYPTO" : "NASDAQ"));
        asset.exchange = sdk::to_asset_exchange(exchange);
        if (asset.exchange == sdk::asset_exchange::unknown || asset.exchange == sdk::asset_exchange::empty) {
            throw std::runtime_error(std::format(
                "alpaca asset {}: exchange '{}' must be AMEX, ARCA, BATS, NYSE, NASDAQ, NYSEARCA, OTC or CRYPTO",
                asset.symbol, exchange));
        }
        asset.tradable = entry.value("tradable", true);
        asset.marginable = entry.value("marginable", !crypto);
        asset.shortable = entry.value("shortable", !crypto);
        asset.easy_to_borrow = entry.value("easy_to_borrow", !crypto);
        asset.fractionable = entry.value("fractionable", true);
        asset.min_order_size = fixed_from_json(entry, "min_order_size", asset.symbol);
        asset.min_trade_increment = fixed_from_json(entry, "min_trade_increment", asset.symbol);
        asset.price_increment = fixed_from_json(entry, "price_increment", asset.symbol);

        const auto index = out->assets.size();
        std::string alias = asset.symbol;
        std::erase(alias, '/');
        if (!out->by_symbol_.emplace(asset.symbol, index).second) {
            throw std::runtime_error(std::format("alpaca: asset {} is listed twice", asset.symbol));
        }
        if (alias != asset.symbol) {
            out->by_symbol_.emplace(alias, index);
        }
        out->assets.push_back(std::move(asset));
    }

    if (config.contains("api_keys")) {
        for (const auto &[key, secret] : config["api_keys"].items()) {
            if (key.empty() || key.size() >= sizeof(AddOrderMessage::user_id) || !secret.is_string()) {
                throw std::runtime_error(std::format(
                    "alpaca: api_keys needs key ids of 1 to {} characters, each mapped to a secret string",
                    sizeof(AddOrderMessage::user_id) - 1));
            }
            out->api_keys.emplace(key, secret.get<std::string>());
        }
    }
    if (config.contains("account")) {
        out->initial_cash = config["account"].value("initial_cash", out->initial_cash);
    }
    if (config.contains("clock")) {
        out->clock_is_open = config["clock"].value("is_open", out->clock_is_open);
    }
    return out;
}

std::string stable_uuid(std::string_view seed) {
    const uint64_t a = fnv1a(seed, 0xcbf29ce484222325ull);
    const uint64_t b = fnv1a(seed, a ^ 0x9e3779b97f4a7c15ull);
    return std::format("{:08x}-{:04x}-4{:03x}-{:04x}-{:012x}", a >> 32, (a >> 16) & 0xffff, a & 0xfff,
                       0x8000 | ((b >> 48) & 0x3fff), b & 0xffffffffffffull);
}

bool parse_fixed(std::string_view text, int64_t &out) noexcept {
    if (text.empty() || text.size() > 30) {
        return false;
    }
    int64_t whole = 0;
    int64_t fraction = 0;
    int64_t scale = DOUBLE_MULTIPLIER;
    bool seen_digit = false;
    bool seen_point = false;
    for (const char c : text) {
        if (c == '.') {
            if (seen_point) {
                return false;
            }
            seen_point = true;
            continue;
        }
        if (c < '0' || c > '9') {
            return false;
        }
        seen_digit = true;
        const int digit = c - '0';
        if (!seen_point) {
            if (whole > (INT64_MAX / DOUBLE_MULTIPLIER - 9) / 10) {
                return false;   // past 9.2e10 units
            }
            whole = whole * 10 + digit;
        } else if (scale > 1) {
            scale /= 10;
            fraction += digit * scale;
        } else if (digit != 0) {
            return false;   // finer than the 1e-8 scale
        }
    }
    if (!seen_digit) {
        return false;
    }
    out = whole * DOUBLE_MULTIPLIER + fraction;
    return true;
}

}   // namespace slick::sim::alpaca
