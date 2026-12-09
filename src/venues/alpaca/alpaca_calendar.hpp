#pragma once

#include "alpaca_sdk.hpp"
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

/// GET /v2/clock and GET /v2/calendar. Sessions are 09:30-16:00 on weekdays, with no holidays.
/// The clock reports the configured `is_open`, and its next open and close are the next weekday
/// session boundaries at a fixed 13:30Z and 20:00Z (US Eastern without daylight saving).
namespace slick::sim::alpaca {

[[nodiscard]] sdk::market_clock market_clock_at(uint64_t now_ns, bool is_open);

/// Every weekday from `start` to `end` ("YYYY-MM-DD", both inclusive). Either may be empty: start
/// defaults to today, end to 30 days after start. Unset on a bad date, a reversed range or one
/// longer than 5 years.
[[nodiscard]] std::optional<std::vector<sdk::calendar_day>> calendar_days(uint64_t now_ns, std::string_view start,
                                                                          std::string_view end);

}   // namespace slick::sim::alpaca
