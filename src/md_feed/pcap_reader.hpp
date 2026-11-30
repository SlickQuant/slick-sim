#pragma once

#include <zlib.h>
#include <zstd.h>

#ifdef _WIN32
#include <share.h>
#endif

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace slick::sim::md_feed {

/// One UDP datagram read from a capture. `data` points into the reader's buffer and
/// is valid until the next call to PcapReader::next().
struct PcapPacket {
    uint64_t ts_ns = 0;       ///< Capture time, nanoseconds since the epoch.
    uint32_t dst_addr = 0;    ///< IPv4 destination, host byte order.
    uint16_t dst_port = 0;
    const uint8_t *data = nullptr;  ///< UDP payload.
    size_t size = 0;
};

/// Packs a dotted quad such as "224.0.31.1" into host byte order, the form
/// PcapPacket::dst_addr uses. Throws on anything else.
[[nodiscard]] inline uint32_t parse_ipv4(const std::string &text) {
    uint32_t address = 0;
    const char *p = text.data();
    const char *end = p + text.size();
    for (int i = 0; i < 4; ++i) {
        unsigned octet = 0;
        const auto [next, ec] = std::from_chars(p, end, octet);
        if (ec != std::errc() || octet > 255 || (i < 3 ? next == end || *next != '.' : next != end)) {
            throw std::runtime_error(std::format("'{}' is not an IPv4 address", text));
        }
        address = (address << 8) | octet;
        p = next + 1;
    }
    return address;
}

namespace detail {

/// `path` ends in the lowercase `suffix`, in any case: `a.PCAP.ZST` is zstd too.
inline bool has_suffix(std::string_view path, std::string_view suffix) noexcept {
    if (path.size() < suffix.size()) {
        return false;
    }
    path.remove_prefix(path.size() - suffix.size());
    for (size_t i = 0; i < suffix.size(); ++i) {
        const char c = path[i];
        if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c) != suffix[i]) {
            return false;
        }
    }
    return true;
}

/// errno's text, without strerror's thread-safety warning on MSVC.
inline std::string errno_text(int error) { return std::generic_category().message(error); }

/// Opens for reading, shared: two readers may hold one capture (fopen_s would lock it).
inline std::FILE *open_shared(const std::string &path) {
#ifdef _WIN32
    return ::_fsopen(path.c_str(), "rb", _SH_DENYNO);
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

}   // namespace detail

namespace detail {

/// A capture file's bytes: as stored, or decompressed on the fly from `.zst` (zstd) or
/// `.gz` (gzip, members back to back included). Not thread-safe.
class CaptureStream {
public:
    /// Throws std::runtime_error when the file cannot be opened.
    explicit CaptureStream(const std::string &path) {
        file_ = open_shared(path);
        if (file_ == nullptr) {
            throw std::runtime_error(std::format("{}: {}", path, errno_text(errno)));
        }
        if (has_suffix(path, ".zst")) {
            codec_ = Codec::ZSTD;
            zstd_ = ZSTD_createDCtx();
        } else if (has_suffix(path, ".gz")) {
            codec_ = Codec::GZIP;
            gzip_ready_ = inflateInit2(&gzip_, 15 + 16) == Z_OK;   // 16: a gzip wrapper, not zlib's
        }
        if ((codec_ == Codec::ZSTD && zstd_ == nullptr) || (codec_ == Codec::GZIP && !gzip_ready_)) {
            std::fclose(file_);
            throw std::bad_alloc();
        }
        if (codec_ != Codec::NONE) {
            in_.resize(IN_BYTES);
        }
    }

    ~CaptureStream() {
        if (zstd_ != nullptr) {
            ZSTD_freeDCtx(zstd_);
        }
        if (gzip_ready_) {
            inflateEnd(&gzip_);
        }
        std::fclose(file_);
    }

    CaptureStream(const CaptureStream &) = delete;
    CaptureStream &operator=(const CaptureStream &) = delete;

    /// Fills `dst` with up to `size` bytes, short only at the end of the stream or on an
    /// error, which error() then names.
    size_t read(uint8_t *dst, size_t size) {
        if (!error_.empty()) {
            return 0;
        }
        switch (codec_) {
        case Codec::ZSTD: return read_zstd(dst, size);
        case Codec::GZIP: return read_gzip(dst, size);
        case Codec::NONE: break;
        }
        return read_file(dst, size);
    }

