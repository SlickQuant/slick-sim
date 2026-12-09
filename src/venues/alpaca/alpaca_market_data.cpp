#include "alpaca_market_data.hpp"
#include <utils/timestamp.hpp>
#include <format>
#include <iterator>

namespace slick::sim::alpaca {

namespace {

/// MDLevel is packed, so its members are read into locals, never bound by reference.
template <typename Fn>
void for_each_level(const MDLevel *levels, uint32_t num_bid, uint32_t num_ask, Fn &&fn) {
    for (uint32_t i = 0; i < num_bid + num_ask; ++i) {
        const price_t price = levels[i].price;
        const qty_t qty = levels[i].qty;
        fn(i < num_bid ? Side::BUY : Side::SELL, price, qty);
    }
}

template <typename Map>
void diff_side(const Map &before, const Map &after, Side side, std::vector<LevelChange> &out) {
    for (const auto &[price, qty] : after) {
        auto it = before.find(price);
        if (it == before.end() || it->second != qty) {
            out.push_back({side, price, qty});
        }
    }
    for (const auto &[price, qty] : before) {
        if (!after.contains(price)) {
            out.push_back({side, price, 0});
        }
    }
}

void append_time(std::string &out, uint64_t time_ns) {
    out += R"("t":")";
    out += utils::format_timestamp_iso8601(time_ns, 9);
    out += '"';
}

void append_levels(std::string &out, const std::vector<LevelChange> &changes, Side side) {
    out += side == Side::BUY ? R"("b":[)" : R"("a":[)";
    bool first = true;
    for (const auto &change : changes) {
        if (change.side != side) {
            continue;
        }
        if (!first) {
            out += ',';
        }
        first = false;
        std::format_to(std::back_inserter(out), R"({{"p":{},"s":{}}})", to_price_string(change.price),
                       to_qty_string(change.qty));
    }
    out += ']';
}

}   // namespace

void BookMirror::reset(const MDLevel *levels, uint32_t num_bid, uint32_t num_ask) {
    bids_.clear();
    asks_.clear();
    for_each_level(levels, num_bid, num_ask, [this](Side side, price_t price, qty_t qty) { apply(side, price, qty); });
}

void BookMirror::apply(Side side, price_t price, qty_t qty) {
    auto update = [&](auto &levels) {
        if (qty > 0) {
            levels[price] = qty;
        } else {
            levels.erase(price);
        }
    };
    side == Side::BUY ? update(bids_) : update(asks_);
}

void BookMirror::diff_and_reset(const MDLevel *levels, uint32_t num_bid, uint32_t num_ask, std::vector<LevelChange> &out) {
    BookMirror next;
    next.reset(levels, num_bid, num_ask);
    diff_side(bids_, next.bids_, Side::BUY, out);
    diff_side(asks_, next.asks_, Side::SELL, out);
    *this = std::move(next);
}

Quote BookMirror::top() const {
    Quote quote;
    if (!bids_.empty()) {
        quote.bid_price = bids_.begin()->first;
        quote.bid_size = bids_.begin()->second;
    }
    if (!asks_.empty()) {
        quote.ask_price = asks_.begin()->first;
        quote.ask_size = asks_.begin()->second;
    }
    return quote;
}

void write_quote(std::string &out, std::string_view symbol, const Quote &quote, uint64_t time_ns, bool crypto) {
    std::format_to(std::back_inserter(out), R"({{"T":"q","S":"{}","bp":{},"bs":{},"ap":{},"as":{},)", symbol,
                   to_price_string(quote.bid_price), to_qty_string(quote.bid_size), to_price_string(quote.ask_price),
                   to_qty_string(quote.ask_size));
    if (!crypto) {
        out += R"("bx":"V","ax":"V","c":["R"],"z":"C",)";
    }
    append_time(out, time_ns);
    out += '}';
}

void write_trade(std::string &out, std::string_view symbol, uint64_t trade_id, price_t price, qty_t qty,
                 Side aggressor, uint64_t time_ns, bool crypto) {
    std::format_to(std::back_inserter(out), R"({{"T":"t","S":"{}","i":{},"p":{},"s":{},)", symbol, trade_id,
                   to_price_string(price), to_qty_string(qty));
    if (crypto) {
        out += aggressor == Side::SELL ? R"("tks":"S",)" : R"("tks":"B",)";
    } else {
        out += R"("x":"V","c":["@"],"z":"C",)";
    }
    append_time(out, time_ns);
    out += '}';
}

void write_orderbook(std::string &out, std::string_view symbol, const std::vector<LevelChange> &changes,
                     uint64_t time_ns, bool reset) {
    std::format_to(std::back_inserter(out), R"({{"T":"o","S":"{}",)", symbol);
    append_time(out, time_ns);
    out += ',';
    append_levels(out, changes, Side::BUY);
    out += ',';
    append_levels(out, changes, Side::SELL);
    if (reset) {
        out += R"(,"r":true)";
    }
    out += '}';
}

void write_orderbook(std::string &out, std::string_view symbol, const BookMirror &book, uint64_t time_ns) {
    std::vector<LevelChange> levels;
    levels.reserve(book.bids().size() + book.asks().size());
    for (const auto &[price, qty] : book.bids()) {
        levels.push_back({Side::BUY, price, qty});
    }
    for (const auto &[price, qty] : book.asks()) {
        levels.push_back({Side::SELL, price, qty});
    }
    write_orderbook(out, symbol, levels, time_ns, true);
}

}   // namespace slick::sim::alpaca
