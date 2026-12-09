#pragma once

// alpaca-cpp's models: every response the venue sends is one of them written out, and every
// request body is read into one, so the venue speaks exactly what the SDK reads and writes.
//
// slick-logger first: it defines LOG_* unconditionally, slick-net (under alpaca-cpp) only when
// they are unset, so the SDK's inline parsers log through slick-logger.
#include <slick/logger.hpp>
#include <alpaca/streaming/stream_message.hpp>
#include <alpaca/trading/account.hpp>
#include <alpaca/trading/asset.hpp>
#include <alpaca/trading/calendar.hpp>
#include <alpaca/trading/order.hpp>
#include <alpaca/trading/position.hpp>

namespace slick::sim::alpaca {

/// The SDK's namespace, which `alpaca::` would not name from inside this one.
namespace sdk = ::alpaca;

}   // namespace slick::sim::alpaca
