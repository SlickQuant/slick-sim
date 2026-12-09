#pragma once

#include <exchange/exchange.hpp>
#include "alpaca_channels.hpp"
#include "alpaca_config.hpp"
#include <nlohmann/json.hpp>
#include <memory>
#include <string_view>

namespace slick::sim::exch {

/// Alpaca, self-contained: clients trade the configured stocks and crypto pairs against each
/// other. One order gateway serves the trading REST API and the trade_updates stream on one port;
/// the publisher serves the stock and crypto market-data streams.
class AlpacaExchange : public Exchange {
public:
    explicit AlpacaExchange(const nlohmann::json &config);
    ~AlpacaExchange() override = default;

    const alpaca::VenueConfig &venueConfig() const noexcept { return *venue_config_; }

protected:
    void handleMdSubscription(const Request &request) override;
    void handleMdUnsubscription(const Request &request) override;

private:
    Symbol *addSymbol(std::string_view name);

    std::shared_ptr<const alpaca::VenueConfig> venue_config_;
};

}   // end namespace slick::sim::exch
