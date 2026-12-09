#include <slick/logger.hpp>
#include "exchange.hpp"
#include <cli/cli_endpoint.hpp>
#include <common/symbol_manager.hpp>
#include <utils/order.hpp>
#include <utils/timestamp.hpp>
#include <algorithm>
#include <cassert>

using namespace slick::sim::exch;
using namespace slick::sim;
using namespace slick::sim::utils;
using namespace slick::sim::md_publisher;
using namespace slick::sim::order_gateway;

namespace
{
    auto &symbol_mgr = SymbolManager::instance();
}

Exchange::Exchange(
    Venue venue,
    const nlohmann::json &config)
    : venue_(venue), instance_(config.contains("name") && config["name"].is_string() ? config["name"].get<std::string>() : std::string()), request_queue_(config.value("request_queue_size", 1048576), config.contains("request_queue_shm_name") ? config["request_queue_shm_name"].get_ref<const std::string &>().c_str() : nullptr), response_queue_(config.value("response_queue_size", 1048576), config.contains("response_queue_shm_name") ? config["response_queue_shm_name"].get_ref<const std::string &>().c_str() : nullptr), md_queue_(config.value("md_queue_size", 16777216), config.contains("md_queue_shm_name") ? config["md_queue_shm_name"].get_ref<const std::string &>().c_str() : nullptr), enabled_(config.value("enabled", true))
{
    if (!config.contains("order_gateway"))
    {
        throw std::runtime_error(std::format("Exchange {} Missing order_gateway config", to_string(venue)));
    }
    if (!config.contains("md_publisher"))
    {
        throw std::runtime_error(std::format("Exchange {} Missing md_publisher config", to_string(venue)));
    }

    if (config.contains("self_match_prevention"))
    {
        const auto &mode = config["self_match_prevention"].get_ref<const std::string &>();
        smp_mode_ = to_smp_mode(mode);
        if (smp_mode_ == SelfMatchPreventionMode::NONE && mode != "none")
        {
            LOG_WARN("Exchange {} unknown self_match_prevention '{}', self-match prevention disabled. "
                     "Expected one of: none, cancel_resting, cancel_newest",
                     to_string(venue), mode);
        }
        else
        {
            LOG_INFO("Exchange {} self-match prevention: {}", to_string(venue), to_string(smp_mode_));
        }
    }
    matching_keys_unread_ = config.contains("matching_algorithm") || config.contains("pro_rata");
}

void Exchange::start()
{
    if (!enabled_)
    {
        LOG_WARN("Exchange {} is disabled, skipping start", to_string(venue_));
        return;
    }
    // Here rather than in the constructor, which cannot know whether the venue's
    // own constructor goes on to call configureMatching.
    if (matching_keys_unread_)
    {
        LOG_WARN("Exchange {} matches FIFO only; matching_algorithm and pro_rata are ignored", to_string(venue_));
        matching_keys_unread_ = false;
    }

    run_.store(true, std::memory_order_release);

    for (auto &og : order_gateways_)
    {
        og->start();
    }

    if (md_publisher_)
    {
        md_publisher_->start();
    }

    if (md_feed_)
    {
        md_feed_->start();
    }
    for (auto &feed : md_feeds_)
    {
        feed->start();
    }

    // start MD thread
    // if (md_feed_)
    // {
    //     md_thread_ = std::thread([this]() { processMdData(); });
    // }

    // The base owns the processing loop. Adapters override poll() to add work
    // to each iteration.
    thread_ = std::thread([this]()
                          {
        while (run_.load(std::memory_order_relaxed)) {
            poll();
            processRequest();
        } });
}

std::vector<slick::sim::cli::CliEndpoint *> Exchange::feedCliEndpoints() const
{
    std::vector<cli::CliEndpoint *> out;
    forEachFeed([&out](md_feed::MDFeed &feed)
                {
        if (auto *endpoint = feed.cliEndpoint()) {
            out.push_back(endpoint);
        } });
    return out;
}

std::vector<FeedInfo> Exchange::enabledFeeds() const
{
    std::vector<FeedInfo> out;
    if (enabled_)
    {
        forEachFeed([this, &out](md_feed::MDFeed &feed)
                    { out.push_back(feedInfo(feed.feedKind(), feed.feedName())); });
    }
    return out;
}

FeedInfo Exchange::feedInfo(md_feed::FeedKind kind, std::string_view name) const
{
    const std::string venue = cli::venue_path(to_string(venue_));
    return {venue_, kind,
            name.empty() ? cli::instance_path(venue, instance_.empty() ? venue : instance_)
                         : cli::venue_path(venue, name)};
}

