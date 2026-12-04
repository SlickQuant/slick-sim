#include <gtest/gtest.h>
#include <slick/logger.hpp>
#include <cli/cli_server.hpp>
#include <slick/socket/polled_tcp_client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace slick::sim;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// The CLI server over a real loopback socket, with endpoints served on threads of
// their own as a gateway's would be.
// ---------------------------------------------------------------------------
namespace {

using Handler = std::function<bool(const cli::Command &, std::string &)>;

/// "<command> <flag> <arg>", OK.
bool echo(const cli::Command &command, std::string &out) {
    out = std::format("{} {} {}", to_string(command.command), static_cast<int>(command.flag), command.arg_view());
    return true;
}

/// Whether `done()` comes true within 5 s.
bool eventually(const std::function<bool()> &done) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

/// A handler that holds its endpoint's thread in the first command until open(), up to
/// 5 s, then says back each command's arg.
class Gate {
public:
    Handler handler() {
        return [this](const cli::Command &command, std::string &out) {
            entered_ = true;
            eventually([this]() { return open_.load(); });
            out = command.arg_view();
            return true;
        };
    }
    [[nodiscard]] bool entered() const { return entered_.load(); }
    void open() { open_ = true; }

private:
    std::atomic_bool entered_{false};
    std::atomic_bool open_{false};
};

/// An endpoint, and the thread that serves it once serve() is called.
class Served {
public:
    explicit Served(std::string name, Handler handler = echo) : endpoint(std::move(name)), handler_(std::move(handler)) {}
    ~Served() {
        run_ = false;
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void serve() {
        thread_ = std::thread([this]() {
            while (run_.load(std::memory_order_relaxed)) {
                endpoint.serve(handler_);
                std::this_thread::sleep_for(1ms);
            }
        });
    }

    cli::CliEndpoint endpoint;

private:
    Handler handler_;
    std::atomic_bool run_{true};
    std::thread thread_;
};

/// A served endpoint that answers with its state. set() changes it and tells the CLI.
class Watched {
public:
    explicit Watched(std::string name)
        : served(std::move(name), [this](const cli::Command &command, std::string &out) {
              std::lock_guard lock(mutex_);
              out = state_;
              refreshes_ += command.refresh;
              return true;
          })
    {
        served.serve();
    }

    void set(std::string state) {
        {
            std::lock_guard lock(mutex_);
            state_ = std::move(state);
        }
        served.endpoint.changed();
    }
    /// The commands the server sent of its own.
    size_t refreshes() const {
        std::lock_guard lock(mutex_);
        return refreshes_;
    }

private:
    mutable std::mutex mutex_;
    std::string state_ = "IDLE";
    size_t refreshes_ = 0;

public:
    Served served;   // last: its thread stops before the rest goes
};

struct Reply {
    uint32_t request_id;
    CliStatus status;
    std::string text;
};

class Client {
public:
    explicit Client(uint16_t port) : client_("cli-test", make_config(port)) {
        client_.connect();
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (client_.poll() == slick::socket::PolledTCPClient::State::Connecting &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
    }

    [[nodiscard]] bool connected() const { return client_.is_connected(); }

    static std::vector<uint8_t> request(uint32_t request_id, std::string_view target, CliCommandType command,
                                        uint8_t flag = 0, std::string_view arg = {}) {
        CliRequestMessage message{};
        message.header = {sizeof(CliRequestMessage), ControlMessageType::CLI_REQUEST};
        message.request_id = request_id;
        message.command = command;
        message.flag = flag;
        target.copy(message.target, sizeof(message.target));   // As cli_command(): an empty view
        arg.copy(message.arg, sizeof(message.arg));             // can have a null data().
        std::vector<uint8_t> bytes(sizeof(message));
        std::memcpy(bytes.data(), &message, sizeof(message));
        return bytes;
    }

    bool send(std::span<const uint8_t> bytes) { return client_.send(bytes); }
    void disconnect() { client_.disconnect(); }

    /// Sends one request and waits for the next reply.
    std::optional<Reply> call(std::string_view target, CliCommandType command, uint8_t flag = 0,
                              std::string_view arg = {}) {
        const uint32_t id = next_id_++;
        if (!send(request(id, target, command, flag, arg))) {
            return std::nullopt;
        }
        auto reply = read();
        EXPECT_TRUE(reply && reply->request_id == id);
        return reply;
    }

    /// The next reply, within 5 s.
    std::optional<Reply> read() {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (stream_.size() >= sizeof(CliReplyMessage)) {
                CliReplyMessage header;
                std::memcpy(&header, stream_.data(), sizeof(header));
                if (stream_.size() >= header.header.length) {
                    Reply reply{header.request_id, header.status,
                                std::string(reinterpret_cast<const char *>(stream_.data()) + sizeof(header),
                                            header.header.length - sizeof(header))};
                    stream_.erase(stream_.begin(), stream_.begin() + header.header.length);
                    return reply;
                }
            }
            if (pump() < 0) {
                return std::nullopt;
            }
        }
        return std::nullopt;
    }

