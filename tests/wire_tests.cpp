#include "openport_wire.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL wire_tests.cpp:" << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)

std::vector<std::uint8_t> as_bytes(std::string_view text) {
    std::vector<std::uint8_t> out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<std::uint8_t>(ch));
    }
    return out;
}

std::vector<std::uint8_t> make_ar5(
    std::uint8_t flags,
    std::uint32_t ts_us,
    std::uint32_t can_id,
    std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> rec;
    rec.push_back(static_cast<std::uint8_t>('a'));
    rec.push_back(static_cast<std::uint8_t>('r'));
    rec.push_back(static_cast<std::uint8_t>('5'));
    rec.push_back(static_cast<std::uint8_t>(9U + payload.size()));
    rec.push_back(flags);
    rec.push_back(static_cast<std::uint8_t>((ts_us >> 24U) & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>((ts_us >> 16U) & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>((ts_us >> 8U) & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>(ts_us & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>((can_id >> 24U) & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>((can_id >> 16U) & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>((can_id >> 8U) & 0xFFU));
    rec.push_back(static_cast<std::uint8_t>(can_id & 0xFFU));
    rec.insert(rec.end(), payload.begin(), payload.end());
    return rec;
}

void test_sequence_counter_wraparound() {
    openport2::wire::SequenceCounter seq;
    CHECK(seq.next() == 1U);
    CHECK(seq.next() == 2U);

    seq.reset(0xFFFEU);
    CHECK(seq.next() == 0xFFFFU);
    CHECK(seq.next() == 1U);
    CHECK(seq.next() == 2U);
}

void test_command_builders() {
    using namespace openport2;
    using namespace openport2::wire;

    CHECK(build_identify() == as_bytes("\r\n\r\nati\r\n"));
    CHECK(build_reset_channels(1U) == as_bytes("ata 1\r\n"));
    CHECK(build_connect_can(500'000U, 2U) == as_bytes("ato5 0 500000 0 2\r\n"));
    CHECK(build_set_loopback(false, 3U) == as_bytes("ats5 3 0 3\r\n"));
    CHECK(build_set_loopback(true, 4U) == as_bytes("ats5 3 1 4\r\n"));
    CHECK(build_disconnect_can(5U) == as_bytes("atc5 5\r\n"));
    CHECK(build_reset_device(6U) == as_bytes("atz 6\r\n"));
    CHECK(build_remove_filter(7U, 8U) == as_bytes("atk5 7 8\r\n"));
    CHECK(build_clear_filters(9U) == as_bytes("atk5 -1 9\r\n"));
    CHECK(build_stop_periodic(12U, 13U) == as_bytes("atn5 12 13\r\n"));
    CHECK(build_clear_periodic(14U) == as_bytes("atl5 14\r\n"));
    CHECK(build_read_vbatt(15U) == as_bytes("atr 16 15\r\n"));

    // Hardware pass filter with big-endian mask/pattern.
    {
        std::vector<std::uint8_t> expected = as_bytes("atf5 1 0 4 20\r\n");
        const std::array<std::uint8_t, 8> bin = {0x00, 0x00, 0x07, 0xFF, 0x00, 0x00, 0x06, 0xB0};
        expected.insert(expected.end(), bin.begin(), bin.end());
        CHECK(build_add_pass_filter(0x7FFU, 0x6B0U, 20U) == expected);
    }

    // Blocking TX with ISO15765_FRAME_PAD (0x40 = 64).
    {
        const std::array<std::uint8_t, 6> payload = {0xA0, 0x0F, 0x8A, 0xFF, 0x32, 0xFF};
        std::vector<std::uint8_t> expected = as_bytes("att5 10 64 250000 21\r\n");
        const std::array<std::uint8_t, 4> id_be = {0x00, 0x00, 0x07, 0x40};
        expected.insert(expected.end(), id_be.begin(), id_be.end());
        expected.insert(expected.end(), payload.begin(), payload.end());
        CHECK(build_tx_can_blocking(0x740U, payload, 250U, TxFlags::PadTo8, 21U) == expected);
    }

    // Fire-and-forget TX (timeout_ms == 0 -> 50000 us, no seq, true DLC).
    {
        const std::array<std::uint8_t, 3> payload = {0x11, 0x22, 0x33};
        std::vector<std::uint8_t> expected = as_bytes("att5 7 0 50000\r\n");
        const std::array<std::uint8_t, 4> id_be = {0x00, 0x00, 0x02, 0x00};
        expected.insert(expected.end(), id_be.begin(), id_be.end());
        expected.insert(expected.end(), payload.begin(), payload.end());
        CHECK(build_tx_can_async(0x200U, payload, TxFlags::None) == expected);
    }

    // Periodic TX (atm5 5000 0 64 11 <seq>).
    {
        const std::array<std::uint8_t, 7> payload = {0x01, 0xC0, 0x00, 0x10, 0x00, 0x03, 0x01};
        std::vector<std::uint8_t> expected = as_bytes("atm5 5000 0 64 11 22\r\n");
        const std::array<std::uint8_t, 4> id_be = {0x00, 0x00, 0x02, 0x00};
        expected.insert(expected.end(), id_be.begin(), id_be.end());
        expected.insert(expected.end(), payload.begin(), payload.end());
        CHECK(build_start_periodic(0x200U, payload, 5U, TxFlags::PadTo8, 22U) == expected);
    }
}

void test_ar5_flag_bits_and_payload_hazards() {
    using namespace openport2;
    using namespace openport2::wire;

    // Payload intentionally embeds "ar5", "\r\n", and ASCII reply fragments.
    const std::array<std::uint8_t, 8> hazard_payload = {
        static_cast<std::uint8_t>('a'),
        static_cast<std::uint8_t>('r'),
        static_cast<std::uint8_t>('5'),
        static_cast<std::uint8_t>('\r'),
        static_cast<std::uint8_t>('\n'),
        static_cast<std::uint8_t>('a'),
        static_cast<std::uint8_t>('r'),
        static_cast<std::uint8_t>('o'),
    };
    const std::array<std::uint8_t, 2> short_payload = {0xDE, 0xAD};

    std::vector<std::uint8_t> stream;
    auto append = [&](const std::vector<std::uint8_t>& chunk) {
        stream.insert(stream.end(), chunk.begin(), chunk.end());
    };

    // Leading CRLF + unsolicited WinUSB RTC ack + normal hazard frame.
    append(as_bytes("\r\narp 5 0\r\n"));
    append(make_ar5(0x00U, 0xFFFFFFFEU, 0x00000300U, hazard_payload));
    // Suppressed frame (bit 0x08) must be silently dropped.
    append(make_ar5(kAr5FlagSuppress, 0x00000001U, 0x00000740U, short_payload));
    // Suppressed + extended (0x08 | 0x02) must still be dropped.
    append(make_ar5(static_cast<std::uint8_t>(kAr5FlagSuppress | kAr5FlagExtendedId),
                    0x00000002U,
                    0x18DAF110U,
                    short_payload));
    // Extended 29-bit frame (0x02).
    append(make_ar5(kAr5FlagExtendedId, 0x00000003U, 0x18DAF110U, short_payload));
    // TX echo frame (0x20) with DLC=0.
    append(make_ar5(kAr5FlagTxEcho, 0x80000001U, 0x00000200U, {}));
    // Extended + TX echo (0x22).
    append(make_ar5(static_cast<std::uint8_t>(kAr5FlagExtendedId | kAr5FlagTxEcho),
                    0x01020304U,
                    0x12345678U,
                    short_payload));
    // Non-CAN short ar5 event record (body_len = 5) must be skipped without breaking sync.
    stream.insert(stream.end(), {'a', 'r', '5', 5U, 0x00U, 0x01U, 0x02U, 0x03U, 0x04U});
    // Followed immediately by ASCII replies.
    append(as_bytes("aro 42\r\n"));
    append(as_bytes("arr 16 12650 43\r\n"));
    append(as_bytes("arf 5 3 44\r\n"));
    append(as_bytes("arm 5 9 45\r\n"));
    append(as_bytes("are 9 46\r\n"));
    append(as_bytes("ari main code version : 1.17.4877\r\n"));

    // Verify identical parse across 1-byte, 7-byte, and 64-byte USB chunking.
    for (const std::size_t chunk_size : {std::size_t{1U}, std::size_t{7U}, std::size_t{64U}}) {
        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;

        for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
            const std::size_t n = std::min(chunk_size, stream.size() - off);
            demuxer.feed(std::span<const std::uint8_t>(stream.data() + off, n), frames, replies);
        }

        CHECK(demuxer.pending_bytes() == 0U);
        CHECK(frames.size() == 4U);
        if (frames.size() == 4U) {
            CHECK(frames[0].can_id == 0x300U);
            CHECK(frames[0].timestamp_us == 0xFFFFFFFEU);
            CHECK(frames[0].dlc == 8U);
            CHECK(!frames[0].is_extended);
            CHECK(!frames[0].is_tx_echo);
            CHECK(std::equal(frames[0].payload().begin(), frames[0].payload().end(), hazard_payload.begin()));

            CHECK(frames[1].can_id == 0x18DAF110U);
            CHECK(frames[1].timestamp_us == 3U);
            CHECK(frames[1].dlc == 2U);
            CHECK(frames[1].is_extended);
            CHECK(!frames[1].is_tx_echo);
            CHECK(frames[1].data[0] == 0xDE && frames[1].data[1] == 0xAD);

            CHECK(frames[2].can_id == 0x200U);
            CHECK(frames[2].timestamp_us == 0x80000001U);
            CHECK(frames[2].dlc == 0U);
            CHECK(!frames[2].is_extended);
            CHECK(frames[2].is_tx_echo);

            CHECK(frames[3].can_id == 0x12345678U);
            CHECK(frames[3].timestamp_us == 0x01020304U);
            CHECK(frames[3].is_extended);
            CHECK(frames[3].is_tx_echo);
        }

        CHECK(replies.size() == 7U);
        if (replies.size() == 7U) {
            CHECK(replies[0].kind == ReplyKind::ParamAck);

            CHECK(replies[1].kind == ReplyKind::Ok);
            CHECK(replies[1].has_seq && replies[1].seq == 42U);

            CHECK(replies[2].kind == ReplyKind::ReadValue);
            CHECK(replies[2].proto_or_param == 16U);
            CHECK(replies[2].value == 12650U);
            CHECK(replies[2].has_seq && replies[2].seq == 43U);

            CHECK(replies[3].kind == ReplyKind::FilterStarted);
            CHECK(replies[3].proto_or_param == 5U);
            CHECK(replies[3].value == 3U);
            CHECK(replies[3].has_seq && replies[3].seq == 44U);

            CHECK(replies[4].kind == ReplyKind::PeriodicStarted);
            CHECK(replies[4].proto_or_param == 5U);
            CHECK(replies[4].value == 9U);
            CHECK(replies[4].has_seq && replies[4].seq == 45U);

            CHECK(replies[5].kind == ReplyKind::Error);
            CHECK(replies[5].error_code == 9);
            CHECK(replies[5].has_seq && replies[5].seq == 46U);

            CHECK(replies[6].kind == ReplyKind::Version);
            CHECK(replies[6].text == "1.17.4877");
        }
    }
}

void test_demuxer_resync_after_stray_bytes_and_dlc1_frames() {
    using namespace openport2;
    using namespace openport2::wire;

    // B02: 1 stray byte followed by 100 DLC=1 ar5 frames (body_len == 0x0A == '\n') + valid reply.
    {
        std::vector<std::uint8_t> stream;
        stream.push_back(0xFFU);
        const std::array<std::uint8_t, 1> payload = {0x42U};
        for (std::uint32_t i = 0U; i < 100U; ++i) {
            const auto rec = make_ar5(0x00U, 0x01010101U + i, 0x300U + (i & 0x0FU), payload);
            stream.insert(stream.end(), rec.begin(), rec.end());
        }
        const auto tail = as_bytes("aro 99\r\n");
        stream.insert(stream.end(), tail.begin(), tail.end());

        for (const std::size_t chunk_size :
             {std::size_t{1U}, std::size_t{2U}, std::size_t{3U}, std::size_t{7U}, std::size_t{64U}}) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;

            for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
                const std::size_t n = std::min(chunk_size, stream.size() - off);
                demuxer.feed(std::span<const std::uint8_t>(stream.data() + off, n), frames, replies);
            }

            CHECK(demuxer.pending_bytes() == 0U);
            CHECK(frames.size() == 100U);
            if (frames.size() == 100U) {
                CHECK(frames.front().can_id == 0x300U);
                CHECK(frames.front().dlc == 1U);
                CHECK(frames.front().data[0] == 0x42U);
                CHECK(frames.back().timestamp_us == 0x01010101U + 99U);
            }
            CHECK(replies.size() == 1U);
            if (replies.size() == 1U) {
                CHECK(replies[0].kind == ReplyKind::Ok);
                CHECK(replies[0].has_seq && replies[0].seq == 99U);
            }
        }
    }

    // B02: Stray prefix ending in 'a' / "ar" split across chunks and truncated ASCII interrupted by ar5.
    {
        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;

        const std::array<std::uint8_t, 4> chunk1 = {0xDE, 0xAD, static_cast<std::uint8_t>('a'),
                                                    static_cast<std::uint8_t>('r')};
        const std::array<std::uint8_t, 1> payload = {0x7EU};
        const auto rec = make_ar5(0x00U, 0x11223344U, 0x401U, payload);
        std::vector<std::uint8_t> chunk2(rec.begin() + 2, rec.end()); // "5\x0A..."
        const auto interrupted = as_bytes("aro 4");
        chunk2.insert(chunk2.end(), interrupted.begin(), interrupted.end());
        chunk2.insert(chunk2.end(), rec.begin(), rec.end());
        const auto ok_tail = as_bytes("aro 88\r\n");
        chunk2.insert(chunk2.end(), ok_tail.begin(), ok_tail.end());

        demuxer.feed(chunk1, frames, replies);
        demuxer.feed(chunk2, frames, replies);

        CHECK(demuxer.pending_bytes() == 0U);
        CHECK(frames.size() == 2U);
        CHECK(replies.size() == 1U);
        if (replies.size() == 1U) {
            CHECK(replies[0].kind == ReplyKind::Ok && replies[0].has_seq && replies[0].seq == 88U);
        }
    }

    // B02: Oversized unterminated ASCII prefix (> 4096 bytes) resyncs without wiping valid tail bytes.
    {
        std::vector<std::uint8_t> stream = as_bytes("aro ");
        stream.insert(stream.end(), 5000U, static_cast<std::uint8_t>('x'));
        const auto rec = make_ar5(0x00U, 0x22334455U, 0x555U, {});
        stream.insert(stream.end(), rec.begin(), rec.end());
        const auto tail = as_bytes("aro 77\r\n");
        stream.insert(stream.end(), tail.begin(), tail.end());

        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;
        demuxer.feed(stream, frames, replies);

        CHECK(demuxer.pending_bytes() == 0U);
        CHECK(frames.size() == 1U);
        if (frames.size() == 1U) {
            CHECK(frames[0].can_id == 0x555U && frames[0].dlc == 0U);
        }
        CHECK(replies.size() == 1U);
        if (replies.size() == 1U) {
            CHECK(replies[0].kind == ReplyKind::Ok && replies[0].has_seq && replies[0].seq == 77U);
        }
    }
}

void test_reject_trailing_tokens_in_ascii_replies() {
    using namespace openport2;
    using namespace openport2::wire;

    // B19: Trailing tokens/garbage on aro, are, arf, arm, arr must be rejected.
    const std::array<std::string_view, 5> malformed = {
        std::string_view("aro 42 garbage\r\n"),
        std::string_view("are 9 43 garbage\r\n"),
        std::string_view("arf 5 1 44 garbage\r\n"),
        std::string_view("arm 5 2 45 garbage\r\n"),
        std::string_view("arr 16 12450 46 \0\x01\r\n", 20U),
    };

    for (const std::string_view line : malformed) {
        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;
        demuxer.feed(
            std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(line.data()),
                line.size()),
            frames,
            replies);
        CHECK(frames.empty());
        CHECK(replies.empty());
        CHECK(demuxer.pending_bytes() == 0U);
    }

    // B19 + B02: Merged replies on one line reject the malformed leading "aro 47"
    // and resync to recover the valid embedded "are 9 48".
    {
        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;
        const auto bytes = as_bytes("aro 47 are 9 48\r\n");
        demuxer.feed(bytes, frames, replies);
        CHECK(frames.empty());
        CHECK(replies.size() == 1U);
        if (replies.size() == 1U) {
            CHECK(replies[0].kind == ReplyKind::Error);
            CHECK(replies[0].error_code == 9);
            CHECK(replies[0].has_seq && replies[0].seq == 48U);
        }
    }

    // Free-form ari and arp remain accepted (including bare/empty ari for M7 handling).
    {
        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;
        const auto bytes = as_bytes("ari main code version : 1.17.4877\r\narp 5 0 extra\r\nari\r\nari\n");
        demuxer.feed(bytes, frames, replies);
        CHECK(replies.size() == 4U);
        if (replies.size() == 4U) {
            CHECK(replies[0].kind == ReplyKind::Version && replies[0].text == "1.17.4877");
            CHECK(replies[1].kind == ReplyKind::ParamAck);
            CHECK(replies[2].kind == ReplyKind::Version && replies[2].text.empty());
            CHECK(replies[3].kind == ReplyKind::Version && replies[3].text.empty());
        }
    }
}

void test_ar5_can_id_bounds_and_torn_record_recovery() {
    using namespace openport2;
    using namespace openport2::wire;

    // #03: Torn zero-payload ar5 missing its 4-byte CAN ID followed by intact 0x300 frame.
    // The torn header's body[5..8] would read 'a','r','5',0x09 (0x61723509 > 0x7FF),
    // so it must be rejected and resynced to recover the intact 0x300 frame.
    {
        const std::array<std::uint8_t, 2> intact_payload = {0x11, 0x22};
        const auto intact = make_ar5(0x00U, 0x01020304U, 0x300U, intact_payload);

        // Torn ar5 prefix: header (4 bytes) + flags (1) + timestamp containing 'a' (4), missing ID.
        std::vector<std::uint8_t> stream = {
            static_cast<std::uint8_t>('a'),
            static_cast<std::uint8_t>('r'),
            static_cast<std::uint8_t>('5'),
            9U,
            0x00U,
            static_cast<std::uint8_t>('a'),
            0x02U,
            0x03U,
            0x04U,
        };
        stream.insert(stream.end(), intact.begin(), intact.end());

        for (const std::size_t chunk_size : {std::size_t{1U}, std::size_t{7U}, std::size_t{64U}}) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;
            for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
                const std::size_t n = std::min(chunk_size, stream.size() - off);
                demuxer.feed(std::span<const std::uint8_t>(stream.data() + off, n), frames, replies);
            }
            CHECK(demuxer.pending_bytes() == 0U);
            CHECK(replies.empty());
            CHECK(frames.size() == 1U);
            if (frames.size() == 1U) {
                CHECK(frames[0].can_id == 0x300U);
                CHECK(!frames[0].is_extended);
                CHECK(frames[0].dlc == 2U);
                CHECK(frames[0].data[0] == 0x11U && frames[0].data[1] == 0x22U);
            }
        }
    }

    // #03: Exact 11-bit and 29-bit CAN ID boundary enforcement.
    {
        const std::array<std::uint8_t, 1> p = {0x5AU};
        std::vector<std::uint8_t> stream;
        auto append = [&](const std::vector<std::uint8_t>& rec) {
            stream.insert(stream.end(), rec.begin(), rec.end());
        };

        append(make_ar5(0x00U, 1U, kMaxCan11Id, p));                     // Valid max 11-bit (0x7FF).
        append(make_ar5(0x00U, 2U, kMaxCan11Id + 1U, p));                // Invalid 11-bit (0x800).
        append(make_ar5(kAr5FlagExtendedId, 3U, kMaxCan29Id, p));        // Valid max 29-bit (0x1FFFFFFF).
        append(make_ar5(kAr5FlagExtendedId, 4U, kMaxCan29Id + 1U, p));   // Invalid 29-bit (0x20000000).
        append(make_ar5(0x00U, 5U, 0x123U, p));                          // Valid trailing frame.

        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;
        demuxer.feed(stream, frames, replies);

        CHECK(demuxer.pending_bytes() == 0U);
        CHECK(replies.empty());
        CHECK(frames.size() == 3U);
        if (frames.size() == 3U) {
            CHECK(frames[0].can_id == kMaxCan11Id && !frames[0].is_extended);
            CHECK(frames[1].can_id == kMaxCan29Id && frames[1].is_extended);
            CHECK(frames[2].can_id == 0x123U && !frames[2].is_extended);
        }
    }
}

void test_interrupted_freeform_and_numeric_replies_resync_immediately() {
    using namespace openport2;
    using namespace openport2::wire;

    // #04: Interrupted arp / ari followed by binary ar5 (no 0x0A byte) and arr reply.
    for (const std::string_view prefix :
         {std::string_view("arp 5"), std::string_view("ari main code version : ")}) {
        const std::array<std::uint8_t, 2> payload = {0xAA, 0xBB}; // body_len = 11 (0x0B), no 0x0A.
        const auto frame_rec = make_ar5(0x00U, 0x11223344U, 0x321U, payload);
        const auto vbatt_rec = as_bytes("arr 16 12450 4\r\n");

        std::vector<std::uint8_t> stream = as_bytes(prefix);
        stream.insert(stream.end(), frame_rec.begin(), frame_rec.end());
        stream.insert(stream.end(), vbatt_rec.begin(), vbatt_rec.end());

        for (const std::size_t chunk_size : {std::size_t{1U}, std::size_t{7U}, std::size_t{64U}}) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;
            for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
                const std::size_t n = std::min(chunk_size, stream.size() - off);
                demuxer.feed(std::span<const std::uint8_t>(stream.data() + off, n), frames, replies);
            }

            CHECK(demuxer.pending_bytes() == 0U);
            CHECK(frames.size() == 1U);
            if (frames.size() == 1U) {
                CHECK(frames[0].can_id == 0x321U);
                CHECK(frames[0].dlc == 2U);
                CHECK(frames[0].data[0] == 0xAAU && frames[0].data[1] == 0xBBU);
            }
            CHECK(replies.size() == 1U);
            if (replies.size() == 1U) {
                CHECK(replies[0].kind == ReplyKind::ReadValue);
                CHECK(replies[0].proto_or_param == 16U);
                CHECK(replies[0].value == 12450U);
                CHECK(replies[0].has_seq && replies[0].seq == 4U);
            }
        }
    }

    // #04 defense in depth: non-printable bytes inside newline-terminated ari / arp are rejected.
    {
        const std::array<std::string_view, 4> bad_freeform = {
            std::string_view("ari 1.17\0bad\r\n", 14U),
            std::string_view("arp 5 \x01\x02\r\n", 10U),
            std::string_view("ari \x7F\r\n", 7U),
            std::string_view("arp \x80\r\n", 7U),
        };
        for (const std::string_view line : bad_freeform) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;
            demuxer.feed(
                std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t*>(line.data()),
                    line.size()),
                frames,
                replies);
            CHECK(frames.empty());
            CHECK(replies.empty());
            CHECK(demuxer.pending_bytes() == 0U);
        }
    }

    // #05: Partial numeric reply ("aro 4") followed by complete ar5 with NO '\n' anywhere in stream.
    {
        const std::array<std::uint8_t, 2> payload = {0xDE, 0xAD}; // body_len = 11 (0x0B), no 0x0A.
        const auto frame_rec = make_ar5(0x00U, 0x01020304U, 0x444U, payload);

        std::vector<std::uint8_t> stream = as_bytes("aro 4");
        stream.insert(stream.end(), frame_rec.begin(), frame_rec.end());

        for (const std::size_t chunk_size :
             {std::size_t{1U}, std::size_t{7U}, std::size_t{64U}, std::size_t{512U}}) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;
            for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
                const std::size_t n = std::min(chunk_size, stream.size() - off);
                demuxer.feed(std::span<const std::uint8_t>(stream.data() + off, n), frames, replies);
            }

            CHECK(demuxer.pending_bytes() == 0U);
            CHECK(replies.empty());
            CHECK(frames.size() == 1U);
            if (frames.size() == 1U) {
                CHECK(frames[0].can_id == 0x444U);
                CHECK(frames[0].dlc == 2U);
                CHECK(frames[0].data[0] == 0xDEU && frames[0].data[1] == 0xADU);
            }
        }
    }
}