    /// Empty unless reading or decompressing failed: a truncated or corrupt archive.
    [[nodiscard]] const std::string &error() const noexcept { return error_; }

private:
    enum class Codec : uint8_t { NONE, ZSTD, GZIP };
    static constexpr size_t IN_BYTES = 1u << 18;

    size_t read_file(uint8_t *dst, size_t size) {
        const size_t got = std::fread(dst, 1, size, file_);
        if (got < size && std::ferror(file_)) {
            error_ = std::format("read failed: {}", errno_text(errno));
        }
        return got;
    }

    /// Compressed input left to decode, read from the file when none is. False at its end.
    bool refill() {
        if (in_pos_ < in_len_) {
            return true;
        }
        in_pos_ = 0;
        in_len_ = read_file(in_.data(), in_.size());
        return in_len_ > 0;
    }

    size_t read_zstd(uint8_t *dst, size_t size) {
        ZSTD_outBuffer out{dst, size, 0};
        while (out.pos < out.size) {
            const bool input = refill();
            if (!error_.empty() || (!input && !open_)) {
                break;   // the end, and every frame was whole
            }
            // Called without input too: a full output may have left decoded bytes to flush.
            ZSTD_inBuffer in{in_.data(), in_len_, in_pos_};
            const size_t out_before = out.pos;
            const size_t in_before = in_pos_;
            const size_t hint = ZSTD_decompressStream(zstd_, &out, &in);
            in_pos_ = in.pos;
            if (ZSTD_isError(hint)) {
                error_ = std::format("zstd: {}; the file is corrupt", ZSTD_getErrorName(hint));
                break;
            }
            open_ = hint != 0;
            if (out.pos == out_before && in_pos_ == in_before) {
                // Without input, a frame cut short. With it, a decoder that stopped moving,
                // which would otherwise spin here.
                error_ = input ? "zstd stopped making progress; the file is corrupt"
                               : "the zstd stream ends inside a frame; the file is truncated";
                break;
            }
        }
        return out.pos;
    }

    size_t read_gzip(uint8_t *dst, size_t size) {
        gzip_.next_out = dst;
        gzip_.avail_out = static_cast<uInt>(size);
        while (gzip_.avail_out > 0) {
            const bool input = refill();
            if (!error_.empty() || (!input && !open_)) {
                break;   // the end, and every member was whole
            }
            if (input && !open_) {
                // Another member follows, as `cat a.gz b.gz` makes.
                if (members_++ > 0) {
                    inflateReset(&gzip_);
                }
                open_ = true;
            }
            gzip_.next_in = in_.data() + in_pos_;
            gzip_.avail_in = static_cast<uInt>(in_len_ - in_pos_);
            const uInt out_before = gzip_.avail_out;
            const uInt in_before = gzip_.avail_in;
            const int rc = inflate(&gzip_, Z_NO_FLUSH);
            in_pos_ = in_len_ - gzip_.avail_in;
            if (rc == Z_STREAM_END) {
                open_ = false;
            } else if (rc != Z_OK && rc != Z_BUF_ERROR) {
                error_ = std::format("gzip: {}; the file is corrupt", gzip_.msg != nullptr ? gzip_.msg : zError(rc));
                break;
            } else if (gzip_.avail_out == out_before && gzip_.avail_in == in_before) {
                // As for zstd: cut short without input, stalled with it.
                error_ = input ? "gzip stopped making progress; the file is corrupt"
                               : "the gzip stream ends inside a member; the file is truncated";
                break;
            }
        }
        return size - gzip_.avail_out;
    }

    std::FILE *file_ = nullptr;
    Codec codec_ = Codec::NONE;
    ZSTD_DCtx *zstd_ = nullptr;
    z_stream gzip_{};
    bool gzip_ready_ = false;
    uint64_t members_ = 0;   ///< gzip members started.
    bool open_ = false;      ///< Inside a zstd frame or gzip member, so its end is still due.
    std::vector<uint8_t> in_;
    size_t in_pos_ = 0;
    size_t in_len_ = 0;
    std::string error_;
};

}   // namespace detail

