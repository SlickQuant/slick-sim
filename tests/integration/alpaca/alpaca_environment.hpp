#pragma once

#include "harness/sim_harness.hpp"

#include <alpaca/data/orderbook.hpp>
#include <alpaca/data/quote.hpp>
#include <alpaca/data/trade.hpp>
#include <alpaca/streaming/data_stream_base.hpp>
#include <alpaca/streaming/stream_base.hpp>
#include <alpaca/trading_client.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace slick::sim::integration::alpaca_e2e {

struct Paths {
    std::string sim_binary;
    std::string config_template;
    std::string work_directory;
};

/// `--sim`, `--config`, `--workdir`, or SLICK_SIM_BINARY, SLICK_SIM_CONFIG_TEMPLATE and
/// SLICK_SIM_INTEGRATION_WORKDIR.
Paths parse_paths(int argc, char** argv);

/// One simulator from config/alpaca_self_contained.json, shared by every test. Each test trades
/// its own asset (appended to the sample's), so books and positions never leak between tests.
class AlpacaEnvironment : public ::testing::Environment {
public:
    explicit AlpacaEnvironment(Paths paths) : paths_(std::move(paths)) {}

    void SetUp() override;
    void TearDown() override;

    bool ok() const { return ok_; }
    const std::string& error() const { return error_; }
    const Paths& paths() const { return paths_; }
    SimHarness& sim() { return sim_; }

    std::string rest_url() const;
    /// `ws://127.0.0.1:<gateway>/stream`
    std::string trade_stream_url() const;
    /// `ws://127.0.0.1:<publisher><path>`
    std::string data_url(std::string_view path) const;

    /// A client for `user` (alice, bob, carol, dave or erin) that never retries.
    std::unique_ptr<::alpaca::trading_client> client(const std::string& user) const;

private:
    Paths paths_;
    SimHarness sim_;
    bool ok_ = false;
    std::string error_;
};

/// JSON pointers to the gateway's and the publisher's ports, in that order.
const std::vector<std::string>& port_slots();

AlpacaEnvironment& env();
void set_environment(AlpacaEnvironment* environment);

::alpaca::credentials creds(const std::string& user);

/// Thread-safe list the streams' service threads append to and tests wait on.
template <typename T>
class Inbox {
public:
    void push(T value) {
        {
            std::lock_guard lock(mutex_);
            items_.push_back(std::move(value));
        }
        cv_.notify_all();
    }

    /// The first item matching `match`, or nullopt after `timeout`.
    std::optional<T> wait_for(const std::function<bool(const T&)>& match,
                              std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        std::unique_lock lock(mutex_);
        std::optional<T> found;
        cv_.wait_for(lock, timeout, [&] {
            for (const auto& item : items_) {
                if (match(item)) {
                    found = item;
                    return true;
                }
            }
            return false;
        });
        return found;
    }

    std::vector<T> snapshot() const {
        std::lock_guard lock(mutex_);
        return items_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<T> items_;
};

/// trade_update_stream with a URL: the SDK's hard-codes Alpaca's host. Same protocol as the SDK's
/// own (listen on ready, authorization ack, trade_updates payloads).
class TradeUpdates : public ::alpaca::detail::stream_base {
public:
    TradeUpdates(const std::string& url, ::alpaca::credentials creds);
    ~TradeUpdates() override { shutdown(); }

    Inbox<::alpaca::trade_update> updates;
    Inbox<::alpaca::stream_error> errors;
    /// Set once the server echoed the listen request.
    std::atomic_bool listening{false};

    /// connect() and wait for the listening echo.
    bool start();

protected:
    void on_ready() override;
    void handle_payload(const nlohmann::json& payload) override;
};

/// crypto_data_stream with a URL. Records every t/q/o message as (type, json).
class CryptoData : public ::alpaca::detail::data_stream_base {
public:
    CryptoData(const std::string& url, ::alpaca::credentials creds);
    ~CryptoData() override { shutdown(); }

    void subscribe_orderbooks(const std::vector<std::string>& symbols) { subscribe("orderbooks", symbols); }
    void subscribe_quotes(const std::vector<std::string>& symbols) { subscribe("quotes", symbols); }

    Inbox<std::pair<std::string, ::alpaca::orderbook>> books;
    Inbox<std::pair<std::string, ::alpaca::quote>> quotes;

protected:
    void dispatch(std::string_view type, const nlohmann::json& message) override;
};

#define REQUIRE_ALPACA_ENVIRONMENT() \
    ASSERT_TRUE(::slick::sim::integration::alpaca_e2e::env().ok()) << ::slick::sim::integration::alpaca_e2e::env().error()

}  // namespace slick::sim::integration::alpaca_e2e
