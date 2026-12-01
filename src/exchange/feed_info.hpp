#pragma once

#include <common/types.hpp>
#include <md_feed/md_feed.hpp>
#include <format>
#include <stdexcept>
#include <string>
#include <vector>

namespace slick::sim::exch {

/// One enabled market-data feed, as Exchange::enabledFeeds() reports it.
struct FeedInfo {
    Venue venue;
    md_feed::FeedKind kind;
    /// `<venue>/<feed>`, or for a feed without a name its exchange's `<venue>[/<instance>]`.
    std::string name;
};

/// Throws when one venue has both live and pcap feeds, in whichever of its instances:
/// a venue's market is either today's or a recorded one.
inline void reject_mixed_feeds(const std::vector<FeedInfo> &feeds) {
    for (const auto &live : feeds) {
        for (const auto &pcap : feeds) {
            if (live.kind == md_feed::FeedKind::LIVE && pcap.kind == md_feed::FeedKind::PCAP &&
                live.venue == pcap.venue) {
                throw std::runtime_error(std::format(
                    "live feed '{}' and pcap feed '{}' can't run together: an exchange has one kind or the other",
                    live.name, pcap.name));
            }
        }
    }
}

/// `<live|pcap> <name>` per feed, one per line: the CLI's answer to `feeds`.
inline std::string list_feeds(const std::vector<FeedInfo> &feeds) {
    std::string out;
    for (const auto &feed : feeds) {
        if (!out.empty()) {
            out += '\n';
        }
        out += md_feed::kind_name(feed.kind);
        out += ' ';
        out += feed.name;
    }
    return out;
}

}   // namespace slick::sim::exch