/// Reads UDP payloads, in capture order, out of one pcap or pcapng file.
///
/// `.zst` and `.gz` files are decompressed as they are read, so a multi-gigabyte day file
/// is never held in memory or on disk. That stream cannot be seeked: reaching a timestamp
/// means reading up to it.
///
/// Classic pcap (micro or nanosecond, either byte order) and pcapng (any byte order and
/// timestamp resolution, several interfaces) are read here, without libpcap, and reported
/// in nanoseconds. Ethernet (with 802.1Q tags) and raw IP link types are understood. Frames
/// that are not whole IPv4 UDP datagrams (IGMP, fragments, other protocols) are skipped.
///
/// Not thread-safe; one thread owns a reader.
class PcapReader {
public:
    /// Opens `path`. Throws std::runtime_error when it cannot be opened or read as a capture.
    explicit PcapReader(const std::string &path) : path_(path), stream_(path) {
        buffer_.resize(BUFFER_BYTES);
        if (!fill(4)) {
            fail(stream_.error().empty() ? "not a pcap or pcapng capture" : stream_.error());
        }
        uint32_t magic = 0;
        std::memcpy(&magic, data(), sizeof(magic));
        if (magic == PCAPNG_SECTION) {
            pcapng_ = true;
            // Read up to the first interface, so a link type that can't be read fails here.
            Block block;
            while (interfaces_.empty()) {
                if (!next_block(block)) {
                    fail(error_.empty() ? "a pcapng capture with no interface" : error_);
                }
                if (block.type == PCAPNG_ENHANCED || block.type == PCAPNG_SIMPLE || block.type == PCAPNG_OBSOLETE) {
                    fail("a pcapng packet comes before any interface is described");
                }
            }
            return;
        }
        open_pcap(magic);
    }

    PcapReader(const PcapReader &) = delete;
    PcapReader &operator=(const PcapReader &) = delete;

    /// Reads the next UDP datagram. False at the end of the file; error() says whether
    /// that was a clean end.
    bool next(PcapPacket &out) {
        if (!error_.empty()) {
            return false;
        }
        return pcapng_ ? next_pcapng(out) : next_pcap(out);
    }

    /// Empty after a clean end of file; otherwise what stopped the read, for example a
    /// capture truncated mid-packet.
    [[nodiscard]] const std::string &error() const { return error_; }
    [[nodiscard]] const std::string &path() const { return path_; }
    /// Frames skipped so far for being cut short or malformed - not those that are simply
    /// not UDP (IGMP, ARP, fragments of other protocols).
    [[nodiscard]] uint64_t truncated() const noexcept { return truncated_; }

private:
    static constexpr size_t BUFFER_BYTES = 1u << 20;
    /// This reader's cap on a record or a pcapng block, far above any frame a capture holds:
    /// a larger claim is taken for a corrupt file.
    static constexpr uint32_t MAX_RECORD_BYTES = 16u << 20;

    static constexpr uint32_t PCAP_MICRO = 0xa1b2c3d4;
    static constexpr uint32_t PCAP_NANO = 0xa1b23c4d;
    static constexpr uint32_t PCAPNG_SECTION = 0x0a0d0d0a;   // the same in either byte order
    static constexpr uint32_t PCAPNG_BYTE_ORDER = 0x1a2b3c4d;
    static constexpr uint32_t PCAPNG_INTERFACE = 1;
    static constexpr uint32_t PCAPNG_OBSOLETE = 2;   // the old Packet Block
    static constexpr uint32_t PCAPNG_SIMPLE = 3;
    static constexpr uint32_t PCAPNG_ENHANCED = 6;

    static constexpr uint16_t LINK_ETHERNET = 1;

    /// Ethernet, or raw IP: 101 is LINKTYPE_RAW, 12 and 14 the DLT_RAW values older writers
    /// stored, and 228 LINKTYPE_IPV4.
    static constexpr bool readable(uint32_t link_type) noexcept {
        return link_type == LINK_ETHERNET || link_type == 101 || link_type == 12 || link_type == 14 ||
               link_type == 228;
    }

    /// A pcapng interface: its link type and how its timestamps count.
    struct Interface {
        uint16_t link_type = 0;
        uint32_t snaplen = 0;
        bool binary = false;     ///< Units of 2^-exponent seconds rather than 10^-exponent.
        uint8_t exponent = 6;    ///< Microseconds, unless if_tsresol says otherwise.
        int64_t offset_s = 0;    ///< if_tsoffset, added to every timestamp.