void Exchange::stop()
{
    // main() and ~Exchange() both call stop(). Guard the whole operation because
    // CoinbaseLiveWSFeed::stop() unsubscribes upstream and must not run twice.
    if (!run_.exchange(false, std::memory_order_acq_rel))
    {
        return;
    }

    if (md_thread_.joinable())
    {
        md_thread_.join();
    }

    // Join before touching feeds: poll() reads md_feeds_ on the exchange thread,
    // and CoinbaseExchange::handleMdUnsubscription erases entries there.
    if (thread_.joinable())
    {
        thread_.join();
    }

    for (auto &feed : md_feeds_)
    {
        feed->stop();
    }
    if (md_feed_)
    {
        md_feed_->stop();
    }

    for (auto &og : order_gateways_)
    {
        og->stop();
    }
    if (md_publisher_)
    {
        md_publisher_->stop();
    }
}

void Exchange::processRequest()
{
    // Process a bounded burst per event-loop iteration. Processing one request per poll+read cycle
    // made latency grow with queue depth even when the book could handle requests back to back. The
    // limit leaves time for poll() to process venue market data and for the CLI to run.
    constexpr int max_batch = 1024;
    for (int processed = 0; processed < max_batch; ++processed)
    {
        auto [request, size] = request_queue_.read(order_request_cursor_);
        if (!request)
        {
            return;
        }
        switch (request->msg_type)
        {
        case MessageType::NEW_ORDER_SINGLE:
        {
            handleNewOrderRequest(*request);
            break;
        }
        case MessageType::ORDER_REPLACE_REQUEST:
        {
            handleModifyOrderRequest(*request);
            break;
        }
        case MessageType::ORDER_CANCEL_REQUEST:
        {
            handleCancelOrderRequest(*request);
            break;
        }
        case MessageType::MD_SUBSCRIPTION:
        {
            handleMdSubscription(*request);
            break;
        }
        case MessageType::MD_UNSUBSCRIPTION:
        {
            handleMdUnsubscription(*request);
            break;
        }
        default:
            break;
        }
    }
}

int Exchange::clientIdFor(const char *user_id)
{
    auto len = strnlen(user_id, sizeof(AddOrderMessage::user_id));
    if (len == 0)
    {
        // No identity to compare, so this order can never self-match.
        return -1;
    }

    // Heterogeneous lookup first: this runs once per new order, and the same
    // handful of users submit all of them, so the hit path must not build a key.
    std::string_view key(user_id, len);
    if (auto it = client_ids_.find(key); it != client_ids_.end())
    {
        return it->second;
    }

    // First order from this user - only now is a key worth materialising, and it
    // is stored inline rather than on the heap.
    return client_ids_.emplace(key, next_client_id_++).first->second;
}

void Exchange::configureMatching(const nlohmann::json &config)
{
    if (std::ranges::any_of(matching_engines_, [](const auto &slot) { return slot != nullptr; }))
    {
        throw std::logic_error(std::format("Exchange {}: configureMatching after a symbol was assigned an engine",
                                           to_string(venue_)));
    }
    matching_ = engine::MatchingConfig::from_json(config);
    matching_keys_unread_ = false;
}

void Exchange::assignMatching(Symbol *symbol)
{
    // SymbolManager hands back an existing (venue, name), so a second bind would
    // move a live symbol onto this exchange's engine and SMP mode.
    assert(symbol->matching_engine_ == nullptr && "symbol is already bound to an exchange's engine");
    auto &slot = matching_engines_[matching_.type];
    if (!slot)
    {
        slot = engine::createMatchingEngine(matching_, response_queue_);
    }
    symbol->matching_engine_ = slot.get();
    symbol->smp_mode_ = smp_mode_;
}