    /// Whether the server closes the connection within 5 s.
    bool closed() {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (pump() < 0) {
                return true;
            }
        }
        return false;
    }

private:
    static slick::socket::PolledTCPClientConfig make_config(uint16_t port) {
        slick::socket::PolledTCPClientConfig config;
        config.server_address = "127.0.0.1";
        config.server_port = port;
        return config;
    }

    std::ptrdiff_t pump() {
        uint8_t buffer[4096];
        const auto n = client_.receive(buffer);
        if (n > 0) {
            stream_.insert(stream_.end(), buffer, buffer + n);
        } else if (n == 0) {
            std::this_thread::sleep_for(1ms);
        }
        return n;
    }

    slick::socket::PolledTCPClient client_;
    std::vector<uint8_t> stream_;
    uint32_t next_id_ = 1;
};

/// Takes what the process logs from here until take(), which stops the logger.
class LogCapture {
public:
    struct Line {
        slick::logger::LogLevel level;
        std::string text;
    };

    LogCapture() {
        auto &logger = slick::logger::Logger::instance();
        logger.reset();
        logger.add_sink(sink_);
        logger.init(1024, 1 << 16);
    }
    ~LogCapture() { slick::logger::Logger::instance().reset(); }

    std::vector<Line> take() {
        slick::logger::Logger::instance().shutdown();
        return std::move(sink_->lines);
    }

private:
    struct Sink : slick::logger::ISink {
        void write(const slick::logger::LogEntry &entry) override {
            lines.push_back({entry.level, format_log_message(entry).first});
        }
        void flush() override {}
        std::vector<Line> lines;   // the logger's thread, until it has shut down
    };

    std::shared_ptr<Sink> sink_ = std::make_shared<Sink>();
};

std::unique_ptr<cli::CliServer> make_server(std::chrono::milliseconds reply_timeout = 2s) {
    slick::socket::TCPServerConfig config;
    config.port = 0;
    return std::make_unique<cli::CliServer>(config, reply_timeout);
}

}   // namespace