        [[nodiscard]] uint64_t to_ns(uint64_t ts) const noexcept {
            uint64_t ns = 0;
            if (binary) {
                const uint8_t e = exponent;
                const uint64_t seconds = ts >> e;
                const uint64_t fraction = ts & ((uint64_t(1) << e) - 1);
                uint64_t scaled = (fraction & 0xffffffff) * 1'000'000'000ull;
                if (e > 32) {
                    // fraction * 1e9 can pass 64 bits, so by halves: every bit counts until the last shift.
                    scaled = ((fraction >> 32) * 1'000'000'000ull + (scaled >> 32)) >> (e - 32);
                } else {
                    scaled >>= e;
                }
                ns = seconds * 1'000'000'000ull + scaled;
            } else if (exponent <= 9) {
                ns = ts * pow10(9 - exponent);
            } else {
                ns = ts / pow10(exponent - 9);
            }
            if (offset_s < 0) {
                // Negated in unsigned arithmetic, so even INT64_MIN has a magnitude.
                const uint64_t back = (uint64_t(0) - static_cast<uint64_t>(offset_s)) * 1'000'000'000ull;
                return ns > back ? ns - back : 0;   // before the epoch: 0, which no replay window reaches
            }
            return ns + static_cast<uint64_t>(offset_s) * 1'000'000'000ull;
        }

        static constexpr uint64_t pow10(unsigned n) noexcept {
            uint64_t v = 1;
            while (n-- > 0) {
                v *= 10;
            }
            return v;
        }
    };

    /// A pcapng block, its body still in the buffer until the next read.
    struct Block {
        uint32_t type = 0;
        const uint8_t *body = nullptr;
        size_t size = 0;
    };

    [[noreturn]] void fail(const std::string &why) const {
        throw std::runtime_error(std::format("{}: {}", path_, why));
    }

    void open_pcap(uint32_t magic) {
        if (magic == std::byteswap(PCAP_MICRO) || magic == std::byteswap(PCAP_NANO)) {
            swapped_ = true;
            magic = std::byteswap(magic);
        }
        if (magic != PCAP_MICRO && magic != PCAP_NANO) {
            fail(stream_.error().empty() ? "not a pcap or pcapng capture" : stream_.error());
        }
        nano_ = magic == PCAP_NANO;
        if (!fill(24)) {
            fail(stream_.error().empty() ? "the pcap header is cut short" : stream_.error());
        }
        if (const uint16_t major = u16(data() + 4); major != 2) {
            fail(std::format("pcap version {} is not read", major));
        }
        link_type_ = u32(data() + 20) & 0xffff;   // the upper bits can carry FCS details
        if (!readable(link_type_)) {
            fail(std::format("unsupported link type {}", link_type_));
        }
        consume(24);
    }

    bool next_pcap(PcapPacket &out) {
        for (;;) {
            if (!fill(16)) {
                return end_of_stream();
            }
            const uint32_t caplen = u32(data() + 8);
            if (caplen > MAX_RECORD_BYTES) {
                error_ = std::format("a record claims {} captured bytes; the file is corrupt", caplen);
                return false;
            }
            if (!fill(16 + size_t(caplen))) {
                return end_of_stream();
            }
            const uint8_t *record = data();
            consume(16 + size_t(caplen));
            const uint64_t fraction = u32(record + 4);
            const uint64_t ts_ns = uint64_t(u32(record)) * 1'000'000'000ull + (nano_ ? fraction : fraction * 1000);
            if (parse(link_type_, record + 16, caplen, ts_ns, out)) {
                return true;
            }
        }
    }

    bool next_pcapng(PcapPacket &out) {
        Block block;
        while (next_block(block)) {
            uint32_t if_id = 0;   // not `interface`, which windows.h defines as a macro
            uint64_t ts = 0;
            size_t caplen = 0;
            const uint8_t *frame = nullptr;
            if (block.type == PCAPNG_ENHANCED || block.type == PCAPNG_OBSOLETE) {
                if (block.size < 20) {
                    return malformed("packet");
                }
                if_id = block.type == PCAPNG_ENHANCED ? u32(block.body) : u16(block.body);
                ts = (uint64_t(u32(block.body + 4)) << 32) | u32(block.body + 8);
                caplen = u32(block.body + 12);
                frame = block.body + 20;
                if (caplen > block.size - 20) {
                    return malformed("packet");
                }
            } else if (block.type == PCAPNG_SIMPLE) {
                if (block.size < 4) {
                    return malformed("simple packet");
                }
                // No captured length: the original one, cut to the block (and the snaplen below).
                caplen = std::min<size_t>(u32(block.body), block.size - 4);
                frame = block.body + 4;
            } else {
                continue;   // statistics, name resolution, custom blocks
            }
            if (if_id >= interfaces_.size()) {
                error_ = std::format("a packet names interface {}, which is not described", if_id);
                return false;
            }
            const Interface &described = interfaces_[if_id];
            if (block.type == PCAPNG_SIMPLE && described.snaplen != 0) {
                caplen = std::min<size_t>(caplen, described.snaplen);
            }
            // A simple packet has no timestamp, so libpcap's 0 stands, which no replay window reaches.
            const uint64_t ts_ns = block.type == PCAPNG_SIMPLE ? 0 : described.to_ns(ts);
            if (parse(described.link_type, frame, caplen, ts_ns, out)) {
                return true;
            }
        }
        return false;
    }

