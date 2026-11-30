#pragma once

namespace slick::sim::cli {
class CliEndpoint;
}

namespace slick::sim::md_feed {

class MDFeed
{
public:
    virtual ~MDFeed() = default;

    virtual void start() = 0;
    virtual void stop() = 0;

    /// Where the CLI reaches the feed's own commands, named by the feed. Null for a feed
    /// with none. Valid for the feed's lifetime.
    virtual cli::CliEndpoint *cliEndpoint() noexcept { return nullptr; }
};


}   // end namespace slick::sim::md_feed