TEST(CliServerTest, ListsItsTargetsItself) {
    Served sim("sim"), a("cme/a"), b("cme/b");
    auto server = make_server();
    server->add_endpoints("sim", {&sim.endpoint});
    server->add_endpoints("cme", {&a.endpoint, &b.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());
    ASSERT_TRUE(client.connected());

    auto reply = client.call("", CliCommandType::LIST_TARGETS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "cme (2 endpoints)\ncme/a\ncme/b\nsim");
    server->stop();
}

TEST(CliServerTest, ACommandReachesItsTargetsEndpoint) {
    Served sim("sim");
    sim.serve();
    auto server = make_server();
    server->add_endpoints("sim", {&sim.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("sim", CliCommandType::SET_LOG_LEVEL, 0, "debug");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "sim: log_level 0 debug");
    server->stop();
}

// A venue key reaches every endpoint under it and is answered once, a line per endpoint
// in the order they were added, OK only if all of them were. A `/`-prefix narrows it.
TEST(CliServerTest, AGroupFansOutAndIsAnsweredOnce) {
    Served one("ice/s1/bgw0"), two("ice/s1/bgw1", [](const cli::Command &, std::string &out) {
        out = "first line\nsecond line";
        return false;
    }), other("ice/s2/bgw0");
    one.serve();
    two.serve();
    other.serve();
    auto server = make_server();
    server->add_endpoints("ice", {&one.endpoint, &two.endpoint, &other.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("ice", CliCommandType::REJECT_LOGON, 1, "GW1");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "ice/s1/bgw0: reject_logon 1 GW1\n"
                           "ice/s1/bgw1: first line\n"
                           "ice/s1/bgw1: second line\n"
                           "ice/s2/bgw0: reject_logon 1 GW1");

    reply = client.call("ice/s2", CliCommandType::REJECT_LOGON, 0, "GW1");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "ice/s2/bgw0: reject_logon 0 GW1");
    server->stop();
}

// main.cpp adds the pcap feeds with no group: they're reached under `pcap` by their names,
// and the venue's own key still reaches only its gateways. `replay` and `status` must count
// as known commands: a bound at LIST_REJECTS used to refuse them before any endpoint saw them.
TEST(CliServerTest, PcapFeedsAreReachedByTheirNamesAloneWithReplayAndStatus) {
    Served gateway("cme/a"), cme_feed(cli::pcap_feed_path("CME", "f1")), ice_feed(cli::pcap_feed_path("ICE", "f2"));
    gateway.serve();
    cme_feed.serve();
    ice_feed.serve();
    auto server = make_server();
    server->add_endpoints("cme", {&gateway.endpoint});
    server->add_endpoints({}, {&cme_feed.endpoint, &ice_feed.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("", CliCommandType::LIST_TARGETS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "cme\ncme/a\npcap (2 endpoints)\npcap/cme\npcap/cme/f1\npcap/ice\npcap/ice/f2");

    reply = client.call("pcap", CliCommandType::START_REPLAY);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "pcap/cme/f1: replay 0 \npcap/ice/f2: replay 0 ");

    reply = client.call("pcap/ice", CliCommandType::PCAP_STATUS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "pcap/ice/f2: status 0 ");

    reply = client.call("cme", CliCommandType::LIST_REJECTS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "cme/a: rejects 0 ");
    server->stop();
}

// `replay` carries a speed in its argument, up to the 64 bytes an argument has.
TEST(CliServerTest, ReplayCarriesItsSpeedArgumentToTheFeeds) {
    Served cme_feed(cli::pcap_feed_path("CME", "f1")), ice_feed(cli::pcap_feed_path("ICE", "f2"));
    cme_feed.serve();
    ice_feed.serve();
    auto server = make_server();
    server->add_endpoints({}, {&cme_feed.endpoint, &ice_feed.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("pcap", CliCommandType::START_REPLAY, 0, "2.5");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "pcap/cme/f1: replay 0 2.5\npcap/ice/f2: replay 0 2.5");
    // One feed alone, and an argument as long as the field.
    const std::string longest(sizeof(CliRequestMessage::arg), '7');
    reply = client.call("pcap/ice/f2", CliCommandType::START_REPLAY, 0, longest);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "pcap/ice/f2: replay 0 " + longest);
    server->stop();
}

// Whatever the target, as with `targets`. No feeds is an empty answer, and OK.
TEST(CliServerTest, ListsTheFeedsItWasGiven) {
    for (const std::string feeds : {"", "live coinbase\npcap cme/310"}) {
        Served sim("sim");
        auto server = make_server();
        server->add_endpoints("sim", {&sim.endpoint});
        if (!feeds.empty()) {
            server->set_feeds(feeds);
        }
        ASSERT_TRUE(server->start());
        Client client(server->listen_port());
        for (const char *target : {"", "sim", "nyse"}) {
            auto reply = client.call(target, CliCommandType::LIST_FEEDS);
            ASSERT_TRUE(reply);
            EXPECT_EQ(reply->status, CliStatus::OK);
            EXPECT_EQ(reply->text, feeds);
        }
        server->stop();
    }
}

TEST(CliServerTest, SaysItsVersionWhateverTheTarget) {
    Served sim("sim");
    auto server = make_server();
    server->add_endpoints("sim", {&sim.endpoint});
    server->set_version("1.2.3");
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());
    for (const char *target : {"", "sim", "nyse"}) {
        auto reply = client.call(target, CliCommandType::GET_VERSION);
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->status, CliStatus::OK);
        EXPECT_EQ(reply->text, "1.2.3");
    }
    server->stop();
}

// Clients poll `status` and `feeds`, or watch `pcap`, which at INFO would fill the log. A watch's
// refreshes go at trace. The rest log at INFO.
TEST(CliServerTest, PolledCommandsAreLoggedAtDebugAndTheOthersAtInfo) {
    using slick::logger::LogLevel;
    LogCapture log;
    {
        Served feed(cli::pcap_feed_path("CME", "f1"));
        feed.serve();
        auto server = make_server();
        server->add_endpoints({}, {&feed.endpoint});
        ASSERT_TRUE(server->start());
        Client client(server->listen_port());
        ASSERT_TRUE(client.call("pcap", CliCommandType::PCAP_STATUS));
        ASSERT_TRUE(client.call("ice", CliCommandType::PCAP_STATUS));   // no such target
        ASSERT_TRUE(client.call("", CliCommandType::LIST_FEEDS));
        ASSERT_TRUE(client.call("pcap", CliCommandType::WATCH_STATUS));
        ASSERT_TRUE(client.call("pcap", CliCommandType::START_REPLAY));
        server->stop();
    }
    size_t polled = 0, replay = 0;
    for (const auto &line : log.take()) {
        const auto names = [&line](const char *command) { return line.text.find(command) != std::string::npos; };
        const bool is_polled = names(" status 0") || names(" feeds 0") || names(" watch 0");
        if (!is_polled && !names(" replay 0")) {
            continue;
        }
        EXPECT_EQ(line.level, is_polled ? LogLevel::L_DEBUG : LogLevel::L_INFO) << line.text;
        ++(is_polled ? polled : replay);
    }
    EXPECT_EQ(polled, 6u);   // four requests, and the two answers an endpoint gave
    EXPECT_EQ(replay, 2u);
    EXPECT_EQ(cli::log_level(cli::Command{0, CliCommandType::WATCH_STATUS, 0, {}, true}), LogLevel::L_TRACE);
}

// A watch is answered as `status` is, then sent each new answer under its request id. The
// same answer again isn't sent, so the next reply is the next request's.
TEST(CliServerTest, AWatchIsToldOfEachChange) {
    Watched feed(cli::pcap_feed_path("CME", "f1"));
    auto server = make_server();
    server->add_endpoints({}, {&feed.served.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("pcap", CliCommandType::WATCH_STATUS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "pcap/cme/f1: IDLE");

    feed.set("LOADING");
    reply = client.read();
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->request_id, 1u);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "pcap/cme/f1: LOADING");

    feed.set("LOADING");
    ASSERT_TRUE(eventually([&]() { return feed.refreshes() == 2; }));
    reply = client.call("", CliCommandType::GET_VERSION);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->request_id, 2u);
    server->stop();
}

