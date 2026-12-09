// SimHarness itself. The suite's environment starts its simulator once, so a restart is only
// covered here.

#include "alpaca_environment.hpp"
#include "harness/rest_probe.hpp"

#include <alpaca/streaming/stock_data_stream.hpp>

#include <chrono>
#include <format>
#include <string>

using namespace std::chrono_literals;
using namespace slick::sim::integration;
using namespace slick::sim::integration::alpaca_e2e;

// ChildProcess kept the first child's exit flag, so the restarted simulator read as exited: stop()
// skipped its shutdown and the process outlived the suite.
TEST(AlpacaHarness, StopsARestartedSimulator) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto& paths = env().paths();
    SimHarness sim;
    for (int run = 0; run < 2; ++run) {
        std::string error;
        ASSERT_TRUE(sim.start(paths.sim_binary, paths.config_template, paths.work_directory + "-restart", {}, error,
                              port_slots()))
            << error;
        EXPECT_TRUE(sim.running()) << "run " << run;
        EXPECT_TRUE(sim.cli(CliCommand::GET_VERSION, "sim").ok) << "run " << run;
        EXPECT_TRUE(sim.stop()) << "run " << run;
        EXPECT_FALSE(sim.cli(CliCommand::GET_VERSION, "sim", {}, 0, 500ms).ok) << "run " << run << " still answers";
    }
}

// The market-data publisher closed only its listener on stop. A connected client kept its loop, and
// so the process, running until the client hung up.
TEST(AlpacaHarness, StopsWithClientsConnected) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto& paths = env().paths();
    SimHarness sim;
    std::string error;
    ASSERT_TRUE(sim.start(paths.sim_binary, paths.config_template, paths.work_directory + "-clients", {}, error,
                          port_slots()))
        << error;
    ::alpaca::stock_data_stream stocks(creds("alice"), std::format("ws://127.0.0.1:{}/v2/iex", sim.port(1)));
    stocks.set_reconnect_policy({.enabled = false});
    ASSERT_TRUE(stocks.connect(5s));
    CryptoData crypto(std::format("ws://127.0.0.1:{}/v1beta3/crypto/us", sim.port(1)), creds("alice"));
    ASSERT_TRUE(crypto.connect(5s));
    TradeUpdates trades(std::format("ws://127.0.0.1:{}/stream", sim.port(0)), creds("alice"));
    ASSERT_TRUE(trades.start());

    EXPECT_TRUE(sim.stop(5s)) << "the simulator waited for its clients to hang up";
}

// end() waited up to 16 s for a close frame that a stalled peer never sends, and an idle connection
// that never upgraded held its server for the 10 s HTTP timeout.
TEST(AlpacaHarness, StopsWithStalledPeers) {
    REQUIRE_ALPACA_ENVIRONMENT();
    const auto& paths = env().paths();
    SimHarness sim;
    std::string error;
    ASSERT_TRUE(sim.start(paths.sim_binary, paths.config_template, paths.work_directory + "-stalled", {}, error,
                          port_slots()))
        << error;
    const auto gateway = std::format("127.0.0.1:{}", sim.port(0));
    const auto publisher = std::format("127.0.0.1:{}", sim.port(1));
    // A server accepts in order, so an upgrade answered on a port shows the idle peer before it is in.
    StalledPeer idle_gateway(gateway);
    StalledPeer idle_publisher(publisher);
    StalledPeer stream(gateway, websocketUpgrade(gateway, "/stream"));
    StalledPeer stocks(publisher, websocketUpgrade(publisher, "/v2/iex"));
    ASSERT_TRUE(idle_gateway.connected());
    ASSERT_TRUE(idle_publisher.connected());
    ASSERT_TRUE(stream.reply().starts_with("HTTP/1.1 101")) << stream.reply();
    ASSERT_TRUE(stocks.reply().starts_with("HTTP/1.1 101")) << stocks.reply();

    EXPECT_TRUE(sim.stop(5s)) << "the simulator waited for a stalled peer";
}
