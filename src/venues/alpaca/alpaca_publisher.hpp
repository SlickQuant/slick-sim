#pragma once

#include <market_data_publisher/ws_md_publisher.hpp>
#include "alpaca_channels.hpp"
#include "alpaca_config.hpp"
#include "alpaca_market_data.hpp"
#include <utils/fixed_string.hpp>
#include <utils/ws_sockets.hpp>
#include <uwebsockets/App.h>
#include <nlohmann/json.hpp>
#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace slick::sim::md_publisher {

using AlpacaChannel = slick::sim::exch::AlpacaChannel;
constexpr size_t ALPACA_CHANNELS = static_cast<size_t>(AlpacaChannel::__COUNT__);

struct AlpacaPerSocketData {
    bool crypto = false;        ///< from the path: /v1beta3/crypto/* or /v2/*
    bool authenticated = false;
    /// The symbols subscribed per channel, pending or active.
    std::array<std::set<std::string>, ALPACA_CHANNELS> subs;
    /// Channels the simulator accepts but never feeds (bars, statuses, ...), echoed back.
    std::map<std::string, std::set<std::string>> other;
};

/// The Alpaca market-data streams: stocks on `/v2/{feed}` and crypto on `/v1beta3/crypto/{loc}`,
/// both on one port. Quotes and orderbooks come from a per-symbol mirror of the book, seeded by
/// the subscription snapshot and kept by the LEVEL frames after it; trades from TRADE_SUMMARY.
class AlpacaPublisher : public WebsocketMarketDataPublisher {
    using wsT = uWS::WebSocket<false, true, AlpacaPerSocketData>;

public:
    AlpacaPublisher(const nlohmann::json &config,
                    std::shared_ptr<const alpaca::VenueConfig> venue_config,
                    slick::queue<Request> &request_queue,
                    slick::queue<uint8_t> &market_data_queue);

private:
    struct SymbolState {
        bool crypto = false;
        bool seeded = false;   ///< `book` tracks the exchange's book
        alpaca::BookMirror book;
        alpaca::Quote last_quote;
        std::array<std::unordered_set<wsT *>, ALPACA_CHANNELS> pending;   ///< awaiting SUB_RESPONSE
        std::array<std::unordered_set<wsT *>, ALPACA_CHANNELS> active;    ///< receiving updates
    };

    void setup_routes(uWS::App &app) override;
    /// uWS pings every socket itself (sendPingsAutomatically) and closes the silent ones.
    void check_heartbeats() override {}
    void close_clients() override { utils::end_sockets(clients_); }
    void publish_market_data_update(MarketDataUpdate *update) override;

    void handle_message(wsT *ws, std::string_view message);
    void handle_subscription(wsT *ws, const nlohmann::json &msg, bool subscribe);
    void subscribe(wsT *ws, AlpacaChannel channel, const std::string &symbol);
    void unsubscribe(wsT *ws, AlpacaChannel channel, const std::string &symbol);
    void handle_close(wsT *ws);
    void send_subscriptions(wsT *ws);
    void send_error(wsT *ws, int code, std::string_view msg);
    /// Drops the mirror once nothing subscribes to the book, so a stale one is never diffed.
    void release_book(SymbolState &state);

    void on_sub_response(MarketDataUpdate *update);
    void on_level_update(MarketDataUpdate *update);
    void on_book_snapshot(MarketDataUpdate *update);
    void on_trade_summary(MarketDataUpdate *update);
    /// Sends the book's changes and, if the top moved, a quote.
    void publish_book_changes(std::string_view symbol, SymbolState &state, uint64_t time_ns);
    /// Wraps `frame_` as `[...]` and sends it to every socket in `sockets`.
    void send_frame(const std::unordered_set<wsT *> &sockets);

    std::shared_ptr<const alpaca::VenueConfig> venue_config_;
    std::unordered_set<wsT *> clients_;   ///< every open socket, ended on stop()
    std::unordered_map<std::string, SymbolState, utils::StringViewHash, utils::StringViewEq> symbols_;
    std::vector<alpaca::LevelChange> changes_;   ///< scratch, reused per update
    std::string frame_;                          ///< scratch, reused per update
};

}   // end namespace slick::sim::md_publisher
