#include <exchange/pcap_exchange.hpp>
#include <gtest/gtest.h>
#include <md_feed/pcap_feed.hpp>

#include "pcap_test_util.hpp"
#include "unit/cli/cli_test_util.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace slick::sim;
using namespace slick::sim::md_feed;
using namespace slick::sim::md_feed::test;
using slick::sim::test::cli_call;

namespace {

constexpr uint64_t SEC = 1'000'000'000ull;
constexpr uint8_t SNAPSHOT_END = 0xFF;

uint64_t wall_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

/// A venue with no protocol: the snapshot line's 0xFF packet is "the book is built".
class FakeFeed : public PcapFeedBase {
public:
    struct Seen {
        uint8_t line;
        uint8_t tag;
        uint64_t stamp_ns;
        uint64_t at_ns;
    };

    using PcapFeedBase::PcapFeedBase;

    /// The event time a timer firing saw while replaying, and the wall clock then.
    struct TimerStamp {
        uint64_t stamp_ns;
        uint64_t at_ns;
    };
    std::vector<TimerStamp> timer_stamps;
    std::vector<Seen> seen;
    bool synced = false;

protected:
    void on_packet(uint8_t line, const uint8_t *data, size_t, uint64_t now_ns) override {
        seen.push_back({line, data[0], event_time_ns(), now_ns});
        if (line == 1 && data[0] == SNAPSHOT_END) {
            synced = true;
        }
    }
    void on_timer(uint64_t now_ns) override {
        if (state() == FeedState::REPLAYING) {
            timer_stamps.push_back({event_time_ns(), now_ns});
        }
    }
    bool synchronized() const override { return synced; }
};

struct Harness {
    TempDir dir;
    std::shared_ptr<ReplayGate> gate = std::make_shared<ReplayGate>();
    std::unique_ptr<FakeFeed> feed;
    std::unique_ptr<Client> client;

    /// Incremental line 0: tags 1..`incrementals` one `gap_ns` apart from t=10s. The
    /// snapshot (line 1) packet 0xFF lands at t=10s + 1.5 gaps, so tag 1 and 2 are
    /// consumed while syncing and the rest wait.
    explicit Harness(double speed, uint64_t gap_ns = SEC, int incrementals = 6) {
        std::vector<TestFrame> inc;
        for (int i = 1; i <= incrementals; ++i) {
            inc.push_back({10 * SEC + (i - 1) * gap_ns, "224.0.31.1", 14310, {static_cast<uint8_t>(i)}});
        }
        write_pcap(dir.path() + "/inc.pcap", inc);
        write_pcap(dir.path() + "/snap.pcap",
                   {{10 * SEC + gap_ns + gap_ns / 2, "224.0.32.3", 15312, {SNAPSHOT_END}}});
        PcapFeedConfig config;
        config.begin_ns = 0;
        config.end_ns = 1000 * SEC;
        config.speed = speed;
        config.control_port = 0;
        feed = std::make_unique<FakeFeed>(
            "fake", Venue::CME, config,
            std::vector<PcapLine>{{0, "224.0.31.1", 14310, {dir.path() + "/inc.pcap"}},
                                  {1, "224.0.32.3", 15312, {dir.path() + "/snap.pcap"}}},
            gate);
        feed->start();
        client = std::make_unique<Client>(feed->control_port());
    }

    ~Harness() { feed->stop(); }

    /// Polls the feed as the exchange thread would, and reads the client, until `done`.
    bool pump(const std::function<bool()> &done, std::chrono::milliseconds limit = std::chrono::seconds(5)) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < deadline) {
            feed->poll(wall_ns());
            client->read();
            if (done()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
};

}   // namespace

TEST(PcapFeedTest, SyncsThenHoldsUntilStarted) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.client->connected());
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    // The sync fed packets up to the snapshot's end and no further.
    ASSERT_EQ(h.feed->seen.size(), 3u);
    EXPECT_EQ(h.feed->seen.back().tag, SNAPSHOT_END);

    // Held: a while of polling, with a client connected, delivers nothing more.
    h.pump([] { return false; }, std::chrono::milliseconds(100));
    EXPECT_EQ(h.feed->seen.size(), 3u);
    EXPECT_EQ(h.feed->state(), FeedState::READY);
    EXPECT_FALSE(h.gate->is_open());
    EXPECT_TRUE(h.client->saw(FeedState::READY));
}

TEST(PcapFeedTest, StartReplaysTheRestToTheEnd) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    h.client->start_replay();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED && h.client->saw(FeedState::FINISHED); }));
    // 6 incrementals + the snapshot marker, each once.
    EXPECT_EQ(h.feed->seen.size(), 7u);
    EXPECT_TRUE(h.client->saw(FeedState::REPLAYING));
    EXPECT_EQ(h.client->statuses.back().progress_permille, 1000);
    EXPECT_TRUE(h.gate->is_open());
}