    /// The next pcapng block. Section headers set the byte order and interface blocks are
    /// recorded here; every block is returned. False at the end or on an error.
    bool next_block(Block &block) {
        if (!fill(12)) {
            return end_of_stream();
        }
        uint32_t type = 0;
        std::memcpy(&type, data(), sizeof(type));
        if (type == PCAPNG_SECTION) {
            uint32_t order = 0;
            std::memcpy(&order, data() + 8, sizeof(order));
            if (order != PCAPNG_BYTE_ORDER && order != std::byteswap(PCAPNG_BYTE_ORDER)) {
                error_ = "a pcapng section without its byte-order magic; the file is corrupt";
                return false;
            }
            swapped_ = order != PCAPNG_BYTE_ORDER;
            interfaces_.clear();   // a new section describes its own
        }
        type = u32(data());
        const uint32_t length = u32(data() + 4);
        if (length < 12 || length % 4 != 0 || length > MAX_RECORD_BYTES) {
            error_ = std::format("a pcapng block claims {} bytes; the file is corrupt", length);
            return false;
        }
        if (!fill(length)) {
            return end_of_stream();
        }
        // The length is at both ends; a block that disagrees with itself is where the damage is.
        if (const uint32_t trailing = u32(data() + length - 4); trailing != length) {
            error_ = std::format("a pcapng block of type {} says {} bytes at its start, {} at its end; the file is corrupt",
                                 type, length, trailing);
            return false;
        }
        block = {type, data() + 8, length - 12};
        consume(length);
        if (type == PCAPNG_SECTION) {
            if (block.size < 16) {
                return malformed("section header");
            }
            if (const uint16_t major = u16(block.body + 4); major != 1) {
                error_ = std::format("pcapng version {} is not read", major);
                return false;
            }
        } else if (type == PCAPNG_INTERFACE) {
            return describe_interface(block);
        }
        return true;
    }

    bool describe_interface(const Block &block) {
        if (block.size < 8) {
            return malformed("interface description");
        }
        Interface described;
        described.link_type = u16(block.body);
        described.snaplen = u32(block.body + 4);
        const uint8_t *option = block.body + 8;
        const uint8_t *end = block.body + block.size;
        while (end - option >= 4) {
            const uint16_t code = u16(option);
            const uint16_t length = u16(option + 2);
            option += 4;
            if (code == 0 || size_t(end - option) < length) {   // opt_endofopt, or cut short
                break;
            }
            if (code == 9 && length >= 1) {   // if_tsresol
                described.binary = (option[0] & 0x80) != 0;
                described.exponent = static_cast<uint8_t>(option[0] & 0x7f);
            } else if (code == 14 && length >= 8) {   // if_tsoffset
                described.offset_s = static_cast<int64_t>(u64(option));
            }
            option += std::min<size_t>((size_t(length) + 3) & ~size_t(3), size_t(end - option));
        }
        const size_t index = interfaces_.size();
        interfaces_.push_back(described);
        if (!readable(described.link_type)) {
            error_ = std::format("unsupported link type {} on interface {}", described.link_type, index);
            return false;
        }
        if (described.exponent > (described.binary ? 63 : 19)) {
            error_ = std::format("interface {} has a timestamp resolution this reader can't use", index);
            return false;
        }
        return true;
    }

    bool malformed(const char *what) {
        error_ = std::format("a pcapng {} block is malformed; the file is corrupt", what);
        return false;
    }

    /// The stream ran out before a whole record: a clean end only between records and when
    /// the decompressor found its archive whole.
    bool end_of_stream() {
        if (error_.empty()) {
            if (!stream_.error().empty()) {
                error_ = stream_.error();
            } else if (end_ > begin_) {
                error_ = std::format("the capture ends {} bytes into a record; the file is truncated", end_ - begin_);
            }
        }
        return false;
    }

