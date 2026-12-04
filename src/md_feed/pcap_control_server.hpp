#pragma once

#include <common/control_messages.hpp>
#include <common/control_stream.hpp>
#include <slick/queue.hpp>
#include <slick/socket/tcp_server.h>
// windows.h, which slick-socket's Windows server brings in after control_messages.hpp undid
// it, defines ERROR again, turning FeedState::ERROR into FeedState::0.
#ifdef ERROR
#undef ERROR
#endif
// After slick-socket, so the logger this brings in leaves slick-socket's logging here as it was.
#include <cli/cli_endpoint.hpp>
#include <atomic>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace slick::sim::md_feed {

/// `ns` since the epoch as UTC ISO 8601, millisecond precision: "2026-11-06T13:00:00.000Z".
[[nodiscard]] std::string format_utc_ns(uint64_t ns);

/// The channel between a pcap replay and its clients, apart from the market data
/// (multicast) and the orders (the TCP order gateway), neither of which can say that
/// the book is still loading or ask for the replay to begin.
///
/// A small TCP server. A client connects, is told the current FeedStatusMessage, and
/// is sent every later one; it sends START when it is ready for the market data. Framing
/// is ControlHeader (common/control_messages.hpp). A client that sends anything else is
/// disconnected.
///
/// The CLI reaches it too, through cli(): `replay` starts the replay as START does, and
/// `status` or `watch` reports the last status; each new one tells the CLI server to ask the
/// watchers again. The server thread serves them; when it never started, the exchange thread
/// does, through serve_unstarted().
///
/// Threads: the server thread owns the sockets and parses what arrives; the exchange
/// thread calls publish_status() and take_start(). Status goes through a lock-free
/// slick::queue, which overwrites the oldest entry if the server thread falls
/// QUEUE_SLOTS behind; START is an atomic flag, and so is the speed that CLI `replay` may add.
///
/// stop() must run before destruction, as with TcpOrderGateway; the destructor does it.
class PcapControlServer : public slick::socket::TCPServerBase<PcapControlServer> {
    using Server = slick::socket::TCPServerBase<PcapControlServer>;

public:
    /// `cli_name` is the CLI endpoint's (cli::pcap_feed_path).
    PcapControlServer(std::string name, const slick::socket::TCPServerConfig &config, std::string cli_name);
    ~PcapControlServer();

    /// False when the port could not be bound.
    bool start();
    void stop();

    /// The bound port; with a configured port of 0, the one the OS assigned.
    [[nodiscard]] uint16_t listen_port() const noexcept { return Server::port(); }

    /// How much of a status's message the CLI reports. `FEED_STATUS` keeps its own field's size,
    /// since a longer one would break clients that read the message's length.
    static constexpr size_t MAX_MESSAGE = 512;

    /// Sends `status` to every client now connected, and to each one that connects
    /// before the next. `message` is its message before it was cut to fit, for the CLI.
    /// The exchange thread (one producer at a time).
    void publish_status(const FeedStatusMessage &status, std::string_view message);

    /// True once, after a client has sent START or CLI `replay`. When that was a `replay` with a
    /// speed, `speed` is set to it; otherwise it is left as it was. Exchange thread.
    [[nodiscard]] bool take_start(std::optional<double> &speed) noexcept {
        if (!start_requested_.exchange(false, std::memory_order_acq_rel)) {
            return false;
        }
        // Stored before the flag was, so it is visible now. A speed from a later `replay` can arrive
        // in between; it is taken with this start, and the later start finds none.
        const uint64_t bits = start_speed_bits_.exchange(NO_SPEED, std::memory_order_acq_rel);
        if (bits != NO_SPEED) {
            speed = std::bit_cast<double>(bits);
        }
        return true;
    }

    /// The feed's CLI endpoint, served on the server thread while it runs.
    [[nodiscard]] cli::CliEndpoint &cli() noexcept { return cli_; }

    /// After start() failed, so no server thread exists: serves the CLI from the calling
    /// thread, which then owns the server thread's state. Each command sees the ERROR.
    void serve_unstarted() { onPoll(); }

    // slick::socket::TCPServerBase callbacks. Server thread only.
    void onClientConnected(int client_id, const std::string &client_address);
    void onClientDisconnected(int client_id);
    void onClientData(int client_id, const uint8_t *data, size_t length);
    void onPoll();

private:
    static constexpr uint32_t QUEUE_SLOTS = 1024;

    struct StatusSlot {
        uint8_t bytes[sizeof(FeedStatusMessage)];
        uint16_t message_size;
        char message[MAX_MESSAGE];   // only message_size of it is written
    };

    /// A speed no replay has (NaN), for "none given".
    static constexpr uint64_t NO_SPEED = std::bit_cast<uint64_t>(std::numeric_limits<double>::quiet_NaN());

    void request_start() noexcept { start_requested_.store(true, std::memory_order_release); }
    /// A start that replays at `speed` instead of the configured one. The last speed given wins;
    /// a START from a client has none and leaves a pending one alone.
    void request_start(double speed) noexcept {
        start_speed_bits_.store(std::bit_cast<uint64_t>(speed), std::memory_order_release);
        request_start();
    }
    /// Sends the queued statuses to the clients and keeps the last.
    void deliver();
    bool serve_cli(const cli::Command &command, std::string &out);

    std::string name_;
    slick::queue<StatusSlot> outbox_{QUEUE_SLOTS};   // exchange thread -> server thread
    std::atomic<bool> start_requested_{false};       // server thread -> exchange thread
    std::atomic<uint64_t> start_speed_bits_{NO_SPEED};   // with it: a double's bits, set before the flag
    cli::CliEndpoint cli_;                           // CLI server thread <-> server thread

    // Server thread only.
    uint64_t outbox_cursor_ = 0;
    std::optional<StatusSlot> last_status_;
    std::unordered_set<int> clients_;
    ControlStreams streams_{sizeof(StartMessage)};
};

}   // namespace slick::sim::md_feed
