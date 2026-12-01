#pragma once

#include <slick/queue.hpp>
#include <slick/object_pool.hpp>
#include <md_feed/md_feed.hpp>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <unordered_map>
#include <thread>
#include <array>
#include <atomic>
#include <nlohmann/json.hpp>
#include <common/messages.hpp>
#include <common/order.hpp>
#include <common/market_data.hpp>
#include <order_book/order_book.hpp>
#include <matching_engine/matching_engine.hpp>
#include <matching_engine/matching_config.hpp>
#include <order_gateway/order_gateway.hpp>
#include <market_data_publisher/market_data_publisher.hpp>
#include "feed_info.hpp"
#include "market_events.hpp"

namespace slick::sim::cli {
class CliEndpoint;
}

namespace slick::sim::exch {

struct Symbol;

class Exchange {
public:
    Exchange(Venue venue, const nlohmann::json &config);

    virtual ~Exchange() {
        stop();
    }

    virtual void start();
    virtual void stop();

    queue<Request>& request_queue() noexcept {
        return request_queue_;
    }
    queue<OrderResponse>& response_queue() noexcept {
        return response_queue_;
    }
    queue<uint8_t>& md_queue() noexcept {
        return md_queue_;
    }

    /// Where the CLI reaches this exchange's commands (cli/cli_endpoint.hpp), each named
    /// `<venue>/<instance>[/...]`, and served on whichever thread owns what they change
    /// (for CME and ICE, the order gateways'). Empty for a venue with no commands. Valid
    /// for the exchange's lifetime.
    virtual std::vector<cli::CliEndpoint *> cliEndpoints() { return {}; }

    /// The CLI endpoints of md_feed_ and md_feeds_ (a pcap feed's `pcap/<venue>/<feed>`).
    /// Call before start(): a venue may add feeds on the exchange thread once it runs.
    [[nodiscard]] std::vector<cli::CliEndpoint *> feedCliEndpoints() const;

    /// The market-data feeds the config enables: those in md_feed_ and md_feeds_. A venue
    /// that creates its feeds later says what it will have. Call before start(), as above.
    [[nodiscard]] virtual std::vector<FeedInfo> enabledFeeds() const;

protected:
    /// This exchange's feed of `kind`, by the feed's `name` or, when empty, the exchange's own.
    [[nodiscard]] FeedInfo feedInfo(md_feed::FeedKind kind, std::string_view name = {}) const;
    // Venue admission check for new and modify requests, run again when a queued
    // request reaches the book. Cancels and session recovery skip it.
    virtual OrdRejectReason newOrderAdmission() const noexcept { return OrdRejectReason::NONE; }
    void processRequest();
    void handleNewOrderRequest(const Request &request);
    void handleModifyOrderRequest(const Request &request);
    void handleCancelOrderRequest(const Request &request);
    void rejectMdSubscription(const Request &request, MDSubscriptionRejectReason reason);
    /// Publishes an accepted subscription response without a snapshot payload. The publisher's
    /// channel handler interprets the empty response; ticker subscriptions use it to confirm an
    /// empty snapshot.
    void publishMdSubscriptionResponse(const symbol_name_t &symbol, uint8_t channel);
    void rejectNewOrderRequest(const Request &request, OrdRejectReason reason);
    void rejectModifyOrderRequest(const Request &request, OrdRejectReason reason);
    void rejectCancelOrderRequest(const Request &request, OrdRejectReason reason);
    void sendOrderNewPending(const Order *order, time_t request_time);
    void sendOrderReplacePending(const Order *order, time_t request_time);
    void sendOrderCancelPending(const Order *order, time_t request_time);
    /// Publish and clear whatever market data the book produced while handling a
    /// request. Every path that can change the book has to end in this call --
    /// the caches are drained nowhere else, so an update left behind is not
    /// published late, it is published only when some *later* request happens to
    /// flush it, or never at all if none follows.
    void flushMarketDataCaches(Symbol *symbol);

