#include <gtest/gtest.h>
#include <md_feed/pcap_reader.hpp>

#include "pcap_test_util.hpp"

#include <fstream>
#include <vector>

using slick::sim::md_feed::PcapPacket;
using slick::sim::md_feed::PcapReader;
using namespace slick::sim::md_feed::test;

namespace {

std::vector<PcapPacket> readAll(PcapReader &reader, std::vector<std::vector<uint8_t>> *payloads = nullptr) {
    std::vector<PcapPacket> out;
    PcapPacket p;
    while (reader.next(p)) {
        out.push_back(p);
        if (payloads) {
            payloads->emplace_back(p.data, p.data + p.size);
        }
    }
    return out;
}

/// Frames of `bytes` each, enough to span several compressed blocks.
std::vector<TestFrame> manyFrames(int count, size_t bytes) {
    std::vector<TestFrame> frames;
    for (int i = 0; i < count; ++i) {
        frames.push_back({uint64_t(i + 1) * 1000, "224.0.31.1", 14310, std::vector<uint8_t>(bytes, uint8_t(i * 7))});
    }
    return frames;
}

}   // namespace

TEST(PcapReaderTest, ParseIpv4) {
    EXPECT_EQ(slick::sim::md_feed::parse_ipv4("224.0.31.1"), (224u << 24) | (31u << 8) | 1u);
    EXPECT_THROW((void)slick::sim::md_feed::parse_ipv4("224.0.31"), std::runtime_error);
    EXPECT_THROW((void)slick::sim::md_feed::parse_ipv4("224.0.31.256"), std::runtime_error);
    EXPECT_THROW((void)slick::sim::md_feed::parse_ipv4("224.0.31.1x"), std::runtime_error);
}

TEST(PcapReaderTest, ReadsNanosecondCapture) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    write_pcap(path, {{1'700'000'000'123'456'789ull, "224.0.31.1", 14310, {1, 2, 3}},
                      {1'700'000'000'223'456'789ull, "224.0.32.3", 15312, {9}}});
    PcapReader reader(path);
    std::vector<std::vector<uint8_t>> payloads;
    const auto got = readAll(reader, &payloads);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].ts_ns, 1'700'000'000'123'456'789ull);
    EXPECT_EQ(got[0].dst_addr, slick::sim::md_feed::parse_ipv4("224.0.31.1"));
    EXPECT_EQ(got[0].dst_port, 14310);
    EXPECT_EQ(payloads[0], (std::vector<uint8_t>{1, 2, 3}));
    EXPECT_EQ(got[1].dst_port, 15312);
    EXPECT_EQ(payloads[1], (std::vector<uint8_t>{9}));
    EXPECT_TRUE(reader.error().empty());
}

TEST(PcapReaderTest, ReadsMicrosecondCaptureAsNanoseconds) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    write_pcap(path, {{1'700'000'000'123'456'000ull, "224.0.30.30", 3000, {7}}}, {.micro = true});
    PcapReader reader(path);
    const auto got = readAll(reader);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].ts_ns, 1'700'000'000'123'456'000ull);
}

TEST(PcapReaderTest, ReadsABigEndianCapture) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    write_pcap(path, {{1'700'000'000'123'456'789ull, "224.0.31.1", 14310, {1, 2}}}, {.big_endian = true});
    PcapReader reader(path);
    std::vector<std::vector<uint8_t>> payloads;
    const auto got = readAll(reader, &payloads);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].ts_ns, 1'700'000'000'123'456'789ull);
    EXPECT_EQ(got[0].dst_port, 14310);
    EXPECT_EQ(payloads[0], (std::vector<uint8_t>{1, 2}));
}

TEST(PcapReaderTest, ReadsRawIpLinkTypes) {
    for (const uint32_t link_type : {101u, 228u, 12u}) {
        TempDir dir;
        const std::string path = dir.path() + "/a.pcap";
        write_pcap(path, {{5'000'000'000ull, "224.0.31.1", 14310, {4, 2}}}, {.link_type = link_type});
        PcapReader reader(path);
        std::vector<std::vector<uint8_t>> payloads;
        ASSERT_EQ(readAll(reader, &payloads).size(), 1u) << link_type;
        EXPECT_EQ(payloads[0], (std::vector<uint8_t>{4, 2})) << link_type;
    }
}

TEST(PcapReaderTest, RefusesALinkTypeItCannotRead) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    write_pcap(path, {}, {.link_type = 113});   // Linux cooked capture
    EXPECT_THROW(PcapReader{path}, std::runtime_error);
}

TEST(PcapReaderTest, SkipsVlanTagsAndNonUdpFrames) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    TestFrame igmp;
    igmp.ts_ns = 1'000'000'000;
    igmp.igmp = true;
    igmp.payload = {0x16, 0, 0, 0, 224, 0, 30, 30};
    TestFrame tagged;
    tagged.ts_ns = 2'000'000'000;
    tagged.vlan = true;
    tagged.payload = {4, 5, 6};
    write_pcap(path, {igmp, tagged});
    PcapReader reader(path);
    std::vector<std::vector<uint8_t>> payloads;
    const auto got = readAll(reader, &payloads);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].ts_ns, 2'000'000'000ull);
    EXPECT_EQ(payloads[0], (std::vector<uint8_t>{4, 5, 6}));
}

