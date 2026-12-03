#pragma once

#include "cli_endpoint.hpp"
#include <common/control_messages.hpp>
#include <common/control_stream.hpp>
#include <slick/socket/tcp_server.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace slick::sim::cli {

/// The simulator's command port: a small TCP server on its own thread that takes
/// CliRequestMessages (common/control_messages.hpp) and hands each one, through a
/// lock-free CliEndpoint, to the thread that owns what it changes. `sim` is the main
/// thread; a venue's commands go to its order gateways' threads, which keep the state
/// they change, so the matching loop never sees a command.
///
/// A target names a set of endpoints: a venue's config key (`cme`) is all of its
/// endpoints, and every `/`-prefix of an endpoint's name addresses those under it
/// (`ice/<silo>` is every BGW of that silo). A command goes to each endpoint of its
/// target and is answered once all of them have, or after `reply_timeout`, with one
/// line per endpoint.
///
/// A client has one request answered at a time, so its replies come in order; the rest
/// wait in the server. A client that sends anything malformed is disconnected.
///
/// A WATCH_STATUS whose answer is OK is kept until the client leaves. Whenever one of its
/// target's endpoints says it changed(), the server asks the target again, one at a time
/// and logged at trace, and sends the client the answer under the watch's request id if it
/// differs from the last. A refresh an endpoint missed is asked again, and watching the
/// same target again moves the client's replies to its new request id.
///
/// Like every slick-socket server it listens on all interfaces, with no authentication.
///
/// stop() must run before the endpoints go; the destructor does it.
class CliServer : public slick::socket::TCPServerBase<CliServer> {
    using Server = slick::socket::TCPServerBase<CliServer>;

public:
    static constexpr uint16_t DEFAULT_PORT = 17400;
    static constexpr std::chrono::milliseconds DEFAULT_REPLY_TIMEOUT{2000};
    /// For TCPServerConfig::idle_timeout, so dead connections can't hold every slot.
    static constexpr std::chrono::seconds DEFAULT_IDLE_TIMEOUT{300};

    explicit CliServer(const slick::socket::TCPServerConfig &config,
                       std::chrono::milliseconds reply_timeout = DEFAULT_REPLY_TIMEOUT);
    ~CliServer();

    /// Routes `group`, and every `/`-prefix of each endpoint's name, to the endpoints.
    /// Adding to a target that exists extends it. Before start().
    void add_endpoints(const std::string &group, const std::vector<CliEndpoint *> &endpoints);

    /// What LIST_FEEDS is answered with (exch::list_feeds). Before start().
    void set_feeds(std::string feeds) { feeds_ = std::move(feeds); }
    /// What GET_VERSION is answered with (main.cpp's SLICK_SIM_VERSION). Before start().
    void set_version(std::string version) { version_ = std::move(version); }

    /// False when the port could not be bound.
    bool start();
    void stop();

    /// Waits up to `limit` for the replies still owed to clients to go out, so the
    /// answer to a SHUTDOWN gets sent before the server stops.
    void flush(std::chrono::milliseconds limit);

    /// The bound port; with a configured port of 0, the one the OS assigned.
    [[nodiscard]] uint16_t listen_port() const noexcept { return Server::port(); }

    // slick::socket::TCPServerBase callbacks. Server thread only.
    void onClientConnected(int client_id, const std::string &client_address);
    void onClientDisconnected(int client_id);
    void onClientData(int client_id, const uint8_t *data, size_t length);
    void onPoll();

private:
    /// Requests a client may queue behind the one being answered.
    static constexpr size_t MAX_WAITING = 64;

    struct Answer {
        size_t endpoint;          ///< Index into endpoints_.
        bool answered = false;
        CliStatus status = CliStatus::FAILED;
        std::string text;
    };
    struct Pending {
        int client_id;            ///< -1 once the client has gone, and for a refresh.
        uint32_t request_id;
        // Defaulted, so {client_id, request_id} raises no -Wmissing-field-initializers.
        std::vector<Answer> answers{};
        size_t remaining = 0;
        std::chrono::steady_clock::time_point deadline{};
        std::string watch{};      ///< The target of a WATCH_STATUS or a refresh; else empty.
        std::vector<uint64_t> seen{};   ///< A WATCH_STATUS's endpoints' changes() when posted.
        bool refresh = false;     ///< The server's own, for a watch.
    };
    struct Client {
        std::deque<CliRequestMessage> waiting;
        uint64_t ticket = 0;      ///< The request being answered; 0 for none.
    };
    /// A watched target.
    struct Watch {
        std::vector<size_t> endpoints;   ///< Indices into endpoints_.
        std::vector<uint64_t> seen;      ///< Their changes() when last asked.
        std::unordered_map<int, uint32_t> clients;   ///< Client id to its watch's request id.
        uint64_t ticket = 0;             ///< The refresh being answered; 0 for none.
        bool missed = false;             ///< An endpoint didn't answer the last refresh, so ask again.
        CliStatus status = CliStatus::OK;
        std::string text;                ///< What the clients were last told.
    };

    /// Starts the client's next request unless one is being answered. A request the
    /// server answers itself, like LIST_TARGETS, LIST_FEEDS, GET_VERSION or a refusal,
    /// gets its reply here and the client moves on to its next one.
    void dispatch(int client_id);
    [[nodiscard]] bool busy(const std::vector<size_t> &endpoints) const;
    /// Sends `command` to each of `endpoints`, none busy, to be answered as `pending`. Its ticket.
    uint64_t post(const std::vector<size_t> &endpoints, Command command, Pending pending);
    /// Asks each watched target again whose endpoints changed() since it was last asked.
    void refresh_watches();
    void on_reply(size_t endpoint, uint64_t ticket, CliStatus status, std::string_view text);
    /// Answers the request with what its endpoints said, and starts the client's next.
    void finish(uint64_t ticket);
    /// Keeps the client's watch, which `text` answered.
    void add_watch(const Pending &pending, std::string_view text);
    void send_reply(int client_id, uint32_t request_id, CliStatus status, std::string_view text);
    [[nodiscard]] std::string list_targets() const;

    std::chrono::milliseconds reply_timeout_;
    /// Each endpoint once, in the order added. Fixed once started.
    std::vector<CliEndpoint *> endpoints_;
    /// Target name to indices into endpoints_. Ordered, so the listing is sorted.
    std::map<std::string, std::vector<size_t>, std::less<>> targets_;
    /// Fixed once started.
    std::string feeds_;
    std::string version_;

    // Server thread only.
    ControlStreams streams_{sizeof(CliRequestMessage)};
    std::unordered_map<int, Client> clients_;
    std::unordered_map<uint64_t, Pending> pending_;
    std::map<std::string, Watch, std::less<>> watches_;   ///< By target.
    uint64_t next_ticket_ = 1;
    std::vector<uint8_t> reply_;
    std::vector<uint64_t> expired_;
    /// pending_.size(), for flush() on another thread.
    std::atomic<size_t> pending_count_{0};
};

}   // namespace slick::sim::cli