TEST(PcapFeedTest, StartBeforeReadyStartsItOnceReadyAndTheGateStaysClosedUntilThen) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.client->connected());
    h.client->start_replay();
    bool open_while_building = false;
    ASSERT_TRUE(h.pump([&] {
        const auto state = h.feed->state();
        if ((state == FeedState::LOADING || state == FeedState::SYNCING) && h.gate->is_open()) {
            open_while_building = true;
        }
        return state == FeedState::FINISHED;
    }));
    EXPECT_FALSE(open_while_building);
    EXPECT_EQ(h.feed->seen.size(), 7u);
    EXPECT_TRUE(h.gate->is_open());
}

TEST(PcapFeedTest, NewClientIsToldTheCurrentState) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    Client late(h.feed->control_port());
    ASSERT_TRUE(late.connected());
    ASSERT_TRUE(h.pump([&] {
        late.read();
        return !late.statuses.empty();
    }));
    EXPECT_EQ(late.statuses.front().state, FeedState::READY);
    EXPECT_STREQ(late.statuses.front().feed, "fake");
}

TEST(PcapFeedTest, PacedReplayWaitsOutTheCaptureGaps) {
    // 200 ms between incrementals, real time: tags 3..6 after the sync are 0.3 s to 0.8 s
    // of capture time past the snapshot marker, and the first is released when the replay starts.
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    h.client->start_replay();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    // Tag 3 anchors the replay; tag 6 is three gaps later.
    const FakeFeed::Seen *three = nullptr, *six = nullptr;
    for (const auto &s : h.feed->seen) {
        if (s.line == 0 && s.tag == 3) three = &s;
        if (s.line == 0 && s.tag == 6) six = &s;
    }
    ASSERT_TRUE(three && six);
    EXPECT_GE(six->at_ns - three->at_ns, 580'000'000ull);
    EXPECT_LT(six->at_ns - three->at_ns, 900'000'000ull);
    // Events are stamped on the wall clock, spaced as the capture was, never ahead of it.
    EXPECT_NEAR(static_cast<double>(six->stamp_ns - three->stamp_ns), 600e6, 30e6);
    EXPECT_LE(six->stamp_ns, six->at_ns);
}

TEST(PcapFeedTest, TimerEventsAreStampedNowNotWithTheLastPacketsTime) {
    // Paced, so between two packets the last one's rebased time falls behind the clock.
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    h.client->start_replay();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    ASSERT_GT(h.feed->timer_stamps.size(), 10u);
    for (const auto &t : h.feed->timer_stamps) {
        EXPECT_EQ(t.stamp_ns, t.at_ns);
    }
}

TEST(PcapFeedTest, AnythingButStartDisconnectsTheClient) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    // A frame of a type the channel does not take: the old subscribe request.
    h.client->send_raw(ControlMessageType{3}, 35);
    h.pump([] { return false; }, std::chrono::milliseconds(100));
    EXPECT_EQ(h.feed->state(), FeedState::READY);
    EXPECT_FALSE(h.gate->is_open());
    EXPECT_TRUE(h.client->closed());
}

TEST(PcapFeedCliTest, TheEndpointIsUnderPcapAndTheVenue) {
    Harness h(/*speed=*/0);
    ASSERT_NE(h.feed->cliEndpoint(), nullptr);
    EXPECT_EQ(h.feed->cliEndpoint()->name(), "pcap/cme/fake");
    EXPECT_EQ(h.feed->feedKind(), FeedKind::PCAP);
    EXPECT_EQ(h.feed->feedName(), "fake");
}

TEST(PcapFeedCliTest, ReplayAtReadyStartsItAsStartDoes) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    const auto answer = cli_call(*h.feed->cliEndpoint(), CliCommandType::START_REPLAY);
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::OK) << answer->text;
    EXPECT_TRUE(answer->text.starts_with("starting; READY")) << answer->text;
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_EQ(h.feed->seen.size(), 7u);
    EXPECT_TRUE(h.gate->is_open());

    // Again once finished: nothing to start, and not a failure.
    const auto again = cli_call(*h.feed->cliEndpoint(), CliCommandType::START_REPLAY);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->status, CliStatus::OK);
    EXPECT_TRUE(again->text.starts_with("already finished; FINISHED 100.0%")) << again->text;
}

TEST(PcapFeedCliTest, ReplayBeforeReadyStartsItOnceReady) {
    Harness h(/*speed=*/0);
    // Not polled yet, so still loading.
    const auto answer = cli_call(*h.feed->cliEndpoint(), CliCommandType::START_REPLAY);
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::OK);
    EXPECT_TRUE(answer->text.starts_with("starts once READY; LOADING")) << answer->text;
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_EQ(h.feed->seen.size(), 7u);
}