// Clients watching one target are each told. Once none is left, a change asks nothing.
TEST(CliServerTest, AWatchEndsWithItsClient) {
    Watched feed(cli::pcap_feed_path("CME", "f1"));
    auto server = make_server();
    server->add_endpoints({}, {&feed.served.endpoint});
    ASSERT_TRUE(server->start());
    Client first(server->listen_port()), second(server->listen_port());
    ASSERT_TRUE(first.call("pcap", CliCommandType::WATCH_STATUS));
    ASSERT_TRUE(second.call("pcap", CliCommandType::WATCH_STATUS));

    feed.set("LOADING");
    for (Client *client : {&first, &second}) {
        auto reply = client->read();
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->text, "pcap/cme/f1: LOADING");
    }
    first.disconnect();
    feed.set("READY");
    auto reply = second.read();
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "pcap/cme/f1: READY");

    second.disconnect();
    // However long the server takes to see it go, a change then asks nothing.
    int changes = 0;
    EXPECT_TRUE(eventually([&]() {
        const size_t refreshes = feed.refreshes();
        feed.set(std::format("STATE {}", ++changes));
        std::this_thread::sleep_for(50ms);
        return feed.refreshes() == refreshes;
    }));
    server->stop();
}

// A refresh an endpoint didn't answer in time is sent as failed, then asked again with no new
// change, so the watch doesn't stay on "no answer" at READY, where nothing changes.
TEST(CliServerTest, ARefreshThatTimedOutIsAskedAgain) {
    std::atomic<int> asked{0};
    std::atomic_bool open{false};
    Served feed(cli::pcap_feed_path("CME", "f1"), [&](const cli::Command &, std::string &out) {
        if (++asked == 2) {   // the first refresh
            eventually([&]() { return open.load(); });
        }
        out = "READY";
        return true;
    });
    feed.serve();
    auto server = make_server(100ms);
    server->add_endpoints({}, {&feed.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());
    ASSERT_TRUE(client.call("pcap", CliCommandType::WATCH_STATUS));

    feed.endpoint.changed();
    auto reply = client.read();
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "pcap/cme/f1: no answer within 100 ms");
    open = true;
    reply = client.read();
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->request_id, 1u);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "pcap/cme/f1: READY");
    server->stop();
}

