#pragma once

#include "process.hpp"

#include "common/control_messages.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace slick::sim::integration {

using CliCommand = slick::sim::CliCommandType;

struct CliReply {
    bool ok = false;
    std::string text;

    /// One line per endpoint, as "endpoint: answer".
    bool contains(std::string_view needle) const { return text.find(needle) != std::string::npos; }
};

/// One running `slick-sim`, configured from the checked-in template with free ports and per-test
/// overrides.
///
/// Each suite starts from its venue's checked-in sample (`config/coinbase_self_contained.json`,
/// `config/alpaca_self_contained.json`) instead of building a config from scratch. A broken sample
/// configuration therefore also fails the suite.
class SimHarness {
public:
    SimHarness() = default;
    ~SimHarness();

    SimHarness(const SimHarness&) = delete;
    SimHarness& operator=(const SimHarness&) = delete;

    /// JSON pointers to Coinbase's REST, WebSocket and market-data ports, the default slots.
    static const std::vector<std::string>& coinbase_ports();

    /// Puts a free port at each of `port_slots` and at `/cli/port`, then waits for all of them.
    bool start(const std::string& sim_binary,
               const std::string& config_template_path,
               const std::string& work_directory,
               const nlohmann::json& overrides,
               std::string& error,
               const std::vector<std::string>& port_slots = coinbase_ports());

    /// Asks the CLI for SHUTDOWN and waits for the process to exit on its own.
    bool stop(std::chrono::milliseconds timeout = std::chrono::seconds(15));

    CliReply cli(CliCommand command,
                 std::string_view target,
                 std::string_view argument = {},
                 uint8_t flag = 0,
                 std::chrono::milliseconds timeout = std::chrono::seconds(5));

    bool running();
    int exit_code() const { return process_.exit_code(); }
    uint32_t pid() const { return process_.pid(); }
    /// The simulator process, for tests that stop it and wait themselves.
    ChildProcess& process() { return process_; }
    /// The port start() put at `port_slots[slot]`, 0 past the end.
    uint16_t port(size_t slot) const { return slot < ports_.size() ? ports_[slot] : 0; }
    uint16_t rest_port() const { return port(0); }
    uint16_t ws_port() const { return port(1); }
    uint16_t md_port() const { return port(2); }
    uint16_t cli_port() const { return cli_port_; }
    const std::string& work_directory() const { return work_directory_; }
    const std::string& config_path() const { return config_path_; }

    /// `logs/slick-sim.log`, always written by the simulator.
    std::string log() const;
    /// Polls the log until `needle` appears at or after byte `from`. A line can land after the reply
    /// that caused it: the logger writes on its own thread, and each gateway logs its own reports.
    bool wait_for_log(std::string_view needle,
                      size_t from = 0,
                      std::chrono::milliseconds timeout = std::chrono::seconds(10)) const;
    /// The process's own stdout and stderr, for failures before logging starts.
    std::string stdio_text() const;

private:
    ChildProcess process_;
    std::string work_directory_;
    std::string config_path_;
    std::vector<uint16_t> ports_;
    uint16_t cli_port_ = 0;
};

/// Deep-merges `overrides` into `base`, object by object.
void merge_json(nlohmann::json& base, const nlohmann::json& overrides);

}  // namespace slick::sim::integration