void Exchange::handleNewOrderRequest(const Request &request)
{
    if (const auto reason = newOrderAdmission(); reason != OrdRejectReason::NONE)
    {
        rejectNewOrderRequest(request, reason);
        return;
    }
    auto *symbol = symbol_mgr.getSymbol(request.symbol, venue_);
    if (!symbol)
    {
        rejectNewOrderRequest(request, OrdRejectReason::UNKNOWN_CONTRACT);
    }
    else
    {
        auto &msg = request.add_order;
        if (msg.client_order_id[0] != '\0')
        {
            auto *order = symbol->order_book_->findOrderByClientOrderId(msg.client_order_id);
            if (order) [[unlikely]]
            {
                LOG_WARN(std::format("ClientOrderId {} already exist", msg.client_order_id));
                rejectNewOrderRequest(request, OrdRejectReason::CLIENT_ORDER_ID_ALREADY_EXISTS);
                return;
            }
        }
        Order *order = symbol->order_book_->allocateOrder();
        order->symbol = symbol->symbol_;
        order->client_order_id = msg.client_order_id;
        order->user_id = msg.user_id;
        // Identity for self-match prevention. Scoped to the authenticated user,
        // matching how real venues scope SMP - to the account, not the connection.
        order->client_id = clientIdFor(msg.user_id);
        order->side = msg.side;
        order->type = msg.type;
        order->time_in_force = msg.time_in_force;
        order->price = msg.price;
        order->resetFillAccounting(msg.qty);
        order->type = msg.type;
        order->status = OrderStatus::PENDING_NEW;
        order->request_tag = request.request_tag;

        sendOrderNewPending(order, request.time_stamp);

        auto [reject_reason, trade_summaries] = symbol->addOrder(order, request.time_stamp);

        if (!trade_summaries.empty())
        {
            for (const auto &summary : trade_summaries)
            {
                publishTradeSummary(symbol, summary);
            }
        }

        if (reject_reason != OrdRejectReason::NONE && reject_reason != OrdRejectReason::FOK_CANNOT_FILL)
        {
            rejectNewOrderRequest(request, reject_reason);
        }

        flushMarketDataCaches(symbol);
    }
}

void Exchange::handleModifyOrderRequest(const Request &request)
{
    if (const auto reason = newOrderAdmission(); reason != OrdRejectReason::NONE)
    {
        rejectModifyOrderRequest(request, reason);
        return;
    }
    auto *symbol = symbol_mgr.getSymbol(request.symbol, venue_);
    if (!symbol)
    {
        rejectModifyOrderRequest(request, OrdRejectReason::UNKNOWN_CONTRACT);
    }
    else
    {
        Order *order;
        if (request.modify_order.client_order_id[0] != '\0')
        {
            order = symbol->findOrderByClientOrderId(request.modify_order.client_order_id);
        }
        else
        {
            order = symbol->findOrderByOrderId(request.modify_order.order_id);
        }

        if (!order)
        {
            LOG_WARN(std::format("{} OrderId {} not found for modification", symbol->symbol_.view(), request.modify_order.order_id));
            rejectModifyOrderRequest(request, OrdRejectReason::UNKNOWN_ORDER);
            return;
        }
        order->status = OrderStatus::PENDING_REPLACE;
        order->last_update_time = utils::get_current_time_ns();
        // The amendment's tag goes on the order for the responses it produces, but a
        // rejected amendment must not leave it there: the order's later passive fills
        // answer the last request it actually accepted.
        const uint64_t accepted_tag = order->request_tag;
        order->request_tag = request.request_tag;
        sendOrderReplacePending(order, request.time_stamp);
        // modifyOrder can return the order to the pool once it is fully filled, so
        // nothing below reads it unless the amendment was rejected - and a rejected
        // amendment leaves the order resting.
        auto [reject_reason, trade_summaries] = symbol->modifyOrder(order, request.modify_order.new_price, request.modify_order.new_qty, request.time_stamp);

        if (!trade_summaries.empty())
        {
            for (const auto &summary : trade_summaries)
            {
                publishTradeSummary(symbol, summary);
            }
        }

        if (reject_reason != OrdRejectReason::NONE)
        {
            order->request_tag = accepted_tag;
            rejectModifyOrderRequest(request, reject_reason);
        }

        flushMarketDataCaches(symbol);
    }
}

void Exchange::handleCancelOrderRequest(const Request &request)
{
    auto *symbol = symbol_mgr.getSymbol(request.symbol, venue_);
    if (!symbol)
    {
        rejectCancelOrderRequest(request, OrdRejectReason::UNKNOWN_CONTRACT);
    }
    else
    {
        Order *order;
        if (request.cancel_order.client_order_id[0] != '\0')
        {
            order = symbol->findOrderByClientOrderId(request.cancel_order.client_order_id);
        }
        else
        {
            order = symbol->findOrderByOrderId(request.cancel_order.order_id);
        }

        if (!order)
        {
            LOG_WARN(std::format("{} OrderId {} not found for cancellation", symbol->symbol_.view(), request.cancel_order.order_id));
            rejectCancelOrderRequest(request, OrdRejectReason::UNKNOWN_ORDER);
            return;
        }
        order->status = OrderStatus::PENDING_CANCEL;
        order->request_tag = request.request_tag;
        sendOrderCancelPending(order, request.time_stamp);
        symbol->cancelOrder(order, request.time_stamp);
        // Removing the order shrank a book level, and that level update is sitting
        // in the symbol's cache. Without this the delta is stranded until the next
        // add or modify flushes it, so a cancelled level keeps its old quantity on
        // every subscriber's book -- indefinitely when the cancel is the last
        // request, which is exactly what withdrawing a quote looks like.
        flushMarketDataCaches(symbol);
    }
}

