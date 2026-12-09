#include "rest_probe.hpp"

#include <slick/net/http.hpp>

#include <chrono>
#include <format>
#include <nlohmann/json.hpp>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#if defined(_MSC_VER)
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace slick::sim::integration {

namespace {

#if defined(_WIN32)
using Socket = SOCKET;
constexpr Socket NO_SOCKET = INVALID_SOCKET;
void closeSocket(Socket fd) { ::closesocket(fd); }
#else
using Socket = int;
constexpr Socket NO_SOCKET = -1;
void closeSocket(Socket fd) { ::close(fd); }
#endif

/// A TCP connection to `host_port` ("127.0.0.1:1234"), or NO_SOCKET.
Socket connectTo(std::string_view host_port) {
    const auto colon = host_port.rfind(':');
    if (colon == std::string_view::npos) {
        return NO_SOCKET;
    }
    const std::string host(host_port.substr(0, colon));
    const auto port = static_cast<uint16_t>(std::stoi(std::string(host_port.substr(colon + 1))));
#if defined(_WIN32)
    // Winsock is process-wide; the first caller starts it.
    static const bool winsock_ready = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    if (!winsock_ready) {
        return NO_SOCKET;
    }
#endif
    const Socket fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == NO_SOCKET) {
        return NO_SOCKET;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1 ||
        ::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        closeSocket(fd);
        return NO_SOCKET;
    }
    return fd;
}

bool sendAll(Socket fd, std::string_view data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const auto written = ::send(fd, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (written <= 0) {
            return false;
        }
        sent += static_cast<size_t>(written);
    }
    return true;
}

/// Reads until the reply's headers end, giving up after 5 s without data. Returns what arrived.
std::string readHead(Socket fd) {
#if defined(_WIN32)
    const DWORD timeout_ms = 5000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));
#else
    const timeval timeout{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
    std::string head;
    char buffer[1024];
    while (head.find("\r\n\r\n") == std::string::npos) {
        const auto received = ::recv(fd, buffer, sizeof(buffer), 0);
        if (received <= 0) {
            break;
        }
        head.append(buffer, static_cast<size_t>(received));
    }
    return head;
}

HttpResult run(std::string_view url, HttpHeaders headers, std::string_view body, bool post) {
    auto response = post ? slick::net::Http::post(url, body, std::move(headers))
                         : slick::net::Http::get(url, std::move(headers));
    return HttpResult{response.result_code, std::move(response.result_text)};
}

}  // namespace

HttpResult httpGet(std::string_view url, HttpHeaders headers) {
    return run(url, std::move(headers), {}, false);
}

HttpResult httpPost(std::string_view url, std::string_view body, HttpHeaders headers) {
    return run(url, std::move(headers), body, true);
}

bool httpPostAndHangUp(std::string_view host_port, std::string_view path,
                       std::string_view body, const HttpHeaders &headers,
                       const std::function<void()> &before_hang_up) {
    const Socket fd = connectTo(host_port);
    if (fd == NO_SOCKET) {
        return false;
    }

    std::string request = "POST " + std::string(path) + " HTTP/1.1\r\n";
    request += "Host: " + std::string(host_port) + "\r\n";
    request += "Content-Type: application/json\r\n";
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    request += "Connection: close\r\n";
    for (const auto &[name, value] : headers) {
        request += name + ": " + value + "\r\n";
    }
    request += "\r\n";
    request.append(body);
    if (!sendAll(fd, request)) {
        closeSocket(fd);
        return false;
    }

    // Hanging up before the reply leaves the simulator to discover that nobody is listening for it.
    if (before_hang_up) {
        before_hang_up();
    }
    closeSocket(fd);
    return true;
}

StalledPeer::StalledPeer(std::string_view host_port, std::string_view request) {
    const Socket fd = connectTo(host_port);
    if (fd == NO_SOCKET) {
        return;
    }
    fd_ = static_cast<uintptr_t>(fd);
    connected_ = true;
    if (!request.empty() && sendAll(fd, request)) {
        reply_ = readHead(fd);
    }
}

StalledPeer::~StalledPeer() {
    if (connected_) {
        closeSocket(static_cast<Socket>(fd_));
    }
}

std::string websocketUpgrade(std::string_view host_port, std::string_view path) {
    return std::format("GET {} HTTP/1.1\r\nHost: {}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n",
                       path, host_port);
}

std::string base64Url(std::string_view data) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string encoded;
    encoded.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < data.size()) {
        const uint32_t chunk = (static_cast<uint8_t>(data[i]) << 16) |
                               (static_cast<uint8_t>(data[i + 1]) << 8) |
                               static_cast<uint8_t>(data[i + 2]);
        encoded += alphabet[(chunk >> 18) & 0x3F];
        encoded += alphabet[(chunk >> 12) & 0x3F];
        encoded += alphabet[(chunk >> 6) & 0x3F];
        encoded += alphabet[chunk & 0x3F];
        i += 3;
    }
    const size_t remaining = data.size() - i;
    if (remaining == 1) {
        const uint32_t chunk = static_cast<uint8_t>(data[i]) << 16;
        encoded += alphabet[(chunk >> 18) & 0x3F];
        encoded += alphabet[(chunk >> 12) & 0x3F];
    } else if (remaining == 2) {
        const uint32_t chunk = (static_cast<uint8_t>(data[i]) << 16) |
                               (static_cast<uint8_t>(data[i + 1]) << 8);
        encoded += alphabet[(chunk >> 18) & 0x3F];
        encoded += alphabet[(chunk >> 12) & 0x3F];
        encoded += alphabet[(chunk >> 6) & 0x3F];
    }
    return encoded;
}

std::string bearerToken(std::string_view user) {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    nlohmann::json header{{"alg", "HS256"}, {"typ", "JWT"}};
    nlohmann::json payload{{"iss", "cdp"},
                           {"sub", "organizations/integration-test/actors/" + std::string(user)},
                           {"nbf", now},
                           {"exp", now + 3600}};
    // The signature segment only has to exist: the gateway calls jwt::decode,
    // which parses without verifying.
    return base64Url(header.dump()) + "." + base64Url(payload.dump()) + ".c2ln";
}

}  // namespace slick::sim::integration
