#pragma once

#include <common/market_data.hpp>
#include <common/types.hpp>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

/// Alpaca market-data stream payloads. Each writer appends one `{...}` object to a frame the
/// caller wraps in `[...]`. They are built by hand rather than through nlohmann: this is the
/// publisher's per-update path, symbols are config-checked ASCII, and numbers come out of
/// to_fixed_string exactly.
namespace slick::sim::alpaca {

struct Quote {
    price_t bid_price = 0;
    qty_t bid_size = 0;
    price_t ask_price = 0;
    qty_t ask_size = 0;
    bool operator==(const Quote &) const = default;
};

struct LevelChange {
    Side side;
    price_t price;
    qty_t qty;   ///< the level's new size, 0 when it is gone
};

/// One symbol's L2 book as subscribers last saw it, kept by the publisher from the SUB_RESPONSE
/// snapshot and the LEVEL frames after it.
class BookMirror {
public:
    /// Replaces the book with a snapshot frame's levels: `num_bid` bids, then `num_ask` asks.
    void reset(const MDLevel *levels, uint32_t num_bid, uint32_t num_ask);
    /// Sets one level; qty 0 removes it.
    void apply(Side side, price_t price, qty_t qty);
    /// Appends the levels that differ from a snapshot to `out`, then becomes that snapshot.
    void diff_and_reset(const MDLevel *levels, uint32_t num_bid, uint32_t num_ask, std::vector<LevelChange> &out);
    [[nodiscard]] Quote top() const;

    const std::map<price_t, qty_t, std::greater<>> &bids() const noexcept { return bids_; }
    const std::map<price_t, qty_t> &asks() const noexcept { return asks_; }

private:
    std::map<price_t, qty_t, std::greater<>> bids_;
    std::map<price_t, qty_t> asks_;
};

void write_quote(std::string &out, std::string_view symbol, const Quote &quote, uint64_t time_ns, bool crypto);
void write_trade(std::string &out, std::string_view symbol, uint64_t trade_id, price_t price, qty_t qty,
                 Side aggressor, uint64_t time_ns, bool crypto);
/// An `o` message carrying `changes`. With `reset` it is the full book.
void write_orderbook(std::string &out, std::string_view symbol, const std::vector<LevelChange> &changes,
                     uint64_t time_ns, bool reset);
/// The whole book as a reset `o` message.
void write_orderbook(std::string &out, std::string_view symbol, const BookMirror &book, uint64_t time_ns);

}   // namespace slick::sim::alpaca