void Exchange::rejectMdSubscription(const Request &request, MDSubscriptionRejectReason reason)
{
    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(MDSubscriptionResponse));
    auto index = md_queue_.reserve(sz);
    auto *update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    update->type = MDUpdateType::SUB_RESPONSE;
    update->venue = venue_;
    memcpy(update->symbol, request.symbol, sizeof(update->symbol));
    auto *rsp = reinterpret_cast<MDSubscriptionResponse *>(update->data);
    rsp->channel = request.md_subscription.channel;
    // The reason was accepted and then dropped, leaving the field holding whatever
    // the recycled queue slot did - so a reject could arrive claiming NONE, and the
    // publisher would go on to read a book snapshot this frame never reserved.
    rsp->reject_reason = reason;
    md_queue_.publish(index, sz);
}

void Exchange::publishMdSubscriptionResponse(const symbol_name_t &symbol, uint8_t channel)
{
    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(MDSubscriptionResponse));
    auto index = md_queue_.reserve(sz);
    auto *update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    update->type = MDUpdateType::SUB_RESPONSE;
    update->venue = venue_;
    std::memcpy(update->symbol, symbol.data(), sizeof(update->symbol));
    auto *rsp = reinterpret_cast<MDSubscriptionResponse *>(update->data);
    rsp->channel = channel;
    rsp->reject_reason = MDSubscriptionRejectReason::NONE;
    md_queue_.publish(index, sz);
}

void Exchange::rejectNewOrderRequest(const Request &request, OrdRejectReason reason)
{
    auto index = response_queue_.reserve();
    auto &response = *response_queue_[index];
    std::memcpy(response.symbol, request.symbol, sizeof(response.symbol));
    std::memcpy(response.user_id, request.add_order.user_id, sizeof(response.user_id));
    std::memcpy(response.client_order_id, request.add_order.client_order_id, sizeof(response.client_order_id));
    std::memset(response.order_id, 0, sizeof(response.order_id));
    // This reject has no free-text message. Clear the recycled slot so C-string readers cannot read
    // past text left by the previous report.
    response.error_message[0] = '\0';
    response.order_num = 0;
    response.request_tag = request.request_tag;
    response.aggressor = false;
    response.request_time = request.time_stamp;
    response.response_type = MessageType::REJECT;
    response.order_status = OrderStatus::REJECTED;
    response.exec_type = ExecType::REJECTED;
    // The request's terms, and no fills: a recycled slot keeps whatever the last report held.
    response.order_type = request.add_order.type;
    response.time_in_force = request.add_order.time_in_force;
    response.side = request.add_order.side;
    response.post_only = false;
    response.price = request.add_order.price;
    response.last_fill_price = NULL_PRICE;
    response.avg_fill_price = NULL_PRICE;
    response.qty = request.add_order.qty;
    response.last_qty = 0;
    response.cum_qty = 0;
    response.leaves_qty = 0;
    response.creation_time = 0;
    response.reject_reason = reason;
    response.timestamp = utils::get_current_time_ns();
    response_queue_.publish(index);
}

void Exchange::rejectModifyOrderRequest(const Request &request, OrdRejectReason reason)
{
    // Request is a union: reading add_order here would alias ModifyOrderMessage,
    // putting the order id in the client_order_id field and taking price/qty from
    // the wrong offsets entirely.
    const auto &msg = request.modify_order;
    auto index = response_queue_.reserve();
    auto &response = *response_queue_[index];
    std::memcpy(response.symbol, request.symbol, sizeof(response.symbol));
    std::memcpy(response.user_id, msg.user_id, sizeof(response.user_id));
    std::memcpy(response.client_order_id, msg.client_order_id, sizeof(response.client_order_id));
    std::memcpy(response.order_id, msg.order_id, sizeof(response.order_id));
    response.error_message[0] = '\0';
    response.order_num = 0;
    response.request_tag = request.request_tag;
    response.aggressor = false;
    response.response_type = MessageType::REJECT;
    response.order_status = OrderStatus::REJECTED;
    response.exec_type = ExecType::REJECTED;
    response.price = msg.new_price;
    response.qty = msg.new_qty;
    response.cum_qty = 0;
    response.leaves_qty = 0;
    response.reject_reason = reason;
    response.timestamp = utils::get_current_time_ns();
    response.request_time = request.time_stamp;
    response_queue_.publish(index);
}