void test_compact_and_spaced_arf_arm_arr_replies() {
    using namespace openport2;
    using namespace openport2::wire;

    // 1. Compact real-hardware replies (arf5, arm5, arr16) and spaced forms interleaved with ar5.
    {
        const std::array<std::uint8_t, 2> payload = {0x12U, 0x34U};
        std::vector<std::uint8_t> stream;
        auto append = [&](const std::vector<std::uint8_t>& chunk) {
            stream.insert(stream.end(), chunk.begin(), chunk.end());
        };

        append(as_bytes("arf5 0 44\r\n"));
        append(make_ar5(0x00U, 0x00000100U, 0x301U, payload));
        append(as_bytes("arm5 9 45\r\n"));
        append(as_bytes("arr16 12650 46\r\n"));
        append(as_bytes("arf 5 3 47\r\n"));
        append(as_bytes("arm 5 11 48\r\n"));
        append(as_bytes("arr 16 12700 49\r\n"));

        for (const std::size_t chunk_size :
             {std::size_t{1U}, std::size_t{2U}, std::size_t{3U}, std::size_t{7U}, std::size_t{64U}}) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;
            for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
                const std::size_t n = std::min(chunk_size, stream.size() - off);
                demuxer.feed(std::span<const std::uint8_t>(stream.data() + off, n), frames, replies);
            }

            CHECK(demuxer.pending_bytes() == 0U);
            CHECK(frames.size() == 1U);
            if (frames.size() == 1U) {
                CHECK(frames[0].can_id == 0x301U);
                CHECK(frames[0].dlc == 2U);
            }
            CHECK(replies.size() == 6U);
            if (replies.size() == 6U) {
                CHECK(replies[0].kind == ReplyKind::FilterStarted);
                CHECK(replies[0].proto_or_param == 5U);
                CHECK(replies[0].value == 0U);
                CHECK(replies[0].has_seq && replies[0].seq == 44U);

                CHECK(replies[1].kind == ReplyKind::PeriodicStarted);
                CHECK(replies[1].proto_or_param == 5U);
                CHECK(replies[1].value == 9U);
                CHECK(replies[1].has_seq && replies[1].seq == 45U);

                CHECK(replies[2].kind == ReplyKind::ReadValue);
                CHECK(replies[2].proto_or_param == 16U);
                CHECK(replies[2].value == 12650U);
                CHECK(replies[2].has_seq && replies[2].seq == 46U);

                CHECK(replies[3].kind == ReplyKind::FilterStarted);
                CHECK(replies[3].proto_or_param == 5U);
                CHECK(replies[3].value == 3U);
                CHECK(replies[3].has_seq && replies[3].seq == 47U);

                CHECK(replies[4].kind == ReplyKind::PeriodicStarted);
                CHECK(replies[4].proto_or_param == 5U);
                CHECK(replies[4].value == 11U);
                CHECK(replies[4].has_seq && replies[4].seq == 48U);

                CHECK(replies[5].kind == ReplyKind::ReadValue);
                CHECK(replies[5].proto_or_param == 16U);
                CHECK(replies[5].value == 12700U);
                CHECK(replies[5].has_seq && replies[5].seq == 49U);
            }
        }
    }

    // 2. Malformed compact tags, trailing/missing tokens, and non-compact digit tags must be rejected.
    {
        const std::array<std::string_view, 14> malformed = {
            std::string_view("arf5x 1 2\r\n"),
            std::string_view("arm5x 1 2\r\n"),
            std::string_view("arr16x 12450 2\r\n"),
            std::string_view("arf-5 1 2\r\n"),
            std::string_view("arf5-1 2 3\r\n"),
            std::string_view("arf5\r\n"),
            std::string_view("arf5 1\r\n"),
            std::string_view("arf5 1 2 3\r\n"),
            std::string_view("arm5 1 2 extra\r\n"),
            std::string_view("arr16 12450 2 extra\r\n"),
            std::string_view("aro5\r\n"),
            std::string_view("are9 1\r\n"),
            std::string_view("ari1.17\r\n"),
            std::string_view("arp5 0\r\n"),
        };

        for (const std::string_view line : malformed) {
            StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<WireReply> replies;
            demuxer.feed(as_bytes(line), frames, replies);
            CHECK(frames.empty());
            CHECK(replies.empty());
            CHECK(demuxer.pending_bytes() == 0U);
        }
    }

    // 3. Eager resync (#04/#05): interrupted compact replies followed by binary ar5 (no '\n')
    // or another valid reply recover immediately without waiting for a newline.
    {
        const std::array<std::uint8_t, 2> payload = {0xBEU, 0xEFU};
        const auto frame_rec = make_ar5(0x00U, 0x05060708U, 0x515U, payload);

        for (const std::string_view prefix :
             {std::string_view("arf5"), std::string_view("arf5 1"), std::string_view("arm5 2"),
              std::string_view("arr16 124")}) {
            std::vector<std::uint8_t> stream = as_bytes(prefix);
            stream.insert(stream.end(), frame_rec.begin(), frame_rec.end());

            for (const std::size_t chunk_size :
                 {std::size_t{1U}, std::size_t{2U}, std::size_t{7U}, std::size_t{64U}}) {
                StreamDemuxer demuxer;
                std::vector<RxFrame> frames;
                std::vector<WireReply> replies;
                for (std::size_t off = 0U; off < stream.size(); off += chunk_size) {
                    const std::size_t n = std::min(chunk_size, stream.size() - off);
                    demuxer.feed(
                        std::span<const std::uint8_t>(stream.data() + off, n),
                        frames,
                        replies);
                }
                CHECK(demuxer.pending_bytes() == 0U);
                CHECK(replies.empty());
                CHECK(frames.size() == 1U);
                if (frames.size() == 1U) {
                    CHECK(frames[0].can_id == 0x515U);
                    CHECK(frames[0].dlc == 2U);
                    CHECK(frames[0].data[0] == 0xBEU && frames[0].data[1] == 0xEFU);
                }
            }
        }
    }

    // 4. Malformed compact tag or merged compact replies recover the valid trailing reply.
    {
        StreamDemuxer demuxer;
        std::vector<RxFrame> frames;
        std::vector<WireReply> replies;
        demuxer.feed(
            as_bytes("arf5x 1 2 arf5 7 88\r\narm5 1 2 arr16 12500 89\r\n"),
            frames,
            replies);
        CHECK(demuxer.pending_bytes() == 0U);
        CHECK(frames.empty());
        CHECK(replies.size() == 2U);
        if (replies.size() == 2U) {
            CHECK(replies[0].kind == ReplyKind::FilterStarted);
            CHECK(replies[0].proto_or_param == 5U);
            CHECK(replies[0].value == 7U);
            CHECK(replies[0].has_seq && replies[0].seq == 88U);

            CHECK(replies[1].kind == ReplyKind::ReadValue);
            CHECK(replies[1].proto_or_param == 16U);
            CHECK(replies[1].value == 12500U);
            CHECK(replies[1].has_seq && replies[1].seq == 89U);
        }
    }
}

} // namespace

int main() {
    test_sequence_counter_wraparound();
    test_command_builders();
    test_ar5_flag_bits_and_payload_hazards();
    test_demuxer_resync_after_stray_bytes_and_dlc1_frames();
    test_reject_trailing_tokens_in_ascii_replies();
    test_ar5_can_id_bounds_and_torn_record_recovery();
    test_interrupted_freeform_and_numeric_replies_resync_immediately();
    test_compact_and_spaced_arf_arm_arr_replies();

    if (g_failures != 0) {
        std::cerr << "openport2_wire_tests: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "openport2_wire_tests: ALL PASSED\n";
    return 0;
}