TEST(PcapReaderTest, CountsFramesCutShortButNotOtherProtocols) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    TestFrame igmp;
    igmp.ts_ns = 1'000'000'000;
    igmp.igmp = true;
    igmp.payload = {0x16, 0, 0, 0, 224, 0, 30, 30};
    TestFrame cut;
    cut.ts_ns = 2'000'000'000;
    cut.payload = {1, 2, 3};
    cut.overclaim = 50;   // the datagram says more than the capture kept
    TestFrame whole;
    whole.ts_ns = 3'000'000'000;
    whole.payload = {4};
    write_pcap(path, {igmp, cut, whole});
    PcapReader reader(path);
    const auto got = readAll(reader);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(reader.truncated(), 1u);
}

TEST(PcapReaderTest, CountsAVlanTagTheCaptureCutOff) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    TestFrame cut;
    cut.ts_ns = 1'000'000'000;
    cut.vlan = true;
    cut.payload = {1};
    cut.keep = 16;   // the Ethernet header and half the 802.1Q tag
    write_pcap(path, {cut, {2'000'000'000, "224.0.31.1", 14310, {2}}});
    PcapReader reader(path);
    EXPECT_EQ(readAll(reader).size(), 1u);
    EXPECT_EQ(reader.truncated(), 1u);
}

TEST(PcapReaderTest, ReadsZstdAndGzipStreams) {
    for (const char *tool : {"zstd", "gzip"}) {
        for (const size_t parts : {size_t(1), size_t(3)}) {   // several frames or members back to back
            TempDir dir;
            const std::string plain = dir.path() + "/a.pcap";
            write_pcap(plain, manyFrames(500, 300));
            PcapReader reader(compress(plain, tool, parts));
            std::vector<std::vector<uint8_t>> payloads;
            const auto got = readAll(reader, &payloads);
            ASSERT_EQ(got.size(), 500u) << tool << " in " << parts;
            EXPECT_EQ(payloads[499], std::vector<uint8_t>(300, uint8_t((499 * 7) & 0xff))) << tool;
            EXPECT_TRUE(reader.error().empty()) << tool << ": " << reader.error();
        }
    }
}

TEST(PcapReaderTest, StopsEarlyOnACompressedFile) {
    TempDir dir;
    const std::string plain = dir.path() + "/a.pcap";
    write_pcap(plain, manyFrames(2000, 1000));
    PcapReader reader(compress(plain, "zstd"));
    PcapPacket p;
    ASSERT_TRUE(reader.next(p));
    // The destructor frees the stream with most of it unread.
}

TEST(PcapReaderTest, TruncatedCaptureReportsAnError) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    write_pcap(path, {{1'000'000'000, "224.0.31.1", 14310, {1, 2, 3, 4, 5, 6, 7, 8}},
                      {2'000'000'000, "224.0.31.1", 14310, {1, 2, 3, 4, 5, 6, 7, 8}}});
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 5);
    PcapReader reader(path);
    EXPECT_EQ(readAll(reader).size(), 1u);
    EXPECT_NE(reader.error().find("truncated"), std::string::npos) << reader.error();
}

TEST(PcapReaderTest, ATruncatedArchiveIsNotACleanEnd) {
    for (const char *tool : {"zstd", "gzip"}) {
        TempDir dir;
        const std::string plain = dir.path() + "/a.pcap";
        write_pcap(plain, manyFrames(2000, 200));
        const std::string packed = compress(plain, tool);
        std::filesystem::resize_file(packed, std::filesystem::file_size(packed) / 2);
        PcapReader reader(packed);
        const auto got = readAll(reader);
        EXPECT_GT(got.size(), 0u) << tool;
        EXPECT_LT(got.size(), 2000u) << tool;
        EXPECT_NE(reader.error().find("truncated"), std::string::npos) << tool << ": " << reader.error();
    }
}

TEST(PcapReaderTest, ACorruptArchiveAfterWholePacketsIsNotACleanEnd) {
    TempDir dir;
    const std::string plain = dir.path() + "/a.pcap";
    write_pcap(plain, {{1'000'000'000, "224.0.31.1", 14310, {1}}, {2'000'000'000, "224.0.31.1", 14310, {2}}});
    const std::string packed = compress(plain, "gzip");
    // Spoil the CRC in the trailer: every packet is delivered whole, then gzip fails.
    {
        std::fstream f(packed, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-8, std::ios::end);
        f.put('\x5a');
        f.put('\x5a');
    }
    PcapReader reader(packed);
    EXPECT_EQ(readAll(reader).size(), 2u);
    EXPECT_NE(reader.error().find("corrupt"), std::string::npos) << reader.error();
}

TEST(PcapReaderTest, ARecordLargerThanTheBufferIsRead) {
    for (const char *tool : {"", "zstd"}) {
        TempDir dir;
        const std::string plain = dir.path() + "/a.pcap";
        TestFrame big;   // not UDP, so skipped once read
        big.ts_ns = 1'000'000'000;
        big.igmp = true;
        big.payload.assign(3u << 20, 0x42);
        write_pcap(plain, {big, {2'000'000'000, "224.0.31.1", 14310, {5}}});
        PcapReader reader(*tool != 0 ? compress(plain, tool) : plain);
        std::vector<std::vector<uint8_t>> payloads;
        ASSERT_EQ(readAll(reader, &payloads).size(), 1u) << tool;
        EXPECT_EQ(payloads[0], std::vector<uint8_t>{5});
        EXPECT_EQ(reader.truncated(), 0u);
        EXPECT_TRUE(reader.error().empty()) << reader.error();
    }
}

TEST(PcapReaderTest, ARecordClaimingTooMuchIsAnError) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcap";
    write_pcap(path, {{1'000'000'000, "224.0.31.1", 14310, {1}}});
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(24 + 8);   // the first record's captured length
        const uint32_t huge = 0x7fffffff;
        f.write(reinterpret_cast<const char *>(&huge), 4);
    }
    PcapReader reader(path);
    EXPECT_TRUE(readAll(reader).empty());
    EXPECT_NE(reader.error().find("claims"), std::string::npos) << reader.error();
}

TEST(PcapReaderTest, ReadsPcapngInterfacesAndResolutions) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcapng";
    // Interface 0: Ethernet in microseconds (no if_tsresol). 1: raw IP in nanoseconds.
    write_pcapng(path, {{1, -1, 0}, {101, 9, 0}},
                 {{0, 1'700'000'000'123'456ull, {0, "224.0.31.1", 14310, {1}}},
                  {1, 1'700'000'000'987'654'321ull, {0, "224.0.32.3", 15312, {2, 3}}}});
    PcapReader reader(path);
    std::vector<std::vector<uint8_t>> payloads;
    const auto got = readAll(reader, &payloads);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].ts_ns, 1'700'000'000'123'456'000ull);
    EXPECT_EQ(got[0].dst_port, 14310);
    EXPECT_EQ(got[1].ts_ns, 1'700'000'000'987'654'321ull);
    EXPECT_EQ(got[1].dst_addr, slick::sim::md_feed::parse_ipv4("224.0.32.3"));
    EXPECT_EQ(payloads[1], (std::vector<uint8_t>{2, 3}));
    EXPECT_TRUE(reader.error().empty()) << reader.error();
}

TEST(PcapReaderTest, ReadsBigEndianPcapngWithABinaryResolutionAndAnOffset) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcapng";
    // 2^-20 s units, 100 s added: 5.5 s becomes 105.5 s.
    write_pcapng(path, {{1, 0x80 | 20, 100}}, {{0, (5ull << 20) | (1ull << 19), {0, "224.0.31.1", 14310, {9}}}},
                 /*big_endian=*/true);
    PcapReader reader(path);
    const auto got = readAll(reader);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].ts_ns, 105'500'000'000ull);
    EXPECT_TRUE(reader.error().empty()) << reader.error();
}

TEST(PcapReaderTest, FineBinaryResolutionsKeepEveryBit) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcapng";
    // ceil(2^e / 1e9) is the first tick of nanosecond 1; one tick less is still nanosecond 0.
    const TestFrame frame{0, "224.0.31.1", 14310, {1}};
    write_pcapng(path, {{1, 0x80 | 32, 0}, {1, 0x80 | 33, 0}, {1, 0x80 | 40, 0}, {1, 0x80 | 63, 0}},
                 {{0, 4, frame}, {0, 5, frame},
                  {1, 8, frame}, {1, 9, frame}, {1, (5ull << 33) | 9, frame},
                  {2, 1099, frame}, {2, 1100, frame},
                  {3, 9'223'372'036ull, frame}, {3, 9'223'372'037ull, frame}, {3, (1ull << 63) - 1, frame},
                  {3, ~0ull, frame}});
    PcapReader reader(path);
    std::vector<uint64_t> ts;
    for (const auto &packet : readAll(reader)) {
        ts.push_back(packet.ts_ns);
    }
    EXPECT_EQ(ts, (std::vector<uint64_t>{0, 1,
                                         0, 1, 5'000'000'001ull,
                                         0, 1,
                                         0, 1, 999'999'999ull,
                                         1'999'999'999ull}));
    EXPECT_TRUE(reader.error().empty()) << reader.error();
}

TEST(PcapReaderTest, ANegativeOffsetCountsBackAndStopsAtTheEpoch) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcapng";
    write_pcapng(path, {{1, 9, -100}},
                 {{0, 1000 * 1'000'000'000ull, {0, "224.0.31.1", 14310, {1}}},
                  {0, 50 * 1'000'000'000ull, {0, "224.0.31.1", 14310, {2}}}});   // 100 s back is before 1970
    PcapReader reader(path);
    const auto got = readAll(reader);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].ts_ns, 900 * 1'000'000'000ull);
    EXPECT_EQ(got[1].ts_ns, 0u);
}

TEST(PcapReaderTest, APcapngBlockWhoseTwoLengthsDisagreeIsAnError) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcapng";
    write_pcapng(path, {{1, -1, 0}}, {{0, 5, {0, "224.0.31.1", 14310, {1}}}});
    {
        // The packet block is last: its trailing length is the file's last 4 bytes.
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-4, std::ios::end);
        const uint32_t wrong = 4;
        f.write(reinterpret_cast<const char *>(&wrong), 4);
    }
    PcapReader reader(path);
    EXPECT_TRUE(readAll(reader).empty());
    EXPECT_NE(reader.error().find("at its end"), std::string::npos) << reader.error();
}

TEST(PcapReaderTest, AnUppercaseExtensionIsStillDecompressed) {
    TempDir dir;
    const std::string plain = dir.path() + "/a.pcap";
    write_pcap(plain, {{1'000'000'000, "224.0.31.1", 14310, {1}}, {2'000'000'000, "224.0.31.1", 14310, {2}}});
    const std::string upper = dir.path() + "/B.PCAP.ZST";
    std::filesystem::rename(compress(plain, "zstd"), upper);
    PcapReader reader(upper);
    EXPECT_EQ(readAll(reader).size(), 2u);
    EXPECT_TRUE(reader.error().empty()) << reader.error();
}

TEST(PcapReaderTest, ReadsASimplePacketWithNoTimestamp) {
    TempDir dir;
    const std::string path = dir.path() + "/a.pcapng";
    write_pcapng(path, {{1, -1, 0}}, {{0, 0, {0, "224.0.31.1", 14310, {6, 7}}, /*simple=*/true}});
    PcapReader reader(path);
    std::vector<std::vector<uint8_t>> payloads;
    const auto got = readAll(reader, &payloads);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].ts_ns, 0u);
    EXPECT_EQ(payloads[0], (std::vector<uint8_t>{6, 7}));
}

TEST(PcapReaderTest, PcapngErrors) {
    TempDir dir;
    const std::string unreadable = dir.path() + "/cooked.pcapng";
    write_pcapng(unreadable, {{113, -1, 0}}, {});
    EXPECT_THROW(PcapReader{unreadable}, std::runtime_error);

    const std::string undescribed = dir.path() + "/undescribed.pcapng";
    write_pcapng(undescribed, {{1, -1, 0}}, {{1, 5, {0, "224.0.31.1", 14310, {1}}}});
    PcapReader reader(undescribed);
    EXPECT_TRUE(readAll(reader).empty());
    EXPECT_NE(reader.error().find("interface 1"), std::string::npos) << reader.error();
}

TEST(PcapReaderTest, MissingOrInvalidFileThrows) {
    TempDir dir;
    EXPECT_THROW(PcapReader(dir.path() + "/missing.pcap.zst"), std::runtime_error);
    const std::string junk = dir.path() + "/junk.pcap";
    std::ofstream(junk) << "not a capture at all, just text";
    EXPECT_THROW(PcapReader{junk}, std::runtime_error);
    const std::string not_zstd = dir.path() + "/junk.pcap.zst";
    std::ofstream(not_zstd) << "not zstd either";
    EXPECT_THROW(PcapReader{not_zstd}, std::runtime_error);
    const std::string empty = dir.path() + "/empty.pcap";
    std::ofstream{empty};
    EXPECT_THROW(PcapReader{empty}, std::runtime_error);
}
