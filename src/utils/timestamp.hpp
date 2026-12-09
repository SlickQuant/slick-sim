#pragma once

#include <string>
#include <chrono>
#include <format>
#include <charconv>
#include <cstdint>
#include <stdexcept>

namespace slick::sim::utils {

inline std::string format_timestamp_iso8601(const std::chrono::system_clock::time_point& tp, int num_sebsecond_digits = 3) {
    // system_clock counts Unix time, which is already UTC without leap seconds, so tp
    // formats as UTC as-is. A clock_cast to utc_clock would only add a leap-second
    // lookup per call, and Apple's libc++ ships neither utc_clock nor clock_cast.
    auto seconds = std::chrono::floor<std::chrono::seconds>(tp);

    if (num_sebsecond_digits > 6) {
        auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(tp - seconds);
        return std::format("{:%Y-%m-%dT%H:%M:%S}.{:09d}Z", seconds, nanoseconds.count());
    }
    else if (num_sebsecond_digits > 3) {
        auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(tp - seconds);
        return std::format("{:%Y-%m-%dT%H:%M:%S}.{:06d}Z", seconds, microseconds.count());
    }
    else if (num_sebsecond_digits > 0) {
        auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(tp - seconds);
        return std::format("{:%Y-%m-%dT%H:%M:%S}.{:03d}Z", seconds, milliseconds.count());
    }
    return std::format("{:%Y-%m-%dT%H:%M:%S}Z", seconds);
}

inline std::string format_timestamp_iso8601(uint64_t timestamp, int num_subsecond_digits = 3) {
    std::chrono::system_clock::time_point tp;

    // Heuristic to determine timestamp unit based on magnitude:
    // - Milliseconds: Year 2100 = ~4,102,444,800,000 (4.1 trillion)
    // - Microseconds: Year 2100 = ~4,102,444,800,000,000 (4.1 quadrillion)
    // - Nanoseconds: Year 2100 = ~4,102,444,800,000,000,000 (4.1 quintillion)
    constexpr uint64_t YEAR_2100_MS = 4'102'444'800'000ULL;
    constexpr uint64_t YEAR_2100_US = 4'102'444'800'000'000ULL;

    if (timestamp < YEAR_2100_MS) {
        // Timestamp is in milliseconds
        auto ms = std::chrono::milliseconds{timestamp};
        tp = std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(ms)};
    } else if (timestamp < YEAR_2100_US) {
        // Timestamp is in microseconds
        auto us = std::chrono::microseconds{timestamp};
        tp = std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(us)};
    } else {
        // Timestamp is in nanoseconds
        auto ns = std::chrono::nanoseconds{timestamp};
        tp = std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(ns)};
    }

    return format_timestamp_iso8601(tp, num_subsecond_digits);
}

inline std::string format_timestamp_iso8601(int num_sebsecond_digits = 3) {
    auto now = std::chrono::system_clock::now();
    return format_timestamp_iso8601(now, num_sebsecond_digits);
}

inline std::string format_heatbeat_timestamp() {
    static std::chrono::system_clock::time_point start_time = std::chrono::system_clock::now();
    // Get time since epoch
    auto now = std::chrono::system_clock::now();
    auto duration = now.time_since_epoch();
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration);
    auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(duration - seconds);
    
    // Convert to time_t for formatting date/time
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    
    // Calculate monotonic time (time since start)
    auto elapsed = now - start_time;
    auto elapsed_seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed);
    auto elapsed_nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed - elapsed_seconds);
    
    // Format the string
    return std::format("{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}.{:09d} +0000 UTC m=+{}.{:09d}",
        tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
        tm.tm_hour, tm.tm_min, tm.tm_sec,
        static_cast<int>(nanoseconds.count()),
        elapsed_seconds.count(),
        static_cast<int>(elapsed_nanos.count()));
}

inline uint64_t get_current_time_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

/// Parses a UTC "YYYY-MM-DDTHH:MM:SS[.fraction][Z]" into nanoseconds since the epoch.
/// Throws std::runtime_error when `text` is anything else.
[[nodiscard]] inline uint64_t parse_utc_time_ns(const std::string &text) {
    // YYYY-MM-DDTHH:MM:SS, each field an integer (a sign included, for the range check below).
    int fields[6] = {};
    const char *p = text.data();
    const char *const end = p + text.size();
    for (int i = 0; i < 6; ++i) {
        const auto [next, ec] = std::from_chars(p, end, fields[i]);
        if (ec != std::errc() || (i < 5 && (next == end || *next != "--T::"[i]))) {
            throw std::runtime_error(std::format("'{}' is not a UTC time like 2026-11-06T14:00:00Z", text));
        }
        p = i < 5 ? next + 1 : next;
    }
    const auto [year, month, day, hour, minute, second] = fields;
    uint64_t fraction_ns = 0;
    size_t pos = static_cast<size_t>(p - text.data());
    if (pos < text.size() && text[pos] == '.') {
        ++pos;
        uint64_t scale = 100'000'000;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            fraction_ns += static_cast<uint64_t>(text[pos] - '0') * scale;
            scale /= 10;
            ++pos;
        }
    }
    if (pos < text.size() && text[pos] == 'Z') {
        ++pos;
    }
    // year > 9999 before std::chrono::year, which wraps past 32767: 67562 would read as 2026.
    if (pos != text.size() || year < 1970 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        throw std::runtime_error(std::format("'{}' is not a UTC time like 2026-11-06T14:00:00Z", text));
    }
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)},
                                           std::chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok()) {   // Feb 31
        throw std::runtime_error(std::format("'{}' is not a valid date", text));
    }
    const int64_t days = std::chrono::sys_days{date}.time_since_epoch().count();
    const uint64_t seconds = static_cast<uint64_t>(days) * 86400 + static_cast<uint64_t>(hour * 3600 + minute * 60 + second);
    if (seconds > UINT64_MAX / 1'000'000'000ull - 1) {   // past 2554, beyond the nanosecond count
        throw std::runtime_error(std::format("'{}' is not a time this system can represent", text));
    }
    return seconds * 1'000'000'000ull + fraction_ns;
}

constexpr uint64_t ONE_SECOND_NS = 1'000'000'000;
constexpr uint64_t ONE_MILLISECOND_NS = 1'000'000;
constexpr uint64_t ONE_MICROSECOND_NS = 1'000;

}   // namespace slick::sim::utils