    void publishMDBookUpdate(symid_t sid, OrderBook &order_book, const std::array<uint8_t, 2> &indices);
    void publishLevelUpdate(const symbol_name_t &symbol, const std::vector<MDLevel> &level_updates);
    void publishMDOrderUpdate(const symbol_name_t &symbol, const std::vector<MDOrder> &order_updates);
    // NOTE: there is deliberately no raw trade relay. A venue trade print is
    // replayed through the matching engine instead, and only the resulting fills
    // are published - see publishTradeSummary and the venues' trade event handlers.

    /// Publishes one trade onto the instrument's public tape and records it in
    /// the symbol's recent-trade history, which serves the subscribe snapshot.
    /// Every trade the simulator prints goes through here.
    void publishTradeSummary(Symbol *symbol, const TradeSummaryInfo &trade_summary);

    /// Frames the SUB_RESPONSE for a venue's trade channel from the symbol's
    /// recent-trade history, split against the book snapshot the subscriber
    /// receives with it. See MDTradeSnapshotResponse.
    void publishTradeSubscriptionResponse(Symbol *symbol, uint8_t channel);

    /// Adjusts the phantom (market-mirroring) quantity at an existing (side,
    /// price) level toward target_qty, leaving the simulator's own orders alone.
    /// Offsets any reduction a trade print already applied at that price so the
    /// same quantity is not removed twice.
    void reconcilePhantomQty(Symbol *symbol, Side side, price_t price, qty_t target_qty,
                             time_t event_time, uint64_t seq_num, bool end_event);

    // Order-by-order mirror of the venue's own book, for a venue whose live feed
    // reports every order (CME MDP 3.0 MBO, ICE iMpact FOD). applyMarketOrder and
    // replayMarketTrade mark the symbol changed, and flushMarketEvents publishes
    // the changes once the venue's event closes.

    /// Rests, changes or removes a market order as a phantom order. The venue's own
    /// book is never crossed, so a market order that would cross ours is crossing a
    /// client's order. It is matched first, filling the client, and rests with what
    /// is left.
    void applyMarketOrder(Symbol *symbol, const MarketOrderEvent &event);
    /// Replays a market trade as an aggressor order at the trade's price and
    /// quantity, so a client order queued ahead of the market orders it filled is
    /// filled first. The venue's order updates for those orders follow and set each
    /// to its reported quantity. A remainder does not rest, because the venue
    /// reports the aggressor's residual as an order of its own.
    void replayMarketTrade(Symbol *symbol, const MarketTradeEvent &event);
    /// Publishes every symbol a market event changed since the last call.
    void flushMarketEvents();

    /// Public trade ids, one independent sequence per venue. Exchange-thread
    /// only, so a plain increment is enough.
    uint64_t nextVenueTradeId() noexcept { return next_trade_id_++; }

    /// Resolves an order's `user_id` to the integer identity self-match
    /// prevention compares. Ids are assigned on first sight and stable for the
    /// life of the process; an empty `user_id` yields -1, which `isSelfMatch`
    /// treats as "no identity" and never matches, so an unauthenticated client
    /// is left out of SMP rather than being lumped in with every other one.
    int clientIdFor(const char *user_id);

    /// Reads `matching_algorithm` and `pro_rata` from the venue's config. Opt-in:
    /// only a venue that offers pro-rata calls it. Without it every symbol matches
    /// FIFO. Throws std::logic_error once a symbol has an engine, since that symbol
    /// would keep it.
    void configureMatching(const nlohmann::json &config);
    const engine::MatchingConfig &matchingConfig() const noexcept {
        return matching_;
    }
    /// Points a new symbol at the venue's configured engine, creating the engine
    /// on first use, and stamps the venue's SMP mode on it.
    void assignMatching(Symbol *symbol);

    virtual void handleMdSubscription(const Request &/* request */) {}
    virtual void handleMdUnsubscription(const Request &/* request */) {}