void Exchange::rejectCancelOrderRequest(const Request &request, OrdRejectReason reason)
{
    auto index = response_queue_.reserve();
    auto &response = *response_queue_[index];
    std::memcpy(response.symbol, request.symbol, sizeof(response.symbol));
    // Request is a union: add_order.client_order_id aliases CancelOrderMessage's
    // order_id, and there is no price/qty on a cancel at all.
    const auto &msg = request.cancel_order;
    std::memcpy(response.user_id, msg.user_id, sizeof(response.user_id));
    std::memcpy(response.client_order_id, msg.client_order_id, sizeof(response.client_order_id));
    std::memcpy(response.order_id, msg.order_id, sizeof(response.order_id));
    response.error_message[0] = '\0';
    response.order_num = 0;
    response.request_tag = request.request_tag;
    response.aggressor = false;
    response.response_type = MessageType::REJECT;
    response.order_status = OrderStatus::REJECTED;
    response.exec_type = ExecType::REJECTED;
    response.price = NULL_PRICE;
    response.qty = 0;
    response.cum_qty = 0;
    response.leaves_qty = 0;
    response.reject_reason = reason;
    response.timestamp = utils::get_current_time_ns();
    response.request_time = request.time_stamp;
    response_queue_.publish(index);
}

void Exchange::publishMDBookUpdate([[maybe_unused]] symid_t sid, OrderBook &order_book, const std::array<uint8_t, 2> &indices)
{
    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(MDBookUpdate));
    uint64_t index = md_queue_.reserve(sz);
    MarketDataUpdate *update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    update->type = MDUpdateType::BOOK;
    update->venue = venue_;
    std::memcpy(update->symbol, order_book.symbolName().data(), sizeof(update->symbol));
    MDBookUpdate *book_update = reinterpret_cast<MDBookUpdate *>(update->data);
    book_update->update_index[0] = indices[0];
    book_update->update_index[1] = indices[1];
    order_book.populateMDBookUpdate(*book_update);
    md_queue_.publish(index, sz);
}

void Exchange::flushMarketDataCaches(Symbol *symbol)
{
    if (!symbol->md_level_update_cache_.empty())
    {
        publishLevelUpdate(symbol->symbol_, symbol->md_level_update_cache_);
        symbol->md_level_update_cache_.clear();
    }

    if (!symbol->md_order_update_cache_.empty())
    {
        // Published last, so for a venue that publishes order updates the ORDER
        // frame closes the event - see MDOrderUpdate.
        if (publish_order_updates_)
        {
            publishMDOrderUpdate(symbol->symbol_, symbol->md_order_update_cache_);
        }
        symbol->md_order_update_cache_.clear();
    }
}

void Exchange::publishLevelUpdate(const symbol_name_t &symbol, const std::vector<MDLevel> &level_updates)
{
    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(MDLevelUpdate) + level_updates.size() * sizeof(MDLevel));
    auto index = md_queue_.reserve(sz);
    auto *update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    update->type = MDUpdateType::LEVEL;
    update->venue = venue_;
    std::memcpy(update->symbol, symbol.data(), sizeof(update->symbol));
    auto *level_update = reinterpret_cast<MDLevelUpdate *>(update->data);
    level_update->num_level_update = static_cast<uint32_t>(level_updates.size());
    std::memcpy(level_update->levels, level_updates.data(), level_updates.size() * sizeof(MDLevel));
    md_queue_.publish(index, sz);
}

void Exchange::publishMDOrderUpdate(const symbol_name_t &symbol, const std::vector<MDOrder> &order_updates)
{
    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(MDOrderUpdate) + order_updates.size() * sizeof(MDOrder));
    auto index = md_queue_.reserve(sz);
    auto *update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    update->type = MDUpdateType::ORDER;
    update->venue = venue_;
    std::memcpy(update->symbol, symbol.data(), sizeof(update->symbol));
    auto *order_update = reinterpret_cast<MDOrderUpdate *>(update->data);
    order_update->num_orders = static_cast<uint32_t>(order_updates.size());
    std::memcpy(order_update->orders, order_updates.data(), order_updates.size() * sizeof(MDOrder));
    md_queue_.publish(index, sz);
}