// A watch whose answer failed isn't kept.
TEST(CliServerTest, AWatchThatFailedIsNotKept) {
    std::atomic<int> asked{0};
    Served gateway("cme/a", [&](const cli::Command &, std::string &out) {
        ++asked;
        out = "no";
        return false;
    });
    gateway.serve();
    auto server = make_server();
    server->add_endpoints("cme", {&gateway.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("cme", CliCommandType::WATCH_STATUS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "cme/a: no");
    gateway.endpoint.changed();
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(asked.load(), 1);
    server->stop();
}

// A change after the endpoint answered the watch, but before the server kept it, is sent.
TEST(CliServerTest, AChangeWhileAWatchIsAnsweredIsSent) {
    std::atomic_bool entered{false}, open{false};
    std::atomic<int> state{0};
    Served feed(cli::pcap_feed_path("CME", "f1"), [&](const cli::Command &, std::string &out) {
        out = std::format("state {}", state.load());
        if (!entered.exchange(true)) {
            eventually([&]() { return open.load(); });
        }
        return true;
    });
    feed.serve();
    auto server = make_server();
    server->add_endpoints({}, {&feed.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    ASSERT_TRUE(client.send(Client::request(1, "pcap", CliCommandType::WATCH_STATUS)));
    ASSERT_TRUE(eventually([&]() { return entered.load(); }));
    state = 1;
    feed.endpoint.changed();
    open = true;
    for (const char *text : {"pcap/cme/f1: state 0", "pcap/cme/f1: state 1"}) {
        auto reply = client.read();
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->request_id, 1u);
        EXPECT_EQ(reply->text, text);
    }
    server->stop();
}

TEST(CliServerTest, AnUnknownTargetOrCommandIsRefusedAndTheConnectionKept) {
    Served sim("sim");
    sim.serve();
    auto server = make_server();
    server->add_endpoints("sim", {&sim.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("nyse", CliCommandType::REJECT_LOGON, 1, "X");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "unknown target 'nyse'; ask for the targets");

    reply = client.call("sim", static_cast<CliCommandType>(99));
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "unknown command 99");

    reply = client.call("sim", CliCommandType::SHUTDOWN);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    server->stop();
}

// An endpoint whose thread does not serve it fails the command after the timeout. Its
// late answer is dropped, and once it serves again it answers the next command.
TEST(CliServerTest, ASilentEndpointTimesOutThenRecovers) {
    Served stuck("cme");
    auto server = make_server(200ms);
    server->add_endpoints("cme", {&stuck.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto reply = client.call("cme", CliCommandType::REJECT_LOGON, 1, "first");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "cme: no answer within 200 ms");

    stuck.serve();
    reply = client.call("cme", CliCommandType::REJECT_LOGON, 1, "second");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "cme: reject_logon 1 second");
    server->stop();
}

// A timed-out command still waits in the endpoint's inbox, so it keeps its slot until
// the endpoint answers. A stuck endpoint turns busy after MAX_IN_FLIGHT of them, so
// nothing overwrites its ring, and once it serves again it carries out every one, in order.
TEST(CliServerTest, TimedOutCommandsKeepTheirSlotsUntilAnswered) {
    std::mutex mutex;
    std::vector<std::string> served;
    Served stuck("cme", [&](const cli::Command &command, std::string &out) {
        std::lock_guard lock(mutex);
        served.emplace_back(command.arg_view());
        out = "done";
        return true;
    });
    auto server = make_server(20ms);
    server->add_endpoints("cme", {&stuck.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    std::vector<std::string> expected;
    for (uint32_t i = 0; i < cli::CliEndpoint::MAX_IN_FLIGHT; ++i) {
        expected.push_back(std::format("c{}", i));
        auto reply = client.call("cme", CliCommandType::REJECT_LOGON, 1, expected.back());
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->text, "cme: no answer within 20 ms");
    }
    auto reply = client.call("cme", CliCommandType::REJECT_LOGON, 1, "over");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::FAILED);
    EXPECT_EQ(reply->text, "'cme' is busy");

    // Busy until the server has taken all the late answers. Only that refusal is retried:
    // once posted, "after" runs, though on a loaded machine its answer can miss the 20 ms.
    stuck.serve();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
        reply = client.call("cme", CliCommandType::REJECT_LOGON, 1, "after");
        ASSERT_TRUE(reply);
    } while (reply->text == "'cme' is busy" && std::chrono::steady_clock::now() < deadline);
    ASSERT_NE(reply->text, "'cme' is busy");
    expected.push_back("after");
    EXPECT_TRUE(eventually([&]() {
        std::lock_guard lock(mutex);
        return served.size() >= expected.size();
    }));
    std::lock_guard lock(mutex);
    EXPECT_EQ(served, expected);
    server->stop();
}

// One client waiting on a slow endpoint holds up no other client.
TEST(CliServerTest, ClientsAreAnsweredIndependently) {
    Gate gate;
    Served slow("cme", gate.handler()), sim("sim");
    slow.serve();
    sim.serve();
    auto server = make_server();
    server->add_endpoints("cme", {&slow.endpoint});
    server->add_endpoints("sim", {&sim.endpoint});
    ASSERT_TRUE(server->start());
    Client waiting(server->listen_port()), other(server->listen_port());

    ASSERT_TRUE(waiting.send(Client::request(1, "cme", CliCommandType::REJECT_LOGON, 1, "slow")));
    ASSERT_TRUE(eventually([&]() { return gate.entered(); }));
    auto reply = other.call("sim", CliCommandType::SET_LOG_LEVEL, 0, "info");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->text, "sim: log_level 0 info");

    gate.open();
    reply = waiting.read();
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->request_id, 1u);
    EXPECT_EQ(reply->text, "cme: slow");
    server->stop();
}