    /// One iteration of the exchange thread's loop, called continuously between
    /// `start()` and `stop()`. Override it to drain the venue SDK and release any
    /// feed events it queued; the base loop calls `processRequest()` immediately
    /// after it on every tick, so an adapter never rewrites the loop itself.
    ///
    /// Runs on the exchange thread - the only thread that touches books - so an
    /// override may mutate them directly. An adapter with no feed leaves this
    /// alone and still serves clients matching against each other.
    virtual void poll() {}


protected:
    Venue venue_;
    /// The config's `name`, one per instance of a venue that has several. Empty without one.
    std::string instance_;
    queue<Request> request_queue_;
    queue<OrderResponse> response_queue_;
    queue<uint8_t> md_queue_;
    std::shared_ptr<md_feed::MDFeed> md_feed_;
    /// Feeds owned by the exchange and managed by base start()/stop().
    /// Hyperliquid creates them in its constructor, so start() starts them.
    /// Coinbase creates and starts one per subscription; its vector is empty
    /// when start() runs.
    std::vector<std::shared_ptr<md_feed::MDFeed>> md_feeds_;
    std::thread thread_;
    std::thread md_thread_;
    std::atomic_bool run_{true};
    uint_fast64_t order_request_cursor_{0};
    std::array<std::unique_ptr<engine::MatchingEngine>, engine::MatchingEngine::Type::__count__> matching_engines_;
    std::vector<std::unique_ptr<order_gateway::OrderGateway>> order_gateways_;
    std::unique_ptr<md_publisher::MarketDataPublisher> md_publisher_;
    bool enabled_ = true;
    /// Calls `fn(MDFeed &)` on md_feed_ and each of md_feeds_.
    template <typename Fn>
    void forEachFeed(Fn &&fn) const
    {
        if (md_feed_)
        {
            fn(*md_feed_);
        }
        for (const auto &feed : md_feeds_)
        {
            if (feed)
            {
                fn(*feed);
            }
        }
    }
    /// Whether flushMarketDataCaches publishes the per-order (MDUpdateType::ORDER)
    /// frames the book produces. Off by default: only a venue with an order-by-order
    /// feed reads them, and every other venue would pay md_queue bandwidth for frames
    /// its publisher discards. An adapter that publishes MBO sets it in its constructor.
    bool publish_order_updates_ = false;
    uint64_t next_trade_id_{1};

    /// Scratch for reconcilePhantomQty, reused so the reduction path allocates
    /// nothing. Reducing a phantom order to zero deletes it out of the intrusive
    /// list the level exposes, so the reductions have to be chosen before any of
    /// them is applied. Single-threaded: only the exchange thread reconciles.
    struct PhantomReduction {
        uint64_t order_id;
        qty_t new_qty;
        uint64_t priority;
    };
    std::vector<PhantomReduction> phantom_reductions_;

    /// Symbols a market event has changed and not yet published. A handful per
    /// venue, so a scan beats hashing - for as long as a venue flushes at the end of
    /// every packet, as CME and ICE do, which keeps the list to the symbols of one
    /// packet. A venue that flushed far less often would make markMarketChanged
    /// quadratic in its instrument count, and want a flag on Symbol instead.
    std::vector<Symbol *> market_changed_symbols_;
    void restMarketOrder(Symbol *symbol, const MarketOrderEvent &event);
    void markMarketChanged(Symbol *symbol);

    /// Self-match prevention mode applied to every symbol on this venue, from the
    /// `self_match_prevention` config key. Stamped onto each Symbol as it is created.
    SelfMatchPreventionMode smp_mode_ = SelfMatchPreventionMode::NONE;
    /// The engine assignMatching hands out. FIFO unless configureMatching says otherwise.
    engine::MatchingConfig matching_;
    /// The config sets matching keys and configureMatching has not read them, so
    /// start() warns that this venue matches FIFO regardless.
    bool matching_keys_unread_ = false;
    /// Keys use the width of AddOrderMessage::user_id. Transparent functors let
    /// clientIdFor look up a string_view without allocating a temporary string,
    /// even when user_id exceeds the small-string buffer.
    std::unordered_map<utils::fixed_string<sizeof(AddOrderMessage::user_id)>, int,
                       utils::StringViewHash, utils::StringViewEq> client_ids_;
    int next_client_id_ = 0;
};

}   // end namespace slick::sim::exch
