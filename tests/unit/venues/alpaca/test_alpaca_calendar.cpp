#include <gtest/gtest.h>
#include <venues/alpaca/alpaca_calendar.hpp>
#include <utils/timestamp.hpp>

using namespace slick::sim;
using namespace slick::sim::alpaca;

TEST(AlpacaCalendarTest, ClockPointsAtTheNextWeekdaySession) {
    // 2026-12-04 is a Friday. Before its open, the next session is today's.
    const nlohmann::json morning = market_clock_at(utils::parse_utc_time_ns("2026-12-04T12:00:00Z"), true);
    EXPECT_EQ(morning["is_open"], true);
    EXPECT_EQ(morning["timestamp"], "2026-12-04T12:00:00.000000000Z");
    EXPECT_EQ(morning["next_open"], "2026-12-04T13:30:00.000000000Z");
    EXPECT_EQ(morning["next_close"], "2026-12-04T20:00:00.000000000Z");

    // After Friday's close it skips the weekend.
    const nlohmann::json evening = market_clock_at(utils::parse_utc_time_ns("2026-12-04T21:00:00Z"), false);
    EXPECT_EQ(evening["is_open"], false);
    EXPECT_EQ(evening["next_open"], "2026-12-07T13:30:00.000000000Z");
    EXPECT_EQ(evening["next_close"], "2026-12-07T20:00:00.000000000Z");
}

TEST(AlpacaCalendarTest, ListsWeekdaysInTheRange) {
    const auto now = utils::parse_utc_time_ns("2026-12-04T12:00:00Z");
    const auto days = calendar_days(now, "2026-12-04", "2026-12-08");
    ASSERT_TRUE(days);
    const nlohmann::json rows = *days;
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0]["date"], "2026-12-04");
    EXPECT_EQ(rows[0]["settlement_date"], "2026-12-07");   // Friday settles Monday
    EXPECT_EQ(rows[1]["date"], "2026-12-07");
    EXPECT_EQ(rows[2]["date"], "2026-12-08");
    EXPECT_EQ(rows[0]["open"], "09:30");
    EXPECT_EQ(rows[0]["close"], "16:00");
    EXPECT_EQ(rows[0]["session_open"], "0400");

    // Unset bounds: today through 30 days on.
    const auto month = calendar_days(now, "", "");
    ASSERT_TRUE(month);
    EXPECT_EQ(month->front().date, "2026-12-04");
    EXPECT_EQ(month->back().date, "2027-01-01");
}

TEST(AlpacaCalendarTest, RejectsBadRanges) {
    const auto now = utils::parse_utc_time_ns("2026-12-04T12:00:00Z");
    EXPECT_FALSE(calendar_days(now, "2026-13-01", ""));
    EXPECT_FALSE(calendar_days(now, "2026-12-04x", ""));
    EXPECT_FALSE(calendar_days(now, "2026-12-08", "2026-12-04"));
    EXPECT_FALSE(calendar_days(now, "2020-01-01", "2026-01-01"));
}