TEST(PcapFeedCliTest, StatusReportsTheStateAndChangesNothing) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    const auto answer = cli_call(*h.feed->cliEndpoint(), CliCommandType::PCAP_STATUS);
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::OK);
    // The sync ends at the snapshot marker, t=11.5s of a 0..1000s window.
    EXPECT_EQ(answer->text, "READY 1.1%, capture 1970-01-01T00:00:11.500Z, window 1970-01-01T00:00:00.000Z.."
                            "1970-01-01T00:16:40.000Z, speed 0");
    h.pump([] { return false; }, std::chrono::milliseconds(50));
    EXPECT_EQ(h.feed->state(), FeedState::READY);
    EXPECT_FALSE(h.gate->is_open());
}

// Each status the feed publishes tells the CLI, whose watch is answered as `status` is.
TEST(PcapFeedCliTest, WatchIsAnsweredAsStatusAndEachStatusTellsTheCli) {
    Harness h(/*speed=*/0);
    const uint64_t before = h.feed->cliEndpoint()->changes();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    EXPECT_GT(h.feed->cliEndpoint()->changes(), before);
    const auto status = cli_call(*h.feed->cliEndpoint(), CliCommandType::PCAP_STATUS);
    const auto watch = cli_call(*h.feed->cliEndpoint(), CliCommandType::WATCH_STATUS);
    ASSERT_TRUE(status);
    ASSERT_TRUE(watch);
    EXPECT_EQ(watch->status, CliStatus::OK);
    EXPECT_EQ(watch->text, status->text);
}

namespace {

/// `replay` with `speed` as its argument, the way the CLI client sends it.
std::optional<slick::sim::test::CliAnswer> replay_at(Harness &h, std::string_view speed) {
    return cli_call(*h.feed->cliEndpoint(), CliCommandType::START_REPLAY, 0, speed);
}

std::string status_of(Harness &h) {
    const auto answer = cli_call(*h.feed->cliEndpoint(), CliCommandType::PCAP_STATUS);
    return answer ? answer->text : std::string();
}

/// Seconds from `since` to now.
double since_s(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
}

}   // namespace

// Paced at 1x with 200 ms gaps, the replay after the sync takes 0.6 s. Unpaced it takes milliseconds.
TEST(PcapFeedCliTest, ReplayWithASpeedOverridesTheConfiguredOne) {
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    EXPECT_NE(status_of(h).find("speed 1"), std::string::npos);
    const auto began = std::chrono::steady_clock::now();
    const auto answer = replay_at(h, "0");
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::OK);
    EXPECT_TRUE(answer->text.starts_with("starting at speed 0; READY")) << answer->text;
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_LT(since_s(began), 0.4);
    EXPECT_EQ(h.feed->seen.size(), 7u);
    // The status says what was used, not what was configured.
    EXPECT_TRUE(status_of(h).ends_with("speed 0")) << status_of(h);
    // And the control channel's clients are told the same.
    ASSERT_TRUE(h.pump([&] { return h.client->saw(FeedState::FINISHED); }));
    const double told = h.client->statuses.back().speed;   // a copy: the field is packed
    EXPECT_EQ(told, 0.0);
}

TEST(PcapFeedCliTest, ReplayWithASpeedCanPaceAnUnpacedFeed) {
    Harness h(/*speed=*/0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    const auto answer = replay_at(h, "5");
    ASSERT_TRUE(answer);
    EXPECT_TRUE(answer->text.starts_with("starting at speed 5; READY")) << answer->text;
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    // Tag 3 anchors the replay and tag 6 is three 200 ms gaps later: 120 ms at 5x.
    const FakeFeed::Seen *three = nullptr, *six = nullptr;
    for (const auto &s : h.feed->seen) {
        if (s.line == 0 && s.tag == 3) three = &s;
        if (s.line == 0 && s.tag == 6) six = &s;
    }
    ASSERT_TRUE(three && six);
    EXPECT_GE(six->at_ns - three->at_ns, 100'000'000ull);
    EXPECT_LT(six->at_ns - three->at_ns, 450'000'000ull);
    EXPECT_TRUE(status_of(h).ends_with("speed 5")) << status_of(h);
}

TEST(PcapFeedCliTest, ReplayWithoutASpeedUsesTheConfiguredOne) {
    Harness h(/*speed=*/2.5, /*gap_ns=*/1'000'000ull);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    const auto answer = replay_at(h, "");
    ASSERT_TRUE(answer);
    EXPECT_TRUE(answer->text.starts_with("starting; READY")) << answer->text;
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_TRUE(status_of(h).ends_with("speed 2.5")) << status_of(h);
}

// 1e999 is out of a double's range, and the others are not speeds. Each is refused before
// anything starts, and the feed is as it was: a plain `replay` then works.
TEST(PcapFeedCliTest, AnInvalidSpeedIsRefusedAndStartsNothing) {
    Harness h(/*speed=*/0);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    for (const char *speed : {"abc", "-1", "-0.5", "nan", "inf", "-inf", "1x", " 5", "5 ", "1e999", "+5", "0x10"}) {
        const auto answer = replay_at(h, speed);
        ASSERT_TRUE(answer) << speed;
        EXPECT_EQ(answer->status, CliStatus::FAILED) << speed;
        EXPECT_EQ(answer->text, std::format("replay: speed '{}' must be 0 (unpaced) or above", speed));
    }
    h.pump([] { return false; }, std::chrono::milliseconds(50));
    EXPECT_EQ(h.feed->state(), FeedState::READY);
    EXPECT_FALSE(h.gate->is_open());
    EXPECT_TRUE(status_of(h).ends_with("speed 0")) << status_of(h);

    const auto answer = replay_at(h, "");
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::OK);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
}

