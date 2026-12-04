#include "pcap_control_server.hpp"
#include "pcap_replay_source.hpp"
#include <slick/logger.hpp>
#include <utils/timestamp.hpp>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>

namespace slick::sim::md_feed {

std::string format_utc_ns(uint64_t ns) {
    // Not the uint64_t overload: it guesses the unit from the magnitude.
    return utils::format_timestamp_iso8601(std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(ns))));
}

namespace {

/// Appends `status` as one line: state, progress, capture time, window, speed, `message`.
void describe(const FeedStatusMessage &status, std::string_view message, std::string &out) {
    // Copies: a packed field cannot bind to std::format's references.
    const FeedState state = status.state;
    const unsigned permille = status.progress_permille;
    const uint64_t current_ns = status.current_ns;
    const uint64_t begin_ns = status.begin_ns;
    const uint64_t end_ns = status.end_ns;
    const double speed = status.speed;
    std::format_to(std::back_inserter(out), "{} {}.{}%, capture {}, window {}..{}, speed {}", to_string(state),
                   permille / 10, permille % 10, format_utc_ns(current_ns), format_utc_ns(begin_ns),
                   format_utc_ns(end_ns), speed);
    if (!message.empty()) {
        out += " - ";
        out += message;
    }
}

}   // namespace

PcapControlServer::PcapControlServer(std::string name, const slick::socket::TCPServerConfig &config,
                                     std::string cli_name)
    : Server(name, config)
    , name_(std::move(name))
    , cli_(std::move(cli_name))
{
}

PcapControlServer::~PcapControlServer() {
    stop();
}

bool PcapControlServer::start() {
    if (!Server::start()) {
        LOG_ERROR("{} control channel failed to start on port {}", name_, Server::port());
        return false;
    }
    LOG_INFO("{} control channel listening on port {}", name_, Server::port());
    return true;
}

void PcapControlServer::stop() {
    Server::stop();
}

void PcapControlServer::publish_status(const FeedStatusMessage &status, std::string_view message) {
    const auto index = outbox_.reserve();
    StatusSlot &slot = *outbox_[index];
    std::memcpy(slot.bytes, &status, sizeof(status));
    slot.message_size = static_cast<uint16_t>(
        cli::cut_text(message, sizeof(slot.message)).copy(slot.message, sizeof(slot.message)));
    outbox_.publish(index);
    cli_.changed();
}

void PcapControlServer::onClientConnected(int client_id, const std::string &client_address) {
    LOG_INFO("{} control channel: connection {} from {}", name_, client_id, client_address);
    // Deliver what is queued to the clients already here, so that last_status_ is current
    // and this client is not sent a stale state followed by the newer ones.
    deliver();
    clients_.insert(client_id);
    if (last_status_) {
        Server::send_data(client_id, last_status_->bytes, sizeof(last_status_->bytes));
    }
}

void PcapControlServer::onClientDisconnected(int client_id) {
    LOG_INFO("{} control channel: connection {} closed", name_, client_id);
    clients_.erase(client_id);
    streams_.erase(client_id);
}

void PcapControlServer::onClientData(int client_id, const uint8_t *data, size_t length) {
    const bool ok = streams_.feed(client_id, data, length, [this](const ControlHeader &header, const uint8_t *) {
        if (header.type != ControlMessageType::START || header.length != sizeof(StartMessage)) {
            return false;
        }
        request_start();
        return true;
    });
    if (!ok) {
        LOG_WARN("{} control channel: malformed message from connection {}, closing it", name_, client_id);
        Server::disconnect_client(client_id);
    }
}

void PcapControlServer::onPoll() {
    deliver();
    cli_.serve([this](const cli::Command &command, std::string &out) { return serve_cli(command, out); });
}

void PcapControlServer::deliver() {
    for (;;) {
        auto [slot, size] = outbox_.read(outbox_cursor_);
        if (slot == nullptr) {
            return;
        }
        last_status_ = *slot;
        for (int client : clients_) {
            Server::send_data(client, slot->bytes, sizeof(slot->bytes));
        }
    }
}

bool PcapControlServer::serve_cli(const cli::Command &command, std::string &out) {
    // Again, now that the command is in: a status published before it was posted is
    // visible from here on, so the answer is never older than the command.
    deliver();
    // Zero is IDLE, for the moment before the first status.
    FeedStatusMessage status{};
    std::string_view message;
    if (last_status_) {
        std::memcpy(&status, last_status_->bytes, sizeof(status));
        message = {last_status_->message, last_status_->message_size};
    }
    switch (command.command) {
    case CliCommandType::PCAP_STATUS:
    case CliCommandType::WATCH_STATUS:
        describe(status, message, out);
        return true;
    case CliCommandType::START_REPLAY: {
        // The argument is a speed, in place of the configured one. None keeps the configured.
        std::optional<double> speed;
        if (const auto text = command.arg_view(); !text.empty()) {
            // strtod, not floating-point from_chars: libc++ marks that unavailable below macOS 26.
            // strtod is looser: it skips leading blanks, takes a '+', and reads hex, inf and nan.
            // from_chars took none of those, so only a plain decimal form gets to it.
            const std::string copy(text);
            const bool plain = (copy[0] != '+') && copy.find_first_not_of("0123456789.eE+-") == std::string::npos;
            char *end = nullptr;
            const double value = plain ? std::strtod(copy.c_str(), &end) : 0.0;
            if (!plain || end != copy.c_str() + copy.size() || !ReplayPacer::valid_speed(value)) {
                out = std::format("replay: speed '{}' must be 0 (unpaced) or above", text);
                return false;
            }
            speed = ReplayPacer::canonical_speed(value);
        }
        const std::string at = speed ? std::format(" at speed {}", *speed) : std::string();
        const std::string ignored = speed ? std::format("; speed {} ignored", *speed) : std::string();
        switch (status.state) {
        case FeedState::ERROR:
            out = "cannot start; ";
            describe(status, message, out);
            return false;
        case FeedState::READY: out = "starting" + at + "; "; break;
        case FeedState::REPLAYING: out = "already replaying" + ignored + "; "; break;
        case FeedState::FINISHED: out = "already finished" + ignored + "; "; break;
        default: out = "starts once READY" + at + "; "; break;
        }
        // Even once started: the exchange thread ignores it then, as it does a second START.
        if (speed && status.state != FeedState::REPLAYING && status.state != FeedState::FINISHED) {
            request_start(*speed);
        } else {
            request_start();
        }
        describe(status, message, out);
        return true;
    }
    default:
        return cli::refuse_unserved(command, out);
    }
}

}   // namespace slick::sim::md_feed
