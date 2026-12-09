#include "alpaca_publisher.hpp"
#include <slick/logger.hpp>
#include <utils/fixed_string.hpp>
#include <utils/timestamp.hpp>
#include <cstring>
#include <format>

using namespace slick::sim;
using namespace slick::sim::md_publisher;
using json = nlohmann::json;

namespace {

constexpr std::string_view CHANNEL_NAMES[ALPACA_CHANNELS] = {"trades", "quotes", "orderbooks"};

std::string_view symbol_of(const MarketDataUpdate *update) {
    return std::string_view(update->symbol, strnlen(update->symbol, sizeof(update->symbol)));
}

}   // namespace

AlpacaPublisher::AlpacaPublisher(const json &config,
                                 std::shared_ptr<const alpaca::VenueConfig> venue_config,
                                 slick::queue<Request> &request_queue,
                                 slick::queue<uint8_t> &market_data_queue)
    : WebsocketMarketDataPublisher(Venue::ALPACA, request_queue, market_data_queue, config.value("port", 5002))
    , venue_config_(std::move(venue_config))
{
    // Fixed for the life of the venue, so the map is never rehashed under the loop.
    for (const auto &asset : venue_config_->assets) {
        symbols_[asset.symbol].crypto = asset.is_crypto();
    }
}

void AlpacaPublisher::setup_routes(uWS::App &app) {
    auto behavior = [this](bool crypto) {
        return uWS::App::WebSocketBehavior<AlpacaPerSocketData>{
            .compression = uWS::DISABLED,
            .maxPayloadLength = 1 << 20,
            .idleTimeout = 120,
            .maxBackpressure = 64 << 20,
            .open = [this, crypto](auto *ws) {
                ws->getUserData()->crypto = crypto;
                clients_.insert(ws);
                ws->send(R"([{"T":"success","msg":"connected"}])", uWS::OpCode::TEXT);
            },
            .message = [this](auto *ws, std::string_view message, uWS::OpCode) { handle_message(ws, message); },
            .close = [this](auto *ws, int, std::string_view) { handle_close(ws); },
        };
    };
    app.ws<AlpacaPerSocketData>("/v2/*", behavior(false));
    app.ws<AlpacaPerSocketData>("/v1beta3/crypto/*", behavior(true));
}

void AlpacaPublisher::send_error(wsT *ws, int code, std::string_view msg) {
    ws->send(json::array({{{"T", "error"}, {"code", code}, {"msg", msg}}}).dump(), uWS::OpCode::TEXT);
}

void AlpacaPublisher::handle_message(wsT *ws, std::string_view message) {
    json msg = json::parse(message, nullptr, false);
    if (!msg.is_object()) {
        send_error(ws, 400, "invalid syntax");
        return;
    }
    // json::value throws on a field of the wrong type ({"action":123}), and an exception escaping a
    // uWS callback ends the process.
    try {
        const std::string action = msg.value("action", std::string());
        auto *data = ws->getUserData();
        if (action == "auth") {
            if (data->authenticated) {
                send_error(ws, 403, "already authenticated");
            } else if (venue_config_->authorized(msg.value("key", std::string()), msg.value("secret", std::string()))) {
                data->authenticated = true;
                ws->send(R"([{"T":"success","msg":"authenticated"}])", uWS::OpCode::TEXT);
            } else {
                send_error(ws, 402, "auth failed");
            }
            return;
        }
        if (action != "subscribe" && action != "unsubscribe") {
            send_error(ws, 400, "invalid syntax");
            return;
        }
        if (!data->authenticated) {
            send_error(ws, 401, "not authenticated");
            return;
        }
        handle_subscription(ws, msg, action == "subscribe");
    } catch (const json::exception &) {
        send_error(ws, 400, "invalid syntax");
    }
}

void AlpacaPublisher::handle_subscription(wsT *ws, const json &msg, bool subscribe) {
    auto *data = ws->getUserData();
    if (!data->crypto && msg.contains("orderbooks")) {
        send_error(ws, 410, "invalid subscribe action for this feed");
        return;
    }
    for (const auto &[key, value] : msg.items()) {
        if (key == "action" || !value.is_array()) {
            continue;
        }
        size_t channel = ALPACA_CHANNELS;
        for (size_t i = 0; i < ALPACA_CHANNELS; ++i) {
            if (key == CHANNEL_NAMES[i]) {
                channel = i;
            }
        }
        std::vector<std::string> symbols;
        for (const auto &entry : value) {
            if (!entry.is_string()) {
                continue;
            }
            const auto &symbol = entry.get_ref<const std::string &>();
            if (symbol == "*" && channel != ALPACA_CHANNELS) {
                // Every listed symbol of this stream's class.
                for (const auto &asset : venue_config_->assets) {
                    if (asset.is_crypto() == data->crypto) {
                        symbols.push_back(asset.symbol);
                    }
                }
            } else {
                symbols.push_back(symbol);
            }
        }
        for (const auto &symbol : symbols) {
            if (channel == ALPACA_CHANNELS) {
                subscribe ? (void)data->other[key].insert(symbol) : (void)data->other[key].erase(symbol);
                continue;
            }
            const auto *asset = venue_config_->find(symbol);
            if (asset == nullptr || asset->is_crypto() != data->crypto) {
                LOG_WARN("AlpacaPublisher: {} is not a listed {} symbol", symbol, data->crypto ? "crypto" : "stock");
                continue;
            }
            const auto ch = static_cast<AlpacaChannel>(channel);
            subscribe ? this->subscribe(ws, ch, asset->symbol) : unsubscribe(ws, ch, asset->symbol);
        }
    }
    send_subscriptions(ws);
}