void Exchange::publishTradeSummary(Symbol *symbol, const TradeSummaryInfo &trade_summary)
{
    // The engine's own trade id comes from a single static counter shared by
    // every engine and every venue, so it cannot serve as the public id. Each
    // venue stamps its own sequence here, once, so a live print and the same
    // trade replayed in a snapshot carry identical ids for every client.
    auto trade_id = nextVenueTradeId();

    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(TradeSummary) + trade_summary.num_orders * sizeof(Trade));
    auto index = md_queue_.reserve(sz);
    auto update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    update->type = MDUpdateType::TRADE_SUMMARY;
    update->venue = venue_;
    std::memcpy(update->symbol, symbol->symbol_.data(), sizeof(update->symbol));
    auto summary = reinterpret_cast<TradeSummary *>(update->data);
    summary->timestamp = trade_summary.timestamp;
    summary->trade_id = trade_id;
    summary->security_id = symbol->id_;
    summary->aggressor_side = trade_summary.aggressor_side;
    summary->price = trade_summary.price;
    summary->qty = trade_summary.qty;
    summary->num_orders = trade_summary.num_orders;
    for (size_t i = 0; i < trade_summary.Trades.size(); ++i)
    {
        summary->trades[i].order_id = trade_summary.Trades[i].order_id;
        summary->trades[i].qty = trade_summary.Trades[i].qty;
    }
    md_queue_.publish(index, sz);

    symbol->recordTrade(MDTrade{
        .trade_id = trade_id,
        .event_time = static_cast<uint64_t>(trade_summary.timestamp),
        .seq_num = 0,
        .price = trade_summary.price,
        .qty = trade_summary.qty,
        .flags = UpdateFlags::F_NONE,
        .side = trade_summary.aggressor_side});
}

void Exchange::publishTradeSubscriptionResponse(Symbol *symbol, uint8_t channel)
{
    auto &history = symbol->trade_history_;
    auto num_trades = static_cast<uint32_t>(history.size());

    auto sz = static_cast<uint32_t>(sizeof(MarketDataUpdate) + sizeof(MDSubscriptionResponse) + sizeof(MDTradeSnapshotResponse) + num_trades * sizeof(MDTrade));
    auto index = md_queue_.reserve(sz);
    auto *update = reinterpret_cast<MarketDataUpdate *>(md_queue_[index]);
    std::memcpy(update->symbol, symbol->symbol_.data(), sizeof(update->symbol));
    update->venue = venue_;
    update->type = MDUpdateType::SUB_RESPONSE;

    auto *response = reinterpret_cast<MDSubscriptionResponse *>(update->data);
    response->channel = channel;
    response->reject_reason = MDSubscriptionRejectReason::NONE;

    // A trade the book absorbed is settled history for this subscriber whatever
    // its timestamp, because the L2 snapshot they receive is generated from that
    // same book. Only a print the simulator never applied depends on timing, and
    // then on whether the book's own data reaches it: `lastUpdateTime()` tracks
    // level updates only, so it cannot stand in for trade application here.
    auto book_time = symbol->order_book_ ? symbol->order_book_->lastUpdateTime() : 0;

    auto reflected_in_book = [book_time](const MDTrade &trade) {
        return !(trade.flags & UpdateFlags::F_NOT_IN_BOOK) || trade.event_time <= book_time;
    };

    auto *snapshot = reinterpret_cast<MDTradeSnapshotResponse *>(response->data);
    auto *trades = snapshot->trades;
    uint32_t num_snapshot = 0;
    uint32_t num_update = 0;

    // The consumer reads the two blocks as contiguous ranges, so they must be
    // written that way — hence two passes rather than one. Classification is not
    // monotonic over the history: an applied trade can follow an unapplied print
    // that is newer than book_time, so a single pass in history order would
    // interleave the blocks and silently swap their contents. Each pass walks the
    // history in order, so both blocks stay chronological within themselves.
    for (uint32_t i = 0; i < num_trades; ++i)
    {
        const auto *trade = history[i];
        if (trade == nullptr) [[unlikely]]
        {
            continue;
        }
        if (reflected_in_book(*trade))
        {
            *trades++ = *trade;
            ++num_snapshot;
        }
    }
    for (uint32_t i = 0; i < num_trades; ++i)
    {
        const auto *trade = history[i];
        if (trade == nullptr) [[unlikely]]
        {
            continue;
        }
        if (!reflected_in_book(*trade))
        {
            *trades++ = *trade;
            ++num_update;
        }
    }
    snapshot->num_snapshot = num_snapshot;
    snapshot->num_update = num_update;
    md_queue_.publish(index, sz);
}

