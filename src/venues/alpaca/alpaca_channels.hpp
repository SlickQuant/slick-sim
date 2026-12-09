#pragma once

#include <cstdint>

namespace slick::sim::exch {

/// The market-data channels the Alpaca adapter serves. Split out so the publisher can name it
/// without including the exchange.
enum class AlpacaChannel : uint8_t {
    TRADES = 0,
    QUOTES = 1,
    ORDERBOOKS = 2,
    __COUNT__ = 3,
};

}   // end namespace slick::sim::exch