void AlpacaPublisher::subscribe(wsT *ws, AlpacaChannel channel, const std::string &symbol) {
    const auto ch = static_cast<size_t>(channel);
    if (!ws->getUserData()->subs[ch].insert(symbol).second) {
        return;
    }
    symbols_.find(symbol)->second.pending[ch].insert(ws);

    auto index = request_queue_.reserve();
    auto *request = request_queue_[index];
    utils::copy_wire_field(request->symbol, symbol);
    request->msg_type = MessageType::MD_SUBSCRIPTION;
    request->md_subscription.channel = static_cast<uint8_t>(ch);
    request->md_subscription.client = ws;
    request_queue_.publish(index);
}

void AlpacaPublisher::unsubscribe(wsT *ws, AlpacaChannel channel, const std::string &symbol) {
    const auto ch = static_cast<size_t>(channel);
    if (ws->getUserData()->subs[ch].erase(symbol) == 0) {
        return;
    }
    auto &state = symbols_.find(symbol)->second;
    state.pending[ch].erase(ws);
    state.active[ch].erase(ws);
    release_book(state);

    auto index = request_queue_.reserve();
    auto *request = request_queue_[index];
    utils::copy_wire_field(request->symbol, symbol);
    request->msg_type = MessageType::MD_UNSUBSCRIPTION;
    request->md_subscription.channel = static_cast<uint8_t>(ch);
    request->md_subscription.client = ws;
    request_queue_.publish(index);
}

void AlpacaPublisher::handle_close(wsT *ws) {
    clients_.erase(ws);
    auto *data = ws->getUserData();
    for (size_t ch = 0; ch < ALPACA_CHANNELS; ++ch) {
        const auto symbols = data->subs[ch];   // unsubscribe() erases from the original
        for (const auto &symbol : symbols) {
            unsubscribe(ws, static_cast<AlpacaChannel>(ch), symbol);
        }
    }
}

void AlpacaPublisher::release_book(SymbolState &state) {
    for (const auto ch : {AlpacaChannel::QUOTES, AlpacaChannel::ORDERBOOKS}) {
        const auto i = static_cast<size_t>(ch);
        if (!state.pending[i].empty() || !state.active[i].empty()) {
            return;
        }
    }
    state.seeded = false;
    state.book = {};
    state.last_quote = {};
}

void AlpacaPublisher::send_subscriptions(wsT *ws) {
    const auto *data = ws->getUserData();
    json msg = {{"T", "subscription"}};
    for (size_t ch = 0; ch < ALPACA_CHANNELS; ++ch) {
        if (ch != static_cast<size_t>(AlpacaChannel::ORDERBOOKS) || data->crypto) {
            msg[std::string(CHANNEL_NAMES[ch])] = data->subs[ch];
        }
    }
    for (const char *key : {"bars", "updatedBars", "dailyBars"}) {
        msg[key] = json::array();
    }
    for (const auto &[key, symbols] : data->other) {
        msg[key] = symbols;
    }
    ws->send(json::array({msg}).dump(), uWS::OpCode::TEXT);
}

void AlpacaPublisher::publish_market_data_update(MarketDataUpdate *update) {
    switch (update->type) {
    case MDUpdateType::SUB_RESPONSE:
        on_sub_response(update);
        break;
    case MDUpdateType::LEVEL:
        on_level_update(update);
        break;
    case MDUpdateType::BOOK_SNAPSHOT:
        on_book_snapshot(update);
        break;
    case MDUpdateType::TRADE_SUMMARY:
        on_trade_summary(update);
        break;
    default:
        break;
    }
}

void AlpacaPublisher::send_frame(const std::unordered_set<wsT *> &sockets) {
    frame_.insert(frame_.begin(), '[');
    frame_ += ']';
    for (auto *ws : sockets) {
        ws->send(frame_, uWS::OpCode::TEXT);
    }
}

