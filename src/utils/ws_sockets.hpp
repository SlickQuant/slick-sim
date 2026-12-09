#pragma once

#include <string_view>
#include <unordered_set>
#include <vector>

namespace slick::sim::utils {

/// Closes every socket in `sockets`, on the sockets' loop thread. Each gets a 1001 (going away)
/// frame first so a live peer learns why, then close() drops it at once: end() alone waits up to
/// the ping timeout for the peer's reply, and a stalled peer never sends one. Walks a copy, as
/// end() runs the close handler, which erases the socket from `sockets`.
template <typename WebSocket>
void end_sockets(const std::unordered_set<WebSocket *> &sockets, std::string_view reason = "server shutting down") {
    const std::vector<WebSocket *> open(sockets.begin(), sockets.end());
    for (auto *ws : open) {
        ws->end(1001, reason);
        ws->close();   // after end(), runs no handler again
    }
}

}   // namespace slick::sim::utils
