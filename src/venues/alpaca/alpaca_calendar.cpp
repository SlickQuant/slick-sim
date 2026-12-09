#include "alpaca_calendar.hpp"
#include <utils/timestamp.hpp>
#include <charconv>
#include <chrono>
#include <format>

namespace slick::sim::alpaca {

namespace {

using namespace std::chrono;

constexpr uint64_t OPEN_UTC_NS = (13 * 3600 + 30 * 60) * utils::ONE_SECOND_NS;
constexpr uint64_t CLOSE_UTC_NS = 20 * 3600 * utils::ONE_SECOND_NS;
constexpr uint64_t DAY_NS = 86400 * utils::ONE_SECOND_NS;
constexpr int MAX_DAYS = 5 * 366;

sys_days day_of(uint64_t ns) {
    return sys_days{days{static_cast<int64_t>(ns / DAY_NS)}};
}

uint64_t ns_of(sys_days day) {
    return static_cast<uint64_t>(day.time_since_epoch().count()) * DAY_NS;
}

bool is_weekday(sys_days day) {
    const weekday wd{day};
    return wd != Saturday && wd != Sunday;
}

std::string date_text(sys_days day) {
    const year_month_day ymd{day};
    return std::format("{:04}-{:02}-{:02}", static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
                       static_cast<unsigned>(ymd.day()));
}

std::optional<sys_days> parse_date(std::string_view text) {
    int fields[3] = {};
    const char *p = text.data();
    const char *const end = p + text.size();
    for (int i = 0; i < 3; ++i) {
        const auto [next, ec] = std::from_chars(p, end, fields[i]);
        if (ec != std::errc() || (i < 2 && (next == end || *next != '-')) || (i == 2 && next != end)) {
            return std::nullopt;
        }
        p = next + 1;
    }
    // Range first: month and day keep only their low byte, so 2026-01-257 would read as the 1st.
    if (fields[0] < 1970 || fields[0] > 9999 || fields[1] < 1 || fields[1] > 12 || fields[2] < 1 || fields[2] > 31) {
        return std::nullopt;
    }
    const year_month_day ymd{year{fields[0]}, month{static_cast<unsigned>(fields[1])}, day{static_cast<unsigned>(fields[2])}};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    return sys_days{ymd};
}

/// The first weekday `offset` into a day that falls after `now_ns`.
uint64_t next_boundary(uint64_t now_ns, uint64_t offset) {
    for (sys_days day = day_of(now_ns);; day += days{1}) {
        if (is_weekday(day) && ns_of(day) + offset > now_ns) {
            return ns_of(day) + offset;
        }
    }
}

}   // namespace

sdk::market_clock market_clock_at(uint64_t now_ns, bool is_open) {
    return {now_ns, next_boundary(now_ns, OPEN_UTC_NS), next_boundary(now_ns, CLOSE_UTC_NS), is_open};
}

std::optional<std::vector<sdk::calendar_day>> calendar_days(uint64_t now_ns, std::string_view start,
                                                            std::string_view end) {
    const auto first = start.empty() ? std::optional<sys_days>(day_of(now_ns)) : parse_date(start);
    if (!first) {
        return std::nullopt;
    }
    const auto final_day = end.empty() ? std::optional<sys_days>(*first + days{30}) : parse_date(end);
    if (!final_day || *final_day < *first || (*final_day - *first).count() > MAX_DAYS) {
        return std::nullopt;
    }
    std::vector<sdk::calendar_day> rows;
    for (sys_days day = *first; day <= *final_day; day += days{1}) {
        if (!is_weekday(day)) {
            continue;
        }
        sys_days settle = day + days{1};
        while (!is_weekday(settle)) {
            settle += days{1};
        }
        sdk::calendar_day row;
        row.date = date_text(day);
        row.open = "09:30";
        row.close = "16:00";
        row.session_open = "0400";
        row.session_close = "2000";
        row.settlement_date = date_text(settle);
        rows.push_back(std::move(row));
    }
    return rows;
}

}   // namespace slick::sim::alpaca
