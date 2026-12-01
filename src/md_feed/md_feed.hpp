#pragma once

#include <cstdint>
#include <string>

namespace slick::sim::cli {
class CliEndpoint;
}

namespace slick::sim::md_feed {

/// Where a feed's market data comes from.
enum class FeedKind : uint8_t {
    LIVE,   ///< The venue, as it happens.
    PCAP,   ///< Recorded captures.
};

/// As the CLI lists it.
[[nodiscard]] constexpr const char *kind_name(FeedKind kind) noexcept {
    return kind == FeedKind::PCAP ? "pcap" : "live";
}

class MDFeed
{
public:
    virtual ~MDFeed() = default;

    virtual void start() = 0;
    virtual void stop() = 0;

    [[nodiscard]] virtual FeedKind feedKind() const noexcept { return FeedKind::LIVE; }

    /// Its name, different from the venue's other feeds'. Empty for a feed without one.
    [[nodiscard]] virtual std::string feedName() const { return {}; }

    /// Where the CLI reaches the feed's own commands, named by the feed. Null for a feed
    /// with none. Valid for the feed's lifetime.
    virtual cli::CliEndpoint *cliEndpoint() noexcept { return nullptr; }
};


}   // end namespace slick::sim::md_feed
