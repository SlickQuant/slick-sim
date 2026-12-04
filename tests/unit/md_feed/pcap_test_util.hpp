#pragma once

#include <md_feed/pcap_reader.hpp>

#include <common/control_messages.hpp>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
// windows.h defines ERROR again, after control_messages.hpp undid it.
#ifdef ERROR
#undef ERROR
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <gtest/gtest.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace slick::sim::md_feed::test {

/// A frame to write into a capture.
struct TestFrame {
    uint64_t ts_ns = 0;
    std::string address = "224.0.31.1";
    uint16_t port = 14310;
    std::vector<uint8_t> payload;
    bool vlan = false;
    bool igmp = false;  ///< An IP protocol 2 frame instead of UDP.
    uint16_t overclaim = 0;  ///< Bytes the UDP length claims beyond what was recorded.
    size_t keep = 0;         ///< Record only this many bytes of the frame (0: all of it).
};

/// A directory removed with its contents on destruction.
class TempDir {
public:
    TempDir() {
        namespace fs = std::filesystem;
        static std::atomic<uint32_t> counter{0};
        const uint64_t salt = std::random_device{}();
        for (;;) {
            const fs::path dir = fs::temp_directory_path() /
                std::format("slick_sim_pcap_{:x}_{}", salt, counter.fetch_add(1, std::memory_order_relaxed));
            if (fs::create_directory(dir)) {
                path_ = dir.generic_string();
                return;
            }
        }
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::string &path() const { return path_; }

private:
    std::string path_;
};

inline void put16be(std::vector<uint8_t> &v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

inline std::vector<uint8_t> ethernet_frame(const TestFrame &f) {
    std::vector<uint8_t> v;
    const uint32_t group = parse_ipv4(f.address);
    // Multicast MAC, then a source MAC.
    v.insert(v.end(), {0x01, 0x00, 0x5e, uint8_t((group >> 16) & 0x7f), uint8_t(group >> 8), uint8_t(group)});
    v.insert(v.end(), {0x00, 0x11, 0x22, 0x33, 0x44, 0x55});
    if (f.vlan) {
        put16be(v, 0x8100);
        put16be(v, 0x0064);
    }
    put16be(v, 0x0800);
    const uint16_t udp_len = static_cast<uint16_t>(8 + f.payload.size() + f.overclaim);
    const uint16_t total = static_cast<uint16_t>(20 + (f.igmp ? f.payload.size() : udp_len));
    v.push_back(0x45);
    v.push_back(0);
    put16be(v, total);
    put16be(v, 0);       // id
    put16be(v, 0x4000);  // DF, no fragment
    v.push_back(32);     // ttl
    v.push_back(f.igmp ? 2 : 17);
    put16be(v, 0);       // checksum, unchecked
    v.insert(v.end(), {205, 209, 221, 70});
    v.push_back(uint8_t(group >> 24));
    v.push_back(uint8_t(group >> 16));
    v.push_back(uint8_t(group >> 8));
    v.push_back(uint8_t(group));
    if (!f.igmp) {
        put16be(v, 40000);
        put16be(v, f.port);
        put16be(v, udp_len);
        put16be(v, 0);
    }
    v.insert(v.end(), f.payload.begin(), f.payload.end());
    return v;
}

/// The frame as a raw-IP link type carries it: no Ethernet header.
inline std::vector<uint8_t> ip_frame(const TestFrame &f) {
    auto v = ethernet_frame(f);
    v.erase(v.begin(), v.begin() + (f.vlan ? 18 : 14));
    return v;
}

/// Bytes in either byte order.
struct Bytes {
    bool big_endian = false;
    std::vector<uint8_t> v;

    void put(uint64_t x, int size) {
        for (int i = 0; i < size; ++i) {
            const int shift = 8 * (big_endian ? size - 1 - i : i);
            v.push_back(static_cast<uint8_t>(x >> shift));
        }
    }
    void u16(uint16_t x) { put(x, 2); }
    void u32(uint32_t x) { put(x, 4); }
    void u64(uint64_t x) { put(x, 8); }
    void raw(const std::vector<uint8_t> &bytes) { v.insert(v.end(), bytes.begin(), bytes.end()); }
    void pad4() {
        while (v.size() % 4 != 0) {
            v.push_back(0);
        }
    }
};

inline void write_file(const std::string &path, const std::vector<uint8_t> &bytes) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

inline std::vector<uint8_t> read_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct PcapFormat {
    bool micro = false;        ///< Microsecond timestamps, truncated, instead of nanoseconds.
    bool big_endian = false;
    uint32_t link_type = 1;    ///< Ethernet.
};

/// Writes a classic pcap, by default little-endian, nanosecond and Ethernet.
inline void write_pcap(const std::string &path, const std::vector<TestFrame> &frames, PcapFormat format = {}) {
    Bytes b{format.big_endian, {}};
    b.u32(format.micro ? 0xa1b2c3d4 : 0xa1b23c4d);
    b.u16(2);
    b.u16(4);
    b.u32(0);
    b.u32(0);
    b.u32(262144);
    b.u32(format.link_type);
    for (const auto &f : frames) {
        auto bytes = format.link_type == 1 ? ethernet_frame(f) : ip_frame(f);
        if (f.keep != 0 && f.keep < bytes.size()) {
            bytes.resize(f.keep);
        }
        b.u32(static_cast<uint32_t>(f.ts_ns / 1'000'000'000ull));
        const uint64_t frac = f.ts_ns % 1'000'000'000ull;
        b.u32(static_cast<uint32_t>(format.micro ? frac / 1000 : frac));
        b.u32(static_cast<uint32_t>(bytes.size()));
        b.u32(static_cast<uint32_t>(bytes.size()));
        b.raw(bytes);
    }
    write_file(path, b.v);
}

/// A pcapng interface: its link type, and if_tsresol / if_tsoffset when set.
struct NgInterface {
    uint16_t link_type = 1;
    int tsresol = -1;        ///< The option's byte; -1 leaves it out (microseconds).
    int64_t tsoffset = 0;    ///< Seconds; 0 leaves it out.
};

/// A pcapng packet: the frame and its timestamp in its interface's units.
struct NgPacket {
    uint32_t if_id = 0;   // not `interface`, which windows.h defines as a macro
    uint64_t ts = 0;
    TestFrame frame;
    bool simple = false;     ///< A Simple Packet Block (interface 0, no timestamp).
};

/// Writes one pcapng section, with a name-resolution block between the interfaces and the
/// packets for the reader to skip.
inline void write_pcapng(const std::string &path, const std::vector<NgInterface> &interfaces,
                         const std::vector<NgPacket> &packets, bool big_endian = false) {
    Bytes b{big_endian, {}};
    auto block = [&](uint32_t type, auto &&body) {
        const size_t start = b.v.size();
        b.u32(type);
        b.u32(0);   // the length, patched below
        body();
        b.pad4();
        const auto length = static_cast<uint32_t>(b.v.size() - start + 4);
        b.u32(length);
        Bytes patch{big_endian, {}};
        patch.u32(length);
        std::memcpy(b.v.data() + start + 4, patch.v.data(), 4);
    };
    block(0x0a0d0d0a, [&] {
        b.u32(0x1a2b3c4d);
        b.u16(1);
        b.u16(0);
        b.u64(~uint64_t(0));   // section length unknown
    });
    for (const auto &i : interfaces) {
        block(1, [&] {
            b.u16(i.link_type);
            b.u16(0);
            b.u32(0);   // no snaplen
            if (i.tsresol >= 0) {
                b.u16(9);
                b.u16(1);
                b.v.push_back(static_cast<uint8_t>(i.tsresol));
                b.pad4();
            }
            if (i.tsoffset != 0) {
                b.u16(14);
                b.u16(8);
                b.u64(static_cast<uint64_t>(i.tsoffset));
            }
            b.u32(0);   // opt_endofopt
        });
    }
    block(4, [&] { b.u32(0); });   // a name-resolution block, empty
    for (const auto &p : packets) {
        // A packet may name an interface that isn't there, for the reader to refuse.
        const bool ethernet = p.if_id >= interfaces.size() || interfaces[p.if_id].link_type == 1;
        const auto frame = ethernet ? ethernet_frame(p.frame) : ip_frame(p.frame);
        if (p.simple) {
            block(3, [&] {
                b.u32(static_cast<uint32_t>(frame.size()));
                b.raw(frame);
            });
            continue;
        }
        block(6, [&] {
            b.u32(p.if_id);
            b.u32(static_cast<uint32_t>(p.ts >> 32));
            b.u32(static_cast<uint32_t>(p.ts));
            b.u32(static_cast<uint32_t>(frame.size()));
            b.u32(static_cast<uint32_t>(frame.size()));
            b.raw(frame);
        });
    }
    write_file(path, b.v);
}

/// Compresses `path` next to itself with `tool`'s format ("zstd" or "gzip"), in `parts`
/// frames or members back to back, and removes the original. Returns the new file's path.
inline std::string compress(const std::string &path, const std::string &tool, size_t parts = 1) {
    const auto plain = read_file(path);
    std::vector<uint8_t> packed;
    const size_t step = (plain.size() + parts - 1) / parts;
    for (size_t at = 0; at < plain.size(); at += step) {
        const size_t size = plain.size() - at < step ? plain.size() - at : step;
        if (tool == "zstd") {
            std::vector<uint8_t> out(ZSTD_compressBound(size));
            const size_t n = ZSTD_compress(out.data(), out.size(), plain.data() + at, size, 3);
            EXPECT_FALSE(ZSTD_isError(n)) << ZSTD_getErrorName(n);
            packed.insert(packed.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(n));
            continue;
        }
        z_stream z{};
        EXPECT_EQ(deflateInit2(&z, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY), Z_OK);   // 16: gzip
        std::vector<uint8_t> out(deflateBound(&z, static_cast<uLong>(size)) + 32);
        z.next_in = const_cast<uint8_t *>(plain.data() + at);
        z.avail_in = static_cast<uInt>(size);
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(out.size());
        EXPECT_EQ(deflate(&z, Z_FINISH), Z_STREAM_END);
        packed.insert(packed.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(z.total_out));
        deflateEnd(&z);
    }
    const std::string target = path + (tool == "zstd" ? ".zst" : ".gz");
    write_file(target, packed);
    std::filesystem::remove(path);
    return target;
}

#ifndef _WIN32
/// A capture served through a named pipe at `path`: its first `held` bytes straight away,
/// the rest only after release(). A reader can then be watched partway through a file, as
/// it would be on a day's capture that takes minutes to get through.
class HeldCapture {
public:
    HeldCapture(std::string path, std::vector<uint8_t> bytes, size_t held)
        : path_(std::move(path)), bytes_(std::move(bytes)), held_(std::min(held, bytes_.size())) {
        EXPECT_EQ(::mkfifo(path_.c_str(), 0600), 0) << path_;
        writer_ = std::thread([this] {
            const int fd = ::open(path_.c_str(), O_WRONLY);   // waits for the reader
            if (fd < 0) {
                return;
            }
            write_all(fd, 0, held_);
            while (!released_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!abandoned_.load(std::memory_order_acquire)) {
                write_all(fd, held_, bytes_.size());
            }
            ::close(fd);
        });
    }

    ~HeldCapture() {
        abandoned_.store(!released_.load(std::memory_order_acquire), std::memory_order_release);
        released_.store(true, std::memory_order_release);
        // A writer still waiting in open() for a reader that never came: be that reader.
        const int unblock = ::open(path_.c_str(), O_RDONLY | O_NONBLOCK);
        writer_.join();
        if (unblock >= 0) {
            ::close(unblock);
        }
    }

    HeldCapture(const HeldCapture &) = delete;
    HeldCapture &operator=(const HeldCapture &) = delete;

    /// Lets the rest of the capture through, then ends the file.
    void release() { released_.store(true, std::memory_order_release); }

private:
    void write_all(int fd, size_t from, size_t to) {
        while (from < to) {
            const ssize_t n = ::write(fd, bytes_.data() + from, to - from);
            if (n <= 0) {
                return;   // the reader went away
            }
            from += static_cast<size_t>(n);
        }
    }

    std::string path_;
    std::vector<uint8_t> bytes_;
    size_t held_;
    std::atomic<bool> released_{false};
    std::atomic<bool> abandoned_{false};
    std::thread writer_;
};

/// The bytes of a classic pcap of `frames`, as write_pcap() would store them.
inline std::vector<uint8_t> pcap_bytes(const std::vector<TestFrame> &frames, const std::string &scratch) {
    write_pcap(scratch, frames);
    auto bytes = read_file(scratch);
    std::filesystem::remove(scratch);
    return bytes;
}
#endif

using slick::sim::ControlHeader;
using slick::sim::ControlMessageType;
using slick::sim::FeedState;
using slick::sim::FeedStatusMessage;
using slick::sim::StartMessage;

#ifdef _WIN32
using socket_handle = SOCKET;
inline void close_socket(socket_handle s) { ::closesocket(s); }
/// Winsock wants starting once per process before any socket call.
inline void start_sockets() {
    static const bool started = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)started;
}
#else
using socket_handle = int;
inline void close_socket(socket_handle s) { ::close(s); }
inline void start_sockets() {}
#endif

/// Holds a TCP port so that a server can't take it. Exclusive on Windows, where a second
/// SO_REUSEADDR socket, as slick-socket's servers set, could otherwise bind it too.
class PortHolder {
public:
    PortHolder() {
        start_sockets();
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
#ifdef _WIN32
        const BOOL on = TRUE;
        ::setsockopt(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&on), sizeof(on));
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        socklen_t size = sizeof(addr);
        if (::bind(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 && ::listen(fd_, 1) == 0 &&
            ::getsockname(fd_, reinterpret_cast<sockaddr *>(&addr), &size) == 0) {
            port_ = ntohs(addr.sin_port);
        }
    }
    ~PortHolder() { close_socket(fd_); }
    PortHolder(const PortHolder &) = delete;
    PortHolder &operator=(const PortHolder &) = delete;

    /// 0 if no port could be taken.
    [[nodiscard]] uint16_t port() const { return port_; }

private:
    socket_handle fd_;
    uint16_t port_ = 0;
};

/// A control-channel client, polled from the test thread.
class Client {
public:
    explicit Client(uint16_t port) {
        start_sockets();
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        connected_ = ::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0;
#ifdef _WIN32
        u_long nonblocking = 1;
        ::ioctlsocket(fd_, FIONBIO, &nonblocking);
#endif
    }
    ~Client() { close_socket(fd_); }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    [[nodiscard]] bool connected() const { return connected_; }

    /// Asks the sim to start the replay.
    void start_replay() {
        StartMessage m{};
        m.header = {static_cast<uint16_t>(sizeof(m)), ControlMessageType::START};
        ASSERT_EQ(::send(fd_, reinterpret_cast<const char *>(&m), static_cast<int>(sizeof(m)), 0),
                  static_cast<int>(sizeof(m)));
    }

    /// Sends a frame of `type` and `length` bytes, the header and zeros.
    void send_raw(ControlMessageType type, uint16_t length) {
        std::vector<uint8_t> bytes(length, 0);
        const ControlHeader h{length, type};
        std::memcpy(bytes.data(), &h, sizeof(h));
        ASSERT_EQ(::send(fd_, reinterpret_cast<const char *>(bytes.data()), static_cast<int>(bytes.size()), 0),
                  static_cast<int>(bytes.size()));
    }

    /// True once the sim has closed the connection (read() saw the end of the stream).
    [[nodiscard]] bool closed() const { return closed_; }

    /// Reads whatever has arrived, without blocking.
    void read() {
        char buf[4096];
#ifdef _WIN32
        const int n = ::recv(fd_, buf, static_cast<int>(sizeof(buf)), 0);   // the socket is non-blocking
        if (n == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK) {
            closed_ = true;   // a reset, as Windows reports the sim's close of a connection it refused
        }
#else
        const auto n = ::recv(fd_, buf, sizeof(buf), MSG_DONTWAIT);
#endif
        if (n > 0) {
            buffer_.insert(buffer_.end(), buf, buf + n);
        } else if (n == 0) {
            closed_ = true;
        }
        while (buffer_.size() >= sizeof(ControlHeader)) {
            ControlHeader h;
            std::memcpy(&h, buffer_.data(), sizeof(h));
            if (buffer_.size() < h.length) {
                break;
            }
            if (h.type == ControlMessageType::FEED_STATUS) {
                FeedStatusMessage m;
                std::memcpy(&m, buffer_.data(), sizeof(m));
                statuses.push_back(m);
            }
            buffer_.erase(buffer_.begin(), buffer_.begin() + h.length);
        }
    }

    [[nodiscard]] bool saw(FeedState state) const {
        for (const auto &s : statuses) {
            if (s.state == state) {
                return true;
            }
        }
        return false;
    }

    std::vector<FeedStatusMessage> statuses;

private:
    socket_handle fd_;
    bool connected_ = false;
    bool closed_ = false;
    std::vector<uint8_t> buffer_;
};

}   // namespace slick::sim::md_feed::test
