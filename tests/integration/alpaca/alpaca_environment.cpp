#include "alpaca_environment.hpp"

#include "harness/args.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

namespace slick::sim::integration::alpaca_e2e {

using json = nlohmann::json;

namespace {

AlpacaEnvironment* g_environment = nullptr;

/// One asset per test, after the sample's own, so no two tests share a book or a position.
json test_assets() {
    json assets = json::array();
    for (const char* symbol : {"ORDR", "XING", "REPL", "CNCL", "CLOS", "QUOT", "REJT", "SELF", "SHRD"}) {
        assets.push_back({{"symbol", symbol}, {"name", std::string(symbol) + " test stock"}});
    }
    assets.push_back({{"symbol", "SOL/USD"},
                      {"name", "Solana / US Dollar"},
                      {"min_order_size", "0.01"},
                      {"min_trade_increment", "0.01"},
                      {"price_increment", "0.01"}});
    return assets;
}

}  // namespace

Paths parse_paths(int argc, char** argv) {
    Paths paths;
    paths.sim_binary = argument_or_env(argc, argv, "--sim", "SLICK_SIM_BINARY");
    paths.config_template = argument_or_env(argc, argv, "--config", "SLICK_SIM_CONFIG_TEMPLATE");
    paths.work_directory = argument_or_env(argc, argv, "--workdir", "SLICK_SIM_INTEGRATION_WORKDIR");
    if (paths.work_directory.empty()) {
        paths.work_directory = (std::filesystem::current_path() / ".integration-alpaca").string();
    }
    return paths;
}

const std::vector<std::string>& port_slots() {
    static const std::vector<std::string> slots = {
        "/exchanges/alpaca/order_gateway/port",
        "/exchanges/alpaca/md_publisher/port",
    };
    return slots;
}

AlpacaEnvironment& env() {
    return *g_environment;
}

void set_environment(AlpacaEnvironment* environment) {
    g_environment = environment;
}

::alpaca::credentials creds(const std::string& user) {
    return {user, user + "-secret"};
}

void AlpacaEnvironment::SetUp() {
    if (paths_.sim_binary.empty() || paths_.config_template.empty()) {
        error_ = "missing --sim/--config (or SLICK_SIM_BINARY, SLICK_SIM_CONFIG_TEMPLATE); run through "
                 "ctest or pass them explicitly";
        return;
    }
    json sample;
    try {
        std::ifstream in(paths_.config_template);
        sample = json::parse(in);
    } catch (const std::exception& e) {
        error_ = std::format("cannot read {}: {}", paths_.config_template, e.what());
        return;
    }
    // merge_json replaces arrays, so the override carries the sample's assets too.
    json assets = sample["exchanges"]["alpaca"].value("assets", json::array());
    for (auto& asset : test_assets()) {
        assets.push_back(std::move(asset));
    }
    // dave and erin trade alone in the cancel-all and close-position tests.
    const json api_keys = {{"dave", "dave-secret"}, {"erin", "erin-secret"}};
    const json overrides = {{"exchanges", {{"alpaca", {{"assets", assets}, {"api_keys", api_keys}}}}}};

    std::string error;
    if (!sim_.start(paths_.sim_binary, paths_.config_template, paths_.work_directory, overrides, error,
                    port_slots())) {
        error_ = "the simulator did not start:\n" + error;
        return;
    }
    ok_ = true;
}

void AlpacaEnvironment::TearDown() {
    if (!ok_) {
        sim_.stop();
        return;
    }
    if (!sim_.stop()) {
        std::fprintf(stderr, "the simulator did not stop cleanly (exit %d)\n%s\n%s\n", sim_.exit_code(),
                     sim_.stdio_text().c_str(), sim_.log().c_str());
    }
}

std::string AlpacaEnvironment::rest_url() const {
    return std::format("http://127.0.0.1:{}", sim_.port(0));
}

std::string AlpacaEnvironment::trade_stream_url() const {
    return std::format("ws://127.0.0.1:{}/stream", sim_.port(0));
}

std::string AlpacaEnvironment::data_url(std::string_view path) const {
    return std::format("ws://127.0.0.1:{}{}", sim_.port(1), path);
}

std::unique_ptr<::alpaca::trading_client> AlpacaEnvironment::client(const std::string& user) const {
    // No rate limit, and no retry: a retried submit would hide a 5xx the simulator must never send.
    auto client = std::make_unique<::alpaca::trading_client>(creds(user), rest_url(), 0);
    client->set_retry_policy({1, 0, 0});
    return client;
}

TradeUpdates::TradeUpdates(const std::string& url, ::alpaca::credentials creds)
    : stream_base(url, std::move(creds)) {
    set_reconnect_policy({.enabled = false});
}

bool TradeUpdates::start() {
    if (!connect(std::chrono::seconds(5))) {
        return false;
    }
    // connect() returns on the authorization ack; listen goes out after it.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!listening.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return listening.load();
}

void TradeUpdates::on_ready() {
    send(R"({"action":"listen","data":{"streams":["trade_updates"]}})");
}

void TradeUpdates::handle_payload(const json& payload) {
    if (!payload.is_object()) {
        return;
    }
    const auto stream = payload.value("stream", std::string());
    const auto data = payload.find("data");
    if (data == payload.end() || !data->is_object()) {
        return;
    }
    if (stream == "authorization") {
        const auto status = data->value("status", std::string());
        if (status == "authorized") {
            mark_ready();
        } else {
            ::alpaca::stream_error error{401, status};
            errors.push(error);
            report_error(error);
        }
    } else if (stream == "listening") {
        const auto streams = data->value("streams", json::array());
        listening = std::find(streams.begin(), streams.end(), "trade_updates") != streams.end();
    } else if (stream == "trade_updates") {
        ::alpaca::trade_update update;
        from_json(*data, update);
        updates.push(std::move(update));
    } else if (stream == "error") {
        errors.push({0, data->value("error_message", std::string())});
    }
}

CryptoData::CryptoData(const std::string& url, ::alpaca::credentials creds)
    : data_stream_base(url, std::move(creds)) {
    set_reconnect_policy({.enabled = false});
}

void CryptoData::dispatch(std::string_view type, const json& message) {
    const auto symbol = message.value("S", std::string());
    if (type == "o") {
        ::alpaca::orderbook book;
        from_json(message, book);
        books.push({symbol, std::move(book)});
    } else if (type == "q") {
        ::alpaca::quote quote;
        from_json(message, quote);
        quotes.push({symbol, std::move(quote)});
    }
}

}  // namespace slick::sim::integration::alpaca_e2e