// A signed zero is a valid speed, and it must read as 0 in the reply and in the status.
TEST(PcapFeedCliTest, ANegativeZeroSpeedIsReportedAsZero) {
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    const auto answer = replay_at(h, "-0.0");
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::OK);
    EXPECT_TRUE(answer->text.starts_with("starts once READY at speed 0; LOADING")) << answer->text;
    const auto began = std::chrono::steady_clock::now();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_LT(since_s(began), 0.4);
    EXPECT_TRUE(status_of(h).ends_with("speed 0")) << status_of(h);
}

TEST(PcapFeedCliTest, ASpeedSentWhileLoadingIsKeptUntilReady) {
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    // Not polled yet, so still loading.
    const auto answer = replay_at(h, "0");
    ASSERT_TRUE(answer);
    EXPECT_TRUE(answer->text.starts_with("starts once READY at speed 0; LOADING")) << answer->text;
    const auto began = std::chrono::steady_clock::now();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_LT(since_s(began), 0.4);
    EXPECT_TRUE(status_of(h).ends_with("speed 0")) << status_of(h);
}

TEST(PcapFeedCliTest, TheLastSpeedBeforeTheStartWins) {
    Harness h(/*speed=*/5.0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(replay_at(h, "7"));
    ASSERT_TRUE(replay_at(h, "0"));
    const auto began = std::chrono::steady_clock::now();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_LT(since_s(began), 0.4);
    EXPECT_TRUE(status_of(h).ends_with("speed 0")) << status_of(h);
}

// START has no speed to say, so it must not undo one a client already gave through the CLI.
TEST(PcapFeedCliTest, AControlChannelStartKeepsASpeedTheCliGave) {
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(h.client->connected());
    ASSERT_TRUE(replay_at(h, "0"));
    h.client->start_replay();
    const auto began = std::chrono::steady_clock::now();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_LT(since_s(began), 0.4);
    EXPECT_TRUE(status_of(h).ends_with("speed 0")) << status_of(h);
}

TEST(PcapFeedCliTest, ASpeedAfterTheStartIsIgnored) {
    Harness h(/*speed=*/1.0, /*gap_ns=*/200'000'000ull);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    ASSERT_TRUE(replay_at(h, ""));
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::REPLAYING; }));
    const auto began = std::chrono::steady_clock::now();
    const auto during = replay_at(h, "1000");
    ASSERT_TRUE(during);
    EXPECT_EQ(during->status, CliStatus::OK);
    EXPECT_TRUE(during->text.starts_with("already replaying; speed 1000 ignored; REPLAYING")) << during->text;
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_GT(since_s(began), 0.4);   // still paced at 1x: tags 4..6 are 0.6 s on
    EXPECT_TRUE(status_of(h).ends_with("speed 1")) << status_of(h);

    const auto after = replay_at(h, "0");
    ASSERT_TRUE(after);
    EXPECT_EQ(after->status, CliStatus::OK);
    EXPECT_TRUE(after->text.starts_with("already finished; speed 0 ignored; FINISHED")) << after->text;
    EXPECT_TRUE(status_of(h).ends_with("speed 1")) << status_of(h);
}

TEST(PcapFeedCliTest, AFeedInErrorRefusesAReplayWithASpeedToo) {
    TempDir dir;
    PcapFeedConfig config;
    config.root = dir.path();
    config.end_ns = 100 * SEC;
    FakeFeed feed("fake", Venue::CME, config, {{0, "224.0.31.1", 14310, {}}}, std::make_shared<ReplayGate>());
    feed.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (feed.state() != FeedState::ERROR && std::chrono::steady_clock::now() < deadline) {
        feed.poll(wall_ns());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(feed.state(), FeedState::ERROR);
    const auto answer = cli_call(*feed.cliEndpoint(), CliCommandType::START_REPLAY, 0, "0");
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::FAILED);
    EXPECT_TRUE(answer->text.starts_with("cannot start; ERROR")) << answer->text;
    feed.stop();
}

