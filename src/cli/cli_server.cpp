// First: slick-socket logs only through LOG_* macros defined before it is included.
#include <slick/logger.hpp>
#include "cli_server.hpp"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <format>
#include <iterator>
#include <thread>

namespace slick::sim::cli {

namespace {

std::string_view field(const char *text, size_t size) {
    return {text, strnlen(text, size)};
}

/// Every command has a name, so a new one is known as soon as to_string() names it.
bool known(CliCommandType command) {
    return std::string_view(to_string(command)) != "unknown";
}

}   // namespace

CliServer::CliServer(const slick::socket::TCPServerConfig &config, std::chrono::milliseconds reply_timeout)
    : Server("CLI", config)
    , reply_timeout_(reply_timeout)
{
}

CliServer::~CliServer() {
    stop();
}

void CliServer::add_endpoints(const std::string &group, const std::vector<CliEndpoint *> &endpoints) {
    auto route = [this](std::string_view target, size_t index) {
        if (target.empty()) {
            return;
        }
        if (target.size() > sizeof(CliRequestMessage::target)) {
            LOG_WARN("CLI: target {} is longer than a request can name", target);
        }
        auto it = targets_.find(target);
        if (it == targets_.end()) {
            it = targets_.emplace(std::string(target), std::vector<size_t>{}).first;
        }
        if (std::find(it->second.begin(), it->second.end(), index) == it->second.end()) {
            it->second.push_back(index);
        }
    };
    for (CliEndpoint *endpoint : endpoints) {
        auto found = std::find(endpoints_.begin(), endpoints_.end(), endpoint);
        const auto index = static_cast<size_t>(found - endpoints_.begin());
        if (found == endpoints_.end()) {
            endpoints_.push_back(endpoint);
        }
        route(group, index);
        const std::string_view name = endpoint->name();
        for (size_t slash = name.find('/'); slash != std::string_view::npos; slash = name.find('/', slash + 1)) {
            route(name.substr(0, slash), index);
        }
        route(name, index);
    }
}

bool CliServer::start() {
    if (!Server::start()) {
        LOG_ERROR("CLI failed to start on port {}", Server::port());
        return false;
    }
    LOG_INFO("CLI listening on port {}, {} targets", Server::port(), targets_.size());
    return true;
}

void CliServer::stop() {
    Server::stop();
}

void CliServer::flush(std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (pending_count_.load(std::memory_order_acquire) != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void CliServer::onClientConnected(int client_id, const std::string &client_address) {
    LOG_INFO("CLI: connection {} from {}", client_id, client_address);
    clients_[client_id];
}

void CliServer::onClientDisconnected(int client_id) {
    LOG_INFO("CLI: connection {} closed", client_id);
    streams_.erase(client_id);
    auto it = clients_.find(client_id);
    if (it == clients_.end()) {
        return;
    }
    // The answer still comes; it just has no one to go to.
    if (auto pending = pending_.find(it->second.ticket); pending != pending_.end()) {
        pending->second.client_id = -1;
    }
    clients_.erase(it);
    // A refresh still under way finds its watch gone, and is dropped.
    for (auto watch = watches_.begin(); watch != watches_.end();) {
        watch->second.clients.erase(client_id);
        watch = watch->second.clients.empty() ? watches_.erase(watch) : std::next(watch);
    }
}

void CliServer::onClientData(int client_id, const uint8_t *data, size_t length) {
    auto it = clients_.find(client_id);
    if (it == clients_.end()) {
        return;
    }
    auto &client = it->second;
    const bool ok = streams_.feed(client_id, data, length,
                                  [&client](const ControlHeader &header, const uint8_t *message) {
        if (header.type != ControlMessageType::CLI_REQUEST || header.length != sizeof(CliRequestMessage) ||
            client.waiting.size() >= MAX_WAITING) {
            return false;
        }
        std::memcpy(&client.waiting.emplace_back(), message, sizeof(CliRequestMessage));
        return true;
    });
    if (!ok) {
        LOG_WARN("CLI: malformed message or too many requests from connection {}, closing it", client_id);
        client.waiting.clear();
        Server::disconnect_client(client_id);
        return;
    }
    dispatch(client_id);
}

void CliServer::onPoll() {
    for (size_t i = 0; i < endpoints_.size(); ++i) {
        endpoints_[i]->take_replies([this, i](uint64_t ticket, CliStatus status, std::string_view text) {
            on_reply(i, ticket, status, text);
        });
    }
    refresh_watches();
    if (pending_.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    expired_.clear();
    for (const auto &[ticket, pending] : pending_) {
        if (now >= pending.deadline) {
            expired_.push_back(ticket);
        }
    }
    for (uint64_t ticket : expired_) {
        finish(ticket);
    }
}

void CliServer::dispatch(int client_id) {
    auto it = clients_.find(client_id);
    if (it == clients_.end()) {
        return;
    }
    auto &client = it->second;
    while (client.ticket == 0 && !client.waiting.empty()) {
        const CliRequestMessage request = client.waiting.front();
        client.waiting.pop_front();
        const auto target = field(request.target, sizeof(request.target));
        const auto arg = field(request.arg, sizeof(request.arg));
        // Copies: a packed field cannot bind to the logger's references.
        const uint32_t request_id = request.request_id;
        const int flag = request.flag;
        SLICK_LOGGER_LOG_IF_ENABLED(log_level(request.command), "CLI: connection {} request {}: {} {} {}{}{}",
                                    client_id, request_id, target, to_string(request.command), flag,
                                    arg.empty() ? "" : " ", arg);

        const auto answer = [&](std::string_view text) {
            send_reply(client_id, request.request_id, CliStatus::OK, text);
        };
        switch (request.command) {
        case CliCommandType::LIST_TARGETS: answer(list_targets()); continue;
        case CliCommandType::LIST_FEEDS: answer(feeds_); continue;
        case CliCommandType::GET_VERSION: answer(version_); continue;
        default: break;
        }
        if (!known(request.command)) {
            send_reply(client_id, request.request_id, CliStatus::FAILED,
                       std::format("unknown command {}", static_cast<int>(request.command)));
            continue;
        }
        auto route = targets_.find(target);
        if (route == targets_.end()) {
            send_reply(client_id, request.request_id, CliStatus::FAILED,
                       std::format("unknown target '{}'; ask for the targets", target));
            continue;
        }
        const auto &indices = route->second;
        if (busy(indices)) {
            send_reply(client_id, request.request_id, CliStatus::FAILED, std::format("'{}' is busy", target));
            continue;
        }

        Command command{0, request.command, request.flag, {}, false};
        std::memcpy(command.arg, request.arg, sizeof(command.arg));
        Pending pending{client_id, request.request_id};
        if (request.command == CliCommandType::WATCH_STATUS) {
            // Read before posting, so a change after it gets asked again.
            pending.watch = route->first;
            for (size_t index : indices) {
                pending.seen.push_back(endpoints_[index]->changes());
            }
        }
        client.ticket = post(indices, command, std::move(pending));
    }
}

bool CliServer::busy(const std::vector<size_t> &endpoints) const {
    return std::any_of(endpoints.begin(), endpoints.end(), [this](size_t i) { return endpoints_[i]->busy(); });
}

uint64_t CliServer::post(const std::vector<size_t> &endpoints, Command command, Pending pending) {
    command.ticket = next_ticket_++;
    pending.remaining = endpoints.size();
    pending.deadline = std::chrono::steady_clock::now() + reply_timeout_;
    pending.answers.reserve(endpoints.size());
    for (size_t index : endpoints) {
        pending.answers.push_back(Answer{index, false, CliStatus::FAILED, {}});
        // None was busy, and a target names each endpoint once.
        [[maybe_unused]] const bool posted = endpoints_[index]->post(command);
        assert(posted);
    }
    pending_.emplace(command.ticket, std::move(pending));
    pending_count_.store(pending_.size(), std::memory_order_release);
    return command.ticket;
}

void CliServer::refresh_watches() {
    for (auto &[target, watch] : watches_) {
        if (watch.ticket != 0 || busy(watch.endpoints)) {
            continue;
        }
        bool changed = std::exchange(watch.missed, false);
        for (size_t i = 0; i < watch.endpoints.size(); ++i) {
            const uint64_t changes = endpoints_[watch.endpoints[i]]->changes();
            changed |= changes != watch.seen[i];
            watch.seen[i] = changes;
        }
        if (changed) {
            Pending pending{-1, 0};
            pending.watch = target;
            pending.refresh = true;
            watch.ticket = post(watch.endpoints, Command{0, CliCommandType::WATCH_STATUS, 0, {}, true},
                                std::move(pending));
        }
    }
}

void CliServer::on_reply(size_t endpoint, uint64_t ticket, CliStatus status, std::string_view text) {
    auto it = pending_.find(ticket);
    if (it == pending_.end()) {
        return;   // Timed out; the client has had its answer.
    }
    for (auto &answer : it->second.answers) {
        if (answer.endpoint == endpoint && !answer.answered) {
            answer.answered = true;
            answer.status = status;
            answer.text.assign(text);
            if (--it->second.remaining == 0) {
                finish(ticket);
            }
            return;
        }
    }
}

void CliServer::finish(uint64_t ticket) {
    auto it = pending_.find(ticket);
    if (it == pending_.end()) {
        return;
    }
    Pending pending = std::move(it->second);
    pending_.erase(it);

    CliStatus status = CliStatus::OK;
    std::string text;
    for (const auto &answer : pending.answers) {
        const auto &name = endpoints_[answer.endpoint]->name();
        if (!answer.answered) {
            status = CliStatus::FAILED;
            text += std::format("{}: no answer within {} ms\n", name, reply_timeout_.count());
            LOG_WARN("CLI: {} did not answer {} within {} ms", name,
                     pending.refresh ? std::format("a refresh of watch '{}'", pending.watch)
                                     : std::format("request {}", pending.request_id),
                     reply_timeout_.count());
            continue;
        }
        if (answer.status != CliStatus::OK) {
            status = CliStatus::FAILED;
        }
        std::string_view rest = answer.text;
        do {
            const size_t eol = rest.find('\n');
            text += name;
            text += ": ";
            text += rest.substr(0, eol);
            text += '\n';
            rest = eol == std::string_view::npos ? std::string_view{} : rest.substr(eol + 1);
        } while (!rest.empty());
    }
    if (!text.empty()) {
        text.pop_back();
    }

    if (pending.refresh) {
        if (auto found = watches_.find(pending.watch); found != watches_.end()) {
            Watch &watch = found->second;
            watch.ticket = 0;
            // Else its "no answer" would stand until the next change, which at READY may never come.
            watch.missed = std::any_of(pending.answers.begin(), pending.answers.end(),
                                       [](const Answer &answer) { return !answer.answered; });
            if (status != watch.status || text != watch.text) {
                watch.status = status;
                watch.text = std::move(text);
                for (const auto &[client_id, request_id] : watch.clients) {
                    send_reply(client_id, request_id, watch.status, watch.text);
                }
            }
        }
        pending_count_.store(pending_.size(), std::memory_order_release);
        return;
    }
    if (pending.client_id >= 0) {
        if (!pending.watch.empty() && status == CliStatus::OK) {
            add_watch(pending, text);
        }
        send_reply(pending.client_id, pending.request_id, status, text);
        if (auto client = clients_.find(pending.client_id); client != clients_.end()) {
            client->second.ticket = 0;
        }
    }
    pending_count_.store(pending_.size(), std::memory_order_release);
    if (pending.client_id >= 0) {
        dispatch(pending.client_id);
    }
}

void CliServer::add_watch(const Pending &pending, std::string_view text) {
    auto [it, added] = watches_.try_emplace(pending.watch);
    Watch &watch = it->second;
    if (added) {
        for (const auto &answer : pending.answers) {
            watch.endpoints.push_back(answer.endpoint);
        }
        watch.seen = pending.seen;
        watch.text = text;
    }
    // Already watched, so any change since it was last asked brings this client the answer too.
    watch.clients[pending.client_id] = pending.request_id;
}

void CliServer::send_reply(int client_id, uint32_t request_id, CliStatus status, std::string_view text) {
    text = cut_text(text, UINT16_MAX - sizeof(CliReplyMessage));
    const CliReplyMessage reply{{static_cast<uint16_t>(sizeof(CliReplyMessage) + text.size()),
                                 ControlMessageType::CLI_REPLY},
                                request_id, status};
    reply_.resize(sizeof(reply) + text.size());
    std::memcpy(reply_.data(), &reply, sizeof(reply));
    std::memcpy(reply_.data() + sizeof(reply), text.data(), text.size());
    Server::send_data(client_id, reply_.data(), reply_.size());
}

std::string CliServer::list_targets() const {
    std::string out;
    for (const auto &[name, indices] : targets_) {
        if (!out.empty()) {
            out += '\n';
        }
        out += name;
        if (indices.size() > 1) {
            out += std::format(" ({} endpoints)", indices.size());
        }
    }
    return out;
}

}   // namespace slick::sim::cli