// A client that leaves while its command runs: the answer goes nowhere, and the next
// client's command is served.
TEST(CliServerTest, AnAnswerToAClientThatLeftIsDropped) {
    Gate gate;
    Served cme("cme", gate.handler());
    cme.serve();
    auto server = make_server();
    server->add_endpoints("cme", {&cme.endpoint});
    ASSERT_TRUE(server->start());

    Client gone(server->listen_port());
    ASSERT_TRUE(gone.send(Client::request(1, "cme", CliCommandType::REJECT_LOGON, 1, "gone")));
    ASSERT_TRUE(eventually([&]() { return gate.entered(); }));
    gone.disconnect();
    std::this_thread::sleep_for(50ms);   // For the server to see it go before the answer comes.
    gate.open();

    Client next(server->listen_port());
    auto reply = next.call("cme", CliCommandType::REJECT_LOGON, 1, "next");
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    EXPECT_EQ(reply->text, "cme: next");
    server->stop();
}

// Behind the request being answered a client may queue 64; one more closes its
// connection, and the server goes on serving others.
TEST(CliServerTest, TooManyWaitingRequestsCloseTheConnection) {
    Served stuck("cme");
    auto server = make_server();
    server->add_endpoints("cme", {&stuck.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    std::vector<uint8_t> bytes;
    for (uint32_t id = 1; id <= 1 + 64 + 1; ++id) {
        const auto request = Client::request(id, "cme", CliCommandType::REJECT_LOGON, 1, "X");
        bytes.insert(bytes.end(), request.begin(), request.end());
    }
    ASSERT_TRUE(client.send(bytes));
    EXPECT_TRUE(client.closed());

    Client other(server->listen_port());
    auto reply = other.call("", CliCommandType::LIST_TARGETS);
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->status, CliStatus::OK);
    server->stop();
}

// Requests sent back to back, the first split across two sends, are answered one at a
// time, in order.
TEST(CliServerTest, PipelinedAndSplitRequestsAreAnsweredInOrder) {
    Served sim("sim");
    sim.serve();
    auto server = make_server();
    server->add_endpoints("sim", {&sim.endpoint});
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());

    auto bytes = Client::request(1, "sim", CliCommandType::SET_LOG_LEVEL, 0, "a");
    const auto second = Client::request(2, "", CliCommandType::LIST_TARGETS);
    const auto third = Client::request(3, "sim", CliCommandType::SET_LOG_LEVEL, 0, "c");
    bytes.insert(bytes.end(), second.begin(), second.end());
    bytes.insert(bytes.end(), third.begin(), third.end());
    ASSERT_TRUE(client.send(std::span(bytes).first(10)));
    std::this_thread::sleep_for(20ms);
    ASSERT_TRUE(client.send(std::span(bytes).subspan(10)));

    for (uint32_t id : {1u, 2u, 3u}) {
        auto reply = client.read();
        ASSERT_TRUE(reply);
        EXPECT_EQ(reply->request_id, id);
        EXPECT_EQ(reply->status, CliStatus::OK);
    }
    server->stop();
}

TEST(CliServerTest, AMalformedMessageClosesTheConnection) {
    auto server = make_server();
    ASSERT_TRUE(server->start());
    Client client(server->listen_port());
    ASSERT_TRUE(client.connected());
    const ControlHeader start{sizeof(ControlHeader), ControlMessageType::START};
    ASSERT_TRUE(client.send(std::span(reinterpret_cast<const uint8_t *>(&start), sizeof(start))));
    EXPECT_TRUE(client.closed());
    server->stop();
}
