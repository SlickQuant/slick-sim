#include "alpaca_exchange.hpp"
#include "alpaca_order_gateway.hpp"
#include "alpaca_publisher.hpp"
#include <common/symbol_manager.hpp>
#include <slick/logger.hpp>
#include <format>
#include <stdexcept>

using namespace slick::sim;
using namespace slick::sim::exch;

AlpacaExchange::AlpacaExchange(const nlohmann::json &config)
    : Exchange(Venue::ALPACA, config)
    , venue_config_(alpaca::VenueConfig::from_json(config))
{
    for (const auto &feed : config.value("md_feeds", nlohmann::json::array())) {
        if (feed.value("enabled", true)) {
            throw std::runtime_error(std::format("ALPACA md_feed '{}': alpaca has no live feed yet",
                                                 feed.value("type", std::string())));
        }
    }

    md_publisher_ = std::make_unique<md_publisher::AlpacaPublisher>(
        config["md_publisher"], venue_config_, request_queue_, md_queue_);
    order_gateways_.emplace_back(std::make_unique<order_gateway::AlpacaOrderGateway>(
        config["order_gateway"], venue_config_, request_queue_, response_queue_));

    // Every listed asset trades from the start, before anyone subscribes to its market data.
    for (const auto &asset : venue_config_->assets) {
        addSymbol(asset.symbol);
    }
    LOG_INFO("ALPACA: {} assets", venue_config_->assets.size());
}

Symbol *AlpacaExchange::addSymbol(std::string_view name) {
    auto *symbol = SymbolManager::instance().createSymbol(name, Venue::ALPACA);
    // Symbols are process-wide, so a second instance listing the same asset would take over the
    // first one's book.
    if (symbol->matching_engine_ != nullptr) {
        throw std::runtime_error(std::format("ALPACA asset {} is already listed by another instance", name));
    }
    assignMatching(symbol);   // FIFO
    symbol->createOrderBook<OrderBookType::L2>();
    return symbol;
}

void AlpacaExchange::handleMdSubscription(const Request &request) {
    auto *symbol = SymbolManager::instance().getSymbol(request.symbol, venue_);
    if (!symbol) {
        rejectMdSubscription(request, MDSubscriptionRejectReason::UNKNOWN_CONTRACT);
        return;
    }
    symbol->num_subscriptions_.fetch_add(1, std::memory_order_relaxed);
    const auto channel = request.md_subscription.channel;
    if (static_cast<AlpacaChannel>(channel) == AlpacaChannel::TRADES) {
        publishTradeSubscriptionResponse(symbol, channel);
    } else {
        symbol->order_book_->populateL2SubscriptionResponse(md_queue_, channel);
    }
}

void AlpacaExchange::handleMdUnsubscription(const Request &request) {
    if (auto *symbol = SymbolManager::instance().getSymbol(request.symbol, venue_)) {
        symbol->num_subscriptions_.fetch_sub(1, std::memory_order_relaxed);
    }
}