    bool cut_short() noexcept {
        ++truncated_;
        return false;
    }

    bool parse(uint32_t link_type, const uint8_t *frame, size_t caplen, uint64_t ts_ns, PcapPacket &out) {
        const uint8_t *p = frame;
        size_t left = caplen;
        if (link_type == LINK_ETHERNET) {
            if (left < 14) {
                return cut_short();
            }
            uint16_t type = static_cast<uint16_t>((p[12] << 8) | p[13]);
            p += 14;
            left -= 14;
            while ((type == 0x8100 || type == 0x88a8) && left >= 4) {
                type = static_cast<uint16_t>((p[2] << 8) | p[3]);
                p += 4;
                left -= 4;
            }
            if (type == 0x8100 || type == 0x88a8) {
                return cut_short();   // a VLAN tag the capture cut off
            }
            if (type != 0x0800) {
                return false;
            }
        }
        if (left < 20) {
            return cut_short();
        }
        if ((p[0] >> 4) != 4) {
            return false;
        }
        const size_t ihl = static_cast<size_t>(p[0] & 0x0f) * 4;
        const size_t total = static_cast<size_t>((p[2] << 8) | p[3]);
        const uint16_t frag = static_cast<uint16_t>(((p[6] << 8) | p[7]) & 0x3fff);  // MF flag + offset
        // Only whole datagrams: a fragment has no UDP header to read, or no end.
        if (p[9] != 17 || frag != 0) {
            return false;
        }
        if (ihl < 20 || left < ihl + 8 || total < ihl + 8) {
            return cut_short();
        }
        const uint8_t *udp = p + ihl;
        const size_t udp_len = static_cast<size_t>((udp[4] << 8) | udp[5]);
        if (udp_len < 8) {
            return cut_short();
        }
        // A capture can cut a frame short; trust no more than was recorded.
        size_t payload = udp_len - 8;
        if (payload > left - ihl - 8) {
            return cut_short();
        }
        out.ts_ns = ts_ns;
        out.dst_addr = (uint32_t(p[16]) << 24) | (uint32_t(p[17]) << 16) | (uint32_t(p[18]) << 8) | p[19];
        out.dst_port = static_cast<uint16_t>((udp[2] << 8) | udp[3]);
        out.data = udp + 8;
        out.size = payload;
        return true;
    }

    /// At least `n` unread bytes in the buffer, reading more as needed: false when the
    /// stream ends first. Moves what is buffered, so earlier pointers into it go stale.
    bool fill(size_t n) {
        if (end_ - begin_ >= n) {
            return true;
        }
        if (begin_ > 0) {
            std::memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
            end_ -= begin_;
            begin_ = 0;
        }
        if (n > buffer_.size()) {
            buffer_.resize(std::bit_ceil(n));   // a record larger than the buffer
        }
        while (end_ < n) {
            const size_t got = stream_.read(buffer_.data() + end_, buffer_.size() - end_);
            if (got == 0) {
                return false;
            }
            end_ += got;
        }
        return true;
    }

    [[nodiscard]] const uint8_t *data() const noexcept { return buffer_.data() + begin_; }
    void consume(size_t n) noexcept { begin_ += n; }

    template <typename T>
    [[nodiscard]] T load(const uint8_t *p) const noexcept {
        T v;
        std::memcpy(&v, p, sizeof(v));
        return swapped_ ? std::byteswap(v) : v;
    }
    [[nodiscard]] uint16_t u16(const uint8_t *p) const noexcept { return load<uint16_t>(p); }
    [[nodiscard]] uint32_t u32(const uint8_t *p) const noexcept { return load<uint32_t>(p); }
    [[nodiscard]] uint64_t u64(const uint8_t *p) const noexcept { return load<uint64_t>(p); }

    std::string path_;
    detail::CaptureStream stream_;
    std::vector<uint8_t> buffer_;
    size_t begin_ = 0;   ///< The next unread byte.
    size_t end_ = 0;     ///< Past the last byte read in.
    bool pcapng_ = false;
    bool swapped_ = false;   ///< The file's byte order is not this machine's.
    bool nano_ = false;      ///< Classic pcap: nanosecond rather than microsecond timestamps.
    uint32_t link_type_ = 0;   ///< Classic pcap's one link type.
    std::vector<Interface> interfaces_;   ///< pcapng: the current section's interfaces.
    std::string error_;
    uint64_t truncated_ = 0;
};

}   // namespace slick::sim::md_feed