TEST(PcapFeedCliTest, OtherCommandsAreRefused) {
    Harness h(/*speed=*/0);
    const auto answer = cli_call(*h.feed->cliEndpoint(), CliCommandType::REJECT_LOGON, 1, "X");
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::FAILED);
    EXPECT_EQ(answer->text, "reject_logon is not served here");
}

// A port already taken leaves no control thread, so the exchange thread answers: unanswered,
// the commands would time out and, 16 of them later, keep `pcap` busy for good.
TEST(PcapFeedCliTest, AFeedWhoseControlChannelFailedStillAnswers) {
    const PortHolder taken;
    ASSERT_NE(taken.port(), 0);
    TempDir dir;
    PcapFeedConfig config;
    config.root = dir.path();
    config.end_ns = 100 * SEC;
    config.control_port = taken.port();
    FakeFeed feed("taken", Venue::CME, config, {{0, "224.0.31.1", 14310, {}}}, std::make_shared<ReplayGate>());
    feed.start();
    ASSERT_EQ(feed.state(), FeedState::ERROR);

    std::atomic_bool run{true};
    std::thread exchange([&] {
        while (run.load()) {
            feed.poll(wall_ns());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const auto replay = cli_call(*feed.cliEndpoint(), CliCommandType::START_REPLAY);
    const auto status = cli_call(*feed.cliEndpoint(), CliCommandType::PCAP_STATUS);
    run = false;
    exchange.join();
    ASSERT_TRUE(replay);
    EXPECT_EQ(replay->status, CliStatus::FAILED);
    EXPECT_TRUE(replay->text.starts_with("cannot start; ERROR")) << replay->text;
    EXPECT_NE(replay->text.find("the control channel could not be started"), std::string::npos) << replay->text;
    ASSERT_TRUE(status);
    EXPECT_EQ(status->status, CliStatus::OK);
    EXPECT_TRUE(status->text.starts_with("ERROR")) << status->text;
    feed.stop();
}

TEST(PcapFeedTest, CaptureEndingBeforeTheBookIsBuiltIsAnError) {
    TempDir dir;
    write_pcap(dir.path() + "/inc.pcap", {{10 * SEC, "224.0.31.1", 14310, {1}}});
    write_pcap(dir.path() + "/snap.pcap", {{11 * SEC, "224.0.32.3", 15312, {7}}});  // never the end marker
    PcapFeedConfig config;
    config.end_ns = 100 * SEC;
    config.speed = 0;
    FakeFeed feed("fake", Venue::CME, config,
                  {{0, "224.0.31.1", 14310, {dir.path() + "/inc.pcap"}}, {1, "224.0.32.3", 15312, {dir.path() + "/snap.pcap"}}},
                  std::make_shared<ReplayGate>());
    feed.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (feed.state() != FeedState::ERROR && std::chrono::steady_clock::now() < deadline) {
        feed.poll(wall_ns());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(feed.state(), FeedState::ERROR);
    feed.stop();
}

#ifndef _WIN32
// Reading up to `begin` can take minutes on a day's capture, and the window's progress is 0
// all that time, so the status reports how far the reader has got.
TEST(PcapFeedCliTest, LoadingStatusShowsHowFarTheReaderIs) {
    TempDir dir;
    constexpr uint64_t FRAMES = 4000;
    constexpr uint64_t HELD = 2000;
    std::vector<TestFrame> inc;
    for (uint64_t i = 1; i <= FRAMES; ++i) {
        inc.push_back({i * SEC, "224.0.31.1", 14310, std::vector<uint8_t>(1000, 1)});
    }
    inc.push_back({10'200 * SEC, "224.0.31.1", 14310, {2}});
    const auto bytes = pcap_bytes(inc, dir.path() + "/scratch.pcap");
    write_pcap(dir.path() + "/snap.pcap", {{10'100 * SEC, "224.0.32.3", 15312, {SNAPSHOT_END}}});
    PcapFeedConfig config;
    config.begin_ns = 10'000 * SEC;
    config.end_ns = 20'000 * SEC;
    config.speed = 0;
    FakeFeed feed("fake", Venue::CME, config,
                  {{0, "224.0.31.1", 14310, {dir.path() + "/inc.pcap"}}, {1, "224.0.32.3", 15312, {dir.path() + "/snap.pcap"}}},
                  std::make_shared<ReplayGate>());
    // After the feed, so it goes first and ends the file, should a check fail before release().
    HeldCapture held(dir.path() + "/inc.pcap", bytes, 24 + HELD * ((bytes.size() - 24) / FRAMES));
    feed.start();

    auto status = [&] {
        const auto answer = cli_call(*feed.cliEndpoint(), CliCommandType::PCAP_STATUS);
        return answer ? answer->text : std::string();
    };
    // LOADING's first status, before any heartbeat, has no progress yet.
    EXPECT_TRUE(status().starts_with("LOADING 0.0%")) << status();

    // A heartbeat a second later carries it.
    std::string text;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        feed.poll(wall_ns());
        text = status();
        if (text.find(" - reading up to the window's begin: ") != std::string::npos) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(feed.state(), FeedState::LOADING);
    EXPECT_TRUE(text.starts_with("LOADING 0.0%, capture 1970-01-01T02:46:40.000Z")) << text;
    const auto at = text.find(" - reading up to the window's begin: ");
    ASSERT_NE(at, std::string::npos) << text;
    // e.g. "10.3%, at 1970-01-01T00:17:12.000Z": not yet there, and on the way.
    const std::string progress = text.substr(at + std::strlen(" - reading up to the window's begin: "));
    EXPECT_NE(progress.find("%, at 1970-01-01T00:"), std::string::npos) << progress;
    EXPECT_FALSE(progress.starts_with("0.0%")) << progress;
    EXPECT_FALSE(progress.starts_with("100.0%")) << progress;

    held.release();
    const auto ready_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (feed.state() != FeedState::READY && std::chrono::steady_clock::now() < ready_by) {
        feed.poll(wall_ns());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(feed.state(), FeedState::READY);
    // The progress message ends with LOADING.
    const auto ready = status();
    EXPECT_TRUE(ready.starts_with("READY")) << ready;
    EXPECT_EQ(ready.find("reading up to"), std::string::npos) << ready;
    feed.stop();
}
// A speed the feed accepted while it still loads shows in the status at once, not a heartbeat
// later and not only after the replay began.
TEST(PcapFeedCliTest, AStatusShowsAPendingSpeedWhileLoading) {
    TempDir dir;
    constexpr uint64_t FRAMES = 40;
    std::vector<TestFrame> inc;
    for (uint64_t i = 1; i <= FRAMES; ++i) {
        inc.push_back({i * SEC, "224.0.31.1", 14310, std::vector<uint8_t>(100, 1)});
    }
    inc.push_back({10'200 * SEC, "224.0.31.1", 14310, {2}});
    const auto bytes = pcap_bytes(inc, dir.path() + "/scratch.pcap");
    write_pcap(dir.path() + "/snap.pcap", {{10'100 * SEC, "224.0.32.3", 15312, {SNAPSHOT_END}}});
    PcapFeedConfig config;
    config.begin_ns = 10'000 * SEC;
    config.end_ns = 20'000 * SEC;
    config.speed = 1.0;
    FakeFeed feed("fake", Venue::CME, config,
                  {{0, "224.0.31.1", 14310, {dir.path() + "/inc.pcap"}}, {1, "224.0.32.3", 15312, {dir.path() + "/snap.pcap"}}},
                  std::make_shared<ReplayGate>());
    HeldCapture held(dir.path() + "/inc.pcap", bytes, 24 + (bytes.size() - 24) / FRAMES);
    feed.start();
    auto status = [&] {
        const auto answer = cli_call(*feed.cliEndpoint(), CliCommandType::PCAP_STATUS);
        return answer ? answer->text : std::string();
    };
    EXPECT_TRUE(status().ends_with("speed 1")) << status();

    const auto answer = cli_call(*feed.cliEndpoint(), CliCommandType::START_REPLAY, 0, "0");
    ASSERT_TRUE(answer);
    EXPECT_TRUE(answer->text.starts_with("starts once READY at speed 0; LOADING")) << answer->text;
    feed.poll(wall_ns());   // takes the speed, and says so
    EXPECT_EQ(feed.state(), FeedState::LOADING);
    EXPECT_TRUE(status().ends_with("speed 0")) << status();
    held.release();
    feed.stop();
}

#endif

TEST(PcapFeedTest, MissingFilesAreAnError) {
    TempDir dir;
    PcapFeedConfig config;
    config.root = dir.path();
    config.end_ns = 100 * SEC;
    FakeFeed feed("fake", Venue::CME, config, {{0, "224.0.31.1", 14310, {}}}, std::make_shared<ReplayGate>());
    feed.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (feed.state() != FeedState::ERROR && std::chrono::steady_clock::now() < deadline) {
        feed.poll(wall_ns());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(feed.state(), FeedState::ERROR);

    // The CLI can't start it, and says why.
    const auto answer = cli_call(*feed.cliEndpoint(), CliCommandType::START_REPLAY);
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, CliStatus::FAILED);
    EXPECT_TRUE(answer->text.starts_with("cannot start; ERROR")) << answer->text;
    EXPECT_NE(answer->text.find(" - "), std::string::npos) << answer->text;
    feed.stop();
}

// FEED_STATUS has room for 95 bytes of a message, so a long path used to fill it and hide the reason
// after it, on the CLI too. The CLI now carries MAX_MESSAGE; FEED_STATUS keeps its size.
TEST(PcapFeedCliTest, ALongMessageReachesTheCliPastTheSizeOfFeedStatus) {
    for (const size_t name_size : {size_t{120}, 2 * PcapControlServer::MAX_MESSAGE}) {
        TempDir dir;
        const std::string path = dir.path() + "/" + std::string(name_size, 'x') + ".pcap";
        PcapFeedConfig config;
        config.end_ns = 100 * SEC;
        FakeFeed feed("fake", Venue::CME, config, {{0, "224.0.31.1", 14310, {path}}}, std::make_shared<ReplayGate>());
        feed.start();
        Client client(feed.control_port());
        ASSERT_TRUE(client.connected());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!client.saw(FeedState::ERROR) && std::chrono::steady_clock::now() < deadline) {
            feed.poll(wall_ns());
            client.read();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(client.saw(FeedState::ERROR));

        const auto status = cli_call(*feed.cliEndpoint(), CliCommandType::PCAP_STATUS);
        ASSERT_TRUE(status);
        const size_t dash = status->text.find(" - ");
        ASSERT_NE(dash, std::string::npos) << status->text;
        const std::string message = status->text.substr(dash + 3);
        if (name_size < PcapControlServer::MAX_MESSAGE) {
            ASSERT_TRUE(message.starts_with(path + ": ")) << message;
            EXPECT_GT(message.size(), path.size() + 2) << "the reason is missing";
        } else {
            EXPECT_EQ(message, path.substr(0, PcapControlServer::MAX_MESSAGE));
        }
        const auto replay = cli_call(*feed.cliEndpoint(), CliCommandType::START_REPLAY);
        ASSERT_TRUE(replay);
        EXPECT_TRUE(replay->text.ends_with(" - " + message)) << replay->text;

        const FeedStatusMessage &sent = client.statuses.back();
        EXPECT_EQ(std::string_view(sent.message, strnlen(sent.message, sizeof(sent.message))),
                  path.substr(0, sizeof(sent.message) - 1));
        feed.stop();
    }
}

TEST(PcapFeedConfigTest, ParsesTimesAndRejectsBadConfig) {
    EXPECT_EQ(parse_utc_time_ns("2026-11-06T14:00:00Z"), 1793973600ull * SEC);
    EXPECT_EQ(parse_utc_time_ns("2026-11-06T14:00:00.5"), 1793973600ull * SEC + 500'000'000ull);
    EXPECT_THROW((void)parse_utc_time_ns("2026-11-06 14:00"), std::runtime_error);
    EXPECT_THROW((void)parse_utc_time_ns("2026-13-06T14:00:00Z"), std::runtime_error);
    EXPECT_THROW((void)parse_utc_time_ns("2026-02-31T14:00:00Z"), std::runtime_error);   // impossible date
    EXPECT_THROW((void)parse_utc_time_ns("2026-11-06T10:-5:00Z"), std::runtime_error);
    EXPECT_THROW((void)parse_utc_time_ns("1969-12-31T23:00:00Z"), std::runtime_error);
    EXPECT_THROW((void)parse_utc_time_ns("67562-11-06T14:00:00Z"), std::runtime_error);   // 2026 + 65536
    EXPECT_THROW((void)parse_utc_time_ns("2600-01-01T00:00:00Z"), std::runtime_error);    // past the ns count

    nlohmann::json ok = {{"begin", "2026-11-06T14:00:00Z"}, {"end", "2026-11-06T15:00:00Z"},
                         {"control_channel", {{"port", 7000}}}};
    const auto c = PcapFeedConfig::from_json(ok, "f");
    EXPECT_EQ(c.end_ns - c.begin_ns, 3600ull * SEC);
    EXPECT_EQ(c.speed, 1.0);
    EXPECT_EQ(c.control_port, 7000);

    auto no_control = ok;
    no_control.erase("control_channel");
    EXPECT_THROW((void)PcapFeedConfig::from_json(no_control, "f"), std::runtime_error);
    auto reversed = ok;
    reversed["end"] = "2026-11-06T13:00:00Z";
    EXPECT_THROW((void)PcapFeedConfig::from_json(reversed, "f"), std::runtime_error);
    for (const int port : {70000, -1}) {
        auto bad_port = ok;
        bad_port["control_channel"]["port"] = port;
        EXPECT_THROW((void)PcapFeedConfig::from_json(bad_port, "f"), std::runtime_error) << port;
    }
    auto negative = ok;
    negative["speed"] = -1;
    EXPECT_THROW((void)PcapFeedConfig::from_json(negative, "f"), std::runtime_error);
}

TEST(PcapFeedConfigTest, GroupsListTheirFilesOnWindows) {
    const nlohmann::json config = {{"live", {{"address", "224.0.31.1"}, {"port", 14310}}}};
    const std::pair<const char *, uint8_t> keys[] = {{"live", 0}};
#ifdef _WIN32
    EXPECT_THROW((void)parse_pcap_lines(config, keys), std::runtime_error);
#else
    EXPECT_TRUE(parse_pcap_lines(config, keys).front().paths.empty());   // found under pcap_root
#endif
    auto listed = config;
    listed["live"]["path"] = "a.pcap.zst";
    EXPECT_EQ(parse_pcap_lines(listed, keys).front().paths.size(), 1u);
}

TEST(PcapFeedTest, StartOpensTheGateEvenWhenTheSyncConsumedTheLastPacket) {
    // Two incrementals, then the snapshot marker as the capture's final packet.
    Harness h(/*speed=*/0, /*gap_ns=*/SEC, /*incrementals=*/2);
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::READY; }));
    h.client->start_replay();
    ASSERT_TRUE(h.pump([&] { return h.feed->state() == FeedState::FINISHED; }));
    EXPECT_TRUE(h.gate->is_open());
}

TEST(ReplayGateTest, IsOpenOnlyForFramesWrittenAfterItOpened) {
    uint64_t write_position = 40;
    ReplayGate gate([&] { return write_position; });
    EXPECT_FALSE(gate.is_open_at(100));
    gate.open();
    write_position = 90;
    EXPECT_FALSE(gate.is_open_at(39));   // queued while the book was built
    EXPECT_TRUE(gate.is_open_at(40));
    EXPECT_TRUE(gate.is_open_at(500));
    gate.open();   // again: the position it recorded is kept
    EXPECT_FALSE(gate.is_open_at(39));
    EXPECT_FALSE(ReplayGate().is_open_at(0));
}

TEST(ReplayGateViewTest, PublishesOnceTheGateIsOpenForTheFrameBeingRead) {
    ReplayGateView none;
    EXPECT_TRUE(none.publishing());   // no gate: everything is published
    EXPECT_FALSE(none.opened_now());

    uint64_t write_position = 10;
    auto gate = std::make_shared<ReplayGate>([&] { return write_position; });
    ReplayGateView view;
    view.set(gate);
    EXPECT_TRUE(view.gated());
    EXPECT_FALSE(view.publishing());
    gate->open();
    view.set_position(9);
    EXPECT_FALSE(view.opened_now());   // still reading frames from before it opened
    view.set_position(10);
    EXPECT_TRUE(view.opened_now());
    EXPECT_TRUE(view.publishing());
    EXPECT_FALSE(view.opened_now());   // only once
}

TEST(PcapExchangeTest, HelpersReadTheInstanceConfig) {
    using namespace slick::sim::exch;
    const nlohmann::json on = {{"md_feeds", {{{"type", "t_pcap"}, {"control_channel", {{"port", 7000}}}}}}};
    nlohmann::json off = on;
    off["md_feeds"][0]["enabled"] = false;
    EXPECT_TRUE(has_enabled_feed(on, "t_pcap"));
    EXPECT_FALSE(has_enabled_feed(off, "t_pcap"));
    EXPECT_FALSE(has_enabled_feed(on, "other"));

    std::unordered_map<uint16_t, std::string> ports;
    claim_pcap_control_ports(ports, on, "t_pcap", "a", "t");
    EXPECT_THROW(claim_pcap_control_ports(ports, on, "t_pcap", "b", "t"), std::runtime_error);
    claim_pcap_control_ports(ports, off, "t_pcap", "b", "t");   // a disabled feed claims nothing

    EXPECT_NO_THROW(reject_pcap_with_live_feeds(true, 0, "t", "segment", "a"));
    EXPECT_NO_THROW(reject_pcap_with_live_feeds(false, 2, "t", "segment", "a"));
    EXPECT_THROW(reject_pcap_with_live_feeds(true, 1, "t", "segment", "a"), std::runtime_error);

    struct Event { uint64_t transact_time; };
    struct Feed { uint64_t event_time_ns() const { return 77; } };
    const Feed feed;
    EXPECT_EQ(replay_stamped(Event{5}, &feed).transact_time, 77u);
    EXPECT_EQ(replay_stamped(Event{5}, static_cast<const Feed *>(nullptr)).transact_time, 5u);
}