void Exchange::reconcilePhantomQty(Symbol *symbol, Side side, price_t price, qty_t target_qty,
                                   time_t event_time, uint64_t seq_num, bool end_event)
{
    auto &book = *symbol->order_book_;
    auto [level, index] = book.getLevel(to_book_side(side), price);
    if (!level)
    {
        return;
    }

    // A trade print and the venue's level update for it describe the same event.
    // The usual case needs no help: the update carries the post-trade quantity
    // and the book has already absorbed the trade, so the two agree and nothing
    // moves. The exception is a trade this update is too old to have seen - the
    // update still reports the pre-trade quantity there, and taking it at face
    // value would add that quantity back only for the next update to remove it
    // again. Offset by exactly the trades it has not accounted for. Timestamps
    // that tie count as reflecting the trade: a venue emits the print and its
    // level update together, and the sequencer applies the trade first.
    auto unreflected = symbol->takeTradedQty(side, price, event_time);
    if (unreflected > 0)
    {
        target_qty = target_qty > unreflected ? target_qty - unreflected : 0;
    }

    auto md_level_qty = book.getMDLevelQty(price);
    if (target_qty > md_level_qty)
    {
        // Level qty increased, assume new orders added at the back. Create new phantom order to represent then increment
        auto size = target_qty - md_level_qty;
        // end_event has to reach the book, exactly as the decrease branch below
        // passes it: it becomes ChangeFlag::LastInBatch, which Symbol::onPriceLevelUpdate
        // republishes as F_END_EVENT. Defaulting it to true closed the batch early
        // for every increase that was not the last update in its batch.
        book.addBookOrder(utils::nextOrderId(), to_book_side(side), price, size, event_time, seq_num, end_event);
    }
    else if (target_qty < md_level_qty)
    {
        // Level qty decreased. Always assume the worst case, that the quantity decreased at the back.
        //
        // Choose every reduction before applying any of them. `modifyOrder(..., 0)`
        // delegates to deleteOrder, which unlinks the order from the intrusive list
        // `level->orders` exposes - so advancing the iterator past the order just
        // removed is undefined, and in practice the walk ended there. Everything
        // ahead of it was stranded: a level the venue had retired outright kept
        // whatever its earlier phantom orders held, and no later update could clear
        // it, because reconcile measured a level quantity that by then agreed with
        // the venue's. That is a stale level resting at a price the market has left.
        auto diff = md_level_qty - target_qty;
        phantom_reductions_.clear();
        for (auto it = level->orders.rbegin(); it != level->orders.rend() && diff > 0; ++it)
        {
            auto &order = *it;
            if (symbol->findOrder(order.order_id))
            {
                // Belongs to the simulator's own user - never touch it.
                continue;
            }

            auto to_reduce = std::min<qty_t>(diff, order.quantity);
            phantom_reductions_.emplace_back(PhantomReduction{
                .order_id = order.order_id,
                .new_qty = order.quantity - to_reduce,
                .priority = order.priority});
            diff -= to_reduce;
        }

        for (std::size_t i = 0; i < phantom_reductions_.size(); ++i)
        {
            const auto &reduction = phantom_reductions_[i];
            book.modifyOrder(reduction.order_id, price, reduction.new_qty, event_time,
                             reduction.priority, seq_num,
                             end_event && (i + 1 == phantom_reductions_.size()));
        }
    }
}

void Exchange::applyMarketOrder(Symbol *symbol, const MarketOrderEvent &event)
{
    auto &book = *symbol->order_book_;
    const auto timestamp = event.transact_time;

    switch (event.action)
    {
    case MDUpdateAction::ACTION_NEW:
        restMarketOrder(symbol, event);
        break;
    case MDUpdateAction::ACTION_DELETE:
        // Already gone if a client order or a replayed trade took all of it.
        book.deleteOrder(event.book_order_id, timestamp);
        break;
    case MDUpdateAction::ACTION_CHANGE:
    {
        // OrderBook::findOrder answers for the simulator's own orders only.
        const auto *resting = book.OrderBookL3::findOrder(event.book_order_id);
        if (resting && !event.requeue)
        {
            // The venue's quantity wins: liquidity a client took from this order,
            // and the market did not, comes back in place. Equal quantities are a
            // no-op that publishes nothing.
            book.modifyOrder(event.book_order_id, event.price, event.qty, timestamp, resting->priority);
        }
        else
        {
            // Requeued, or taken entirely by a client order while the venue still
            // reports it. Either way it rests under the event's book priority. A
            // requeue carries a new one and joins the back. A taken order carries
            // the one it had and goes back where it was.
            if (resting)
            {
                book.deleteOrder(event.book_order_id, timestamp);
            }
            restMarketOrder(symbol, event);
        }
        break;
    }
    }
    markMarketChanged(symbol);
}