void AlpacaPublisher::on_sub_response(MarketDataUpdate *update) {
    const auto symbol = symbol_of(update);
    auto it = symbols_.find(symbol);
    if (it == symbols_.end()) {
        return;
    }
    auto &state = it->second;
    auto *response = reinterpret_cast<MDSubscriptionResponse *>(update->data);
    const size_t ch = response->channel;
    if (ch >= ALPACA_CHANNELS || state.pending[ch].empty()) {
        return;
    }
    auto waiting = std::move(state.pending[ch]);
    state.pending[ch].clear();

    if (response->reject_reason != MDSubscriptionRejectReason::NONE) {
        for (auto *ws : waiting) {
            ws->getUserData()->subs[ch].erase(std::string(symbol));
            send_error(ws, 404, std::format("{}: {}", symbol, to_string(response->reject_reason)));
        }
        release_book(state);
        return;
    }

    const uint64_t now = utils::get_current_time_ns();
    frame_.clear();
    if (static_cast<AlpacaChannel>(ch) != AlpacaChannel::TRADES) {
        // The snapshot is the book as of this point in the stream, so it (re)seeds the mirror
        // every later LEVEL frame is applied to.
        auto *snapshot = reinterpret_cast<BookSnapshot *>(response->data);
        state.book.reset(reinterpret_cast<MDLevel *>(snapshot->levels), snapshot->num_bid, snapshot->num_ask);
        state.seeded = true;
        state.last_quote = state.book.top();
        if (static_cast<AlpacaChannel>(ch) == AlpacaChannel::QUOTES) {
            alpaca::write_quote(frame_, symbol, state.last_quote, now, state.crypto);
        } else {
            alpaca::write_orderbook(frame_, symbol, state.book, now);
        }
        send_frame(waiting);
    }
    // Alpaca sends no trade history on subscribe, so a trades subscription only starts here.
    state.active[ch].insert(waiting.begin(), waiting.end());
}

void AlpacaPublisher::on_level_update(MarketDataUpdate *update) {
    const auto symbol = symbol_of(update);
    auto it = symbols_.find(symbol);
    if (it == symbols_.end() || !it->second.seeded) {
        return;
    }
    auto &state = it->second;
    auto *levels = reinterpret_cast<MDLevelUpdate *>(update->data);
    changes_.clear();
    uint64_t time_ns = 0;
    for (uint32_t i = 0; i < levels->num_level_update; ++i) {
        // Packed: copy each member out.
        const Side side = levels->levels[i].side;
        const price_t price = levels->levels[i].price;
        const qty_t qty = levels->levels[i].qty;
        time_ns = levels->levels[i].event_time;
        state.book.apply(side, price, qty);
        changes_.push_back({side, price, qty});
    }
    publish_book_changes(symbol, state, time_ns ? time_ns : utils::get_current_time_ns());
}

void AlpacaPublisher::on_book_snapshot(MarketDataUpdate *update) {
    const auto symbol = symbol_of(update);
    auto it = symbols_.find(symbol);
    if (it == symbols_.end() || !it->second.seeded) {
        return;
    }
    auto &state = it->second;
    auto *snapshot = reinterpret_cast<BookSnapshot *>(update->data);
    changes_.clear();
    state.book.diff_and_reset(reinterpret_cast<MDLevel *>(snapshot->levels), snapshot->num_bid, snapshot->num_ask,
                              changes_);
    publish_book_changes(symbol, state, utils::get_current_time_ns());
}

void AlpacaPublisher::publish_book_changes(std::string_view symbol, SymbolState &state, uint64_t time_ns) {
    const auto &book_subs = state.active[static_cast<size_t>(AlpacaChannel::ORDERBOOKS)];
    if (!changes_.empty() && !book_subs.empty()) {
        frame_.clear();
        alpaca::write_orderbook(frame_, symbol, changes_, time_ns, false);
        send_frame(book_subs);
    }
    const auto top = state.book.top();
    if (top == state.last_quote) {
        return;
    }
    state.last_quote = top;
    const auto &quote_subs = state.active[static_cast<size_t>(AlpacaChannel::QUOTES)];
    if (!quote_subs.empty()) {
        frame_.clear();
        alpaca::write_quote(frame_, symbol, top, time_ns, state.crypto);
        send_frame(quote_subs);
    }
}

void AlpacaPublisher::on_trade_summary(MarketDataUpdate *update) {
    const auto symbol = symbol_of(update);
    auto it = symbols_.find(symbol);
    if (it == symbols_.end()) {
        return;
    }
    const auto &subs = it->second.active[static_cast<size_t>(AlpacaChannel::TRADES)];
    if (subs.empty()) {
        return;
    }
    const auto *summary = reinterpret_cast<const TradeSummary *>(update->data);
    // Packed: copy each member out.
    const uint64_t trade_id = summary->trade_id;
    const price_t price = summary->price;
    const qty_t qty = summary->qty;
    const Side aggressor = summary->aggressor_side;
    const uint64_t time_ns = summary->timestamp;
    frame_.clear();
    alpaca::write_trade(frame_, symbol, trade_id, price, qty, aggressor,
                        time_ns ? time_ns : utils::get_current_time_ns(), it->second.crypto);
    send_frame(subs);
}