void Exchange::restMarketOrder(Symbol *symbol, const MarketOrderEvent &event)
{
    auto &book = *symbol->order_book_;
    // OrderBookL3 reads a priority of 0 as "use the timestamp", which would sort this
    // order against the clients' sequence-numbered priorities instead of beside them,
    // and a null price would rest the phantom at the top of the book for good.
    assert(event.book_priority != 0);
    assert(event.price != NULL_PRICE);
    qty_t qty = event.qty;
    for (const auto &trade : symbol->matching_engine_->match(event.side, event.book_order_id, event.price, qty, book,
                                                             event.transact_time))
    {
        publishTradeSummary(symbol, trade);
    }
    if (qty > 0)
    {
        // The level sorts by book priority, so a restored order lands back in
        // place only under its own. addBookOrder would draw a fresh one.
        // A false here means the id was already resting: the venue repeated an order
        // it never removed, and the mirror would silently drop this quantity.
        [[maybe_unused]] const bool added = book.OrderBookL3::addOrder(
            event.book_order_id, to_book_side(event.side), event.price, qty, event.transact_time, event.book_priority);
        assert(added);
    }
}

void Exchange::replayMarketTrade(Symbol *symbol, const MarketTradeEvent &event)
{
    // The aggressor is not an order: its id only names the first leg of the trade
    // summary, exactly as the level feeds' replay does, so it is drawn from the same
    // sequence and can never collide with a resting order.
    qty_t qty = event.qty;
    for (const auto &trade : symbol->matching_engine_->match(event.aggressor, utils::nextOrderId(), event.price, qty,
                                                             *symbol->order_book_, event.transact_time))
    {
        publishTradeSummary(symbol, trade);
    }
    markMarketChanged(symbol);
}

void Exchange::flushMarketEvents()
{
    for (auto *symbol : market_changed_symbols_)
    {
        flushMarketDataCaches(symbol);
    }
    market_changed_symbols_.clear();
}

void Exchange::markMarketChanged(Symbol *symbol)
{
    // A scan rather than a hash: the list holds only the symbols one event touched
    // before the venue flushed (CME and ICE flush at the end of every packet), which is
    // a handful. A venue that flushed far less often would want a per-symbol flag.
    if (std::find(market_changed_symbols_.begin(), market_changed_symbols_.end(), symbol) ==
        market_changed_symbols_.end())
    {
        market_changed_symbols_.push_back(symbol);
    }
}

void Exchange::sendOrderNewPending(const Order *order, time_t request_time)
{
    auto index = response_queue_.reserve();
    auto &response = *response_queue_[index];
    setOrderIdentity(response, *order);
    response.response_type = MessageType::EXECUTION_REPORT;
    response.exec_type = ExecType::NEW;
    response.order_status = OrderStatus::PENDING_NEW;
    response.price = order->price;
    response.avg_fill_price = order->avg_fill_price;
    response.qty = order->quantity;
    response.cum_qty = 0;
    response.leaves_qty = order->leaves_quantity;
    assert(response.leaves_qty == response.qty);
    response.timestamp = order->created_time;
    response.request_time = request_time;
    response_queue_.publish(index);
}

void Exchange::sendOrderReplacePending(const Order *order, time_t request_time)
{
    auto index = response_queue_.reserve();
    auto &response = *response_queue_[index];
    setOrderIdentity(response, *order);
    response.response_type = MessageType::EXECUTION_REPORT;
    response.exec_type = ExecType::PENDING_REPLACE;
    response.order_status = OrderStatus::PENDING_REPLACE;
    response.request_time = request_time;
    response.price = order->price;
    response.avg_fill_price = order->avg_fill_price;
    response.qty = order->quantity;
    response.cum_qty = 0;
    response.leaves_qty = order->leaves_quantity;
    response.timestamp = order->created_time;
    response_queue_.publish(index);
}

void Exchange::sendOrderCancelPending(const Order *order, time_t request_time)
{
    auto index = response_queue_.reserve();
    auto &response = *response_queue_[index];
    setOrderIdentity(response, *order);
    response.response_type = MessageType::EXECUTION_REPORT;
    response.exec_type = ExecType::PENDING_CANCEL;
    response.order_status = OrderStatus::PENDING_CANCEL;
    response.request_time = request_time;
    response.price = order->price;
    response.avg_fill_price = order->avg_fill_price;
    response.last_fill_price = order->last_fill_price;
    response.last_qty = order->last_fill_qty;
    response.qty = order->quantity;
    response.cum_qty = order->cum_quantity;
    response.leaves_qty = order->leaves_quantity;
    // After a partial fill, leaves_qty is less than the original quantity. The old qty == leaves
    // assert aborted the exchange thread and process when the client cancelled the remainder.
    response.timestamp = order->created_time;
    response_queue_.publish(index);
}
