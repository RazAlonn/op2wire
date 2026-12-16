#include "openport_wire.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <optional>
#include <string_view>

namespace openport2::wire {

namespace {

constexpr std::size_t kMaxAsciiLineBytes = 4096U;
constexpr std::size_t kAr5HeaderBytes = 4U;
constexpr std::size_t kAr5MinCanBodyBytes = 9U;  // flags(1) + ts(4) + can_id(4) + payload(0)
constexpr std::size_t kAr5MaxCanBodyBytes = 17U; // flags(1) + ts(4) + can_id(4) + payload(8)

void append_str(std::vector<std::uint8_t>& dst, std::string_view text) {
    dst.reserve(dst.size() + text.size());
    for (const char ch : text) {
        dst.push_back(static_cast<std::uint8_t>(ch));
    }
}

void append_u64(std::vector<std::uint8_t>& dst, std::uint64_t value) {
    std::array<char, 24> tmp{};
    const auto [ptr, ec] = std::to_chars(tmp.data(), tmp.data() + tmp.size(), value);
    if (ec == std::errc{}) {
        append_str(dst, std::string_view(tmp.data(), static_cast<std::size_t>(ptr - tmp.data())));
    }
}

void append_be32(std::vector<std::uint8_t>& dst, std::uint32_t value) {
    dst.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
    dst.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    dst.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    dst.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

[[nodiscard]] std::uint32_t read_be32(const std::uint8_t* ptr) noexcept {
    return (static_cast<std::uint32_t>(ptr[0]) << 24U) |
           (static_cast<std::uint32_t>(ptr[1]) << 16U) |
           (static_cast<std::uint32_t>(ptr[2]) << 8U) |
           static_cast<std::uint32_t>(ptr[3]);
}

[[nodiscard]] std::string_view trim_ws(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
        text.remove_prefix(1U);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1U);
    }
    return text;
}

[[nodiscard]] bool next_token(std::string_view& rest, std::string_view& out_token) noexcept {
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1U);
    }
    if (rest.empty()) {
        out_token = {};
        return false;
    }
    const std::size_t pos = rest.find_first_of(" \t");
    if (pos == std::string_view::npos) {
        out_token = rest;
        rest = {};
    } else {
        out_token = rest.substr(0U, pos);
        rest.remove_prefix(pos);
    }
    return true;
}

template <typename Int>
[[nodiscard]] bool parse_int(std::string_view token, Int& out_value) noexcept {
    if (token.empty()) {
        return false;
    }
    Int parsed = 0;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out_value = parsed;
    return true;
}

[[nodiscard]] bool is_ascii_reply_tag(std::uint8_t third_byte) noexcept {
    switch (static_cast<char>(third_byte)) {
    case 'i':
    case 'o':
    case 'e':
    case 'f':
    case 'm':
    case 'r':
    case 'p':
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool is_freeform_ascii_tag(std::uint8_t third_byte) noexcept {
    return third_byte == static_cast<std::uint8_t>('i') ||
           third_byte == static_cast<std::uint8_t>('p');
}

[[nodiscard]] bool is_allowed_numeric_reply_byte(std::uint8_t byte) noexcept {
    return (byte >= static_cast<std::uint8_t>('0') && byte <= static_cast<std::uint8_t>('9')) ||
           byte == static_cast<std::uint8_t>(' ') ||
           byte == static_cast<std::uint8_t>('\t') ||
           byte == static_cast<std::uint8_t>('\r') ||
           byte == static_cast<std::uint8_t>('-');
}

[[nodiscard]] bool is_allowed_freeform_reply_byte(std::uint8_t byte) noexcept {
    return (byte >= 0x20U && byte <= 0x7EU) ||
           byte == static_cast<std::uint8_t>('\t') ||
           byte == static_cast<std::uint8_t>('\r');
}

[[nodiscard]] bool is_ascii_digit(std::uint8_t byte) noexcept {
    return byte >= static_cast<std::uint8_t>('0') && byte <= static_cast<std::uint8_t>('9');
}

[[nodiscard]] bool is_compact_numeric_tag(std::uint8_t third_byte) noexcept {
    return third_byte == static_cast<std::uint8_t>('f') ||
           third_byte == static_cast<std::uint8_t>('m') ||
           third_byte == static_cast<std::uint8_t>('r');
}

[[nodiscard]] bool is_ascii_reply_delim(std::uint8_t byte) noexcept {
    return byte == static_cast<std::uint8_t>(' ') ||
           byte == static_cast<std::uint8_t>('\t') ||
           byte == static_cast<std::uint8_t>('\r') ||
           byte == static_cast<std::uint8_t>('\n');
}

[[nodiscard]] bool is_valid_reply_fourth_byte(
    std::uint8_t third_byte,
    std::uint8_t fourth_byte) noexcept {
    if (is_ascii_reply_delim(fourth_byte)) {
        return true;
    }
    return is_compact_numeric_tag(third_byte) && is_ascii_digit(fourth_byte);
}

[[nodiscard]] std::optional<WireReply> parse_ascii_line(std::string_view line) {
    line = trim_ws(line);
    if (line.empty()) {
        return std::nullopt;
    }
    for (const char ch : line) {
        if (!is_allowed_freeform_reply_byte(static_cast<std::uint8_t>(ch))) {
            return std::nullopt;
        }
    }

    std::string_view rest = line;
    std::string_view cmd;
    if (!next_token(rest, cmd)) {
        return std::nullopt;
    }

    if (cmd == "ari") {
        WireReply reply;
        reply.kind = ReplyKind::Version;
        std::string_view body = trim_ws(rest);
        constexpr std::string_view kPrefix = "main code version :";
        const std::size_t pos = body.find(kPrefix);
        if (pos != std::string_view::npos) {
            body.remove_prefix(pos + kPrefix.size());
            body = trim_ws(body);
        }
        reply.text.assign(body.data(), body.size());
        return reply;
    }

    if (cmd == "aro") {
        WireReply reply;
        reply.kind = ReplyKind::Ok;
        std::string_view seq_tok;
        if (next_token(rest, seq_tok)) {
            std::uint16_t seq = 0U;
            if (!parse_int(seq_tok, seq)) {
                return std::nullopt;
            }
            std::string_view extra;
            if (next_token(rest, extra)) {
                return std::nullopt;
            }
            reply.has_seq = true;
            reply.seq = seq;
        }
        return reply;
    }

    if (cmd == "are") {
        std::string_view code_tok;
        if (!next_token(rest, code_tok)) {
            return std::nullopt;
        }
        std::int32_t code = 0;
        if (!parse_int(code_tok, code)) {
            return std::nullopt;
        }
        WireReply reply;
        reply.kind = ReplyKind::Error;
        reply.error_code = code;
        std::string_view seq_tok;
        if (next_token(rest, seq_tok)) {
            std::uint16_t seq = 0U;
            if (!parse_int(seq_tok, seq)) {
                return std::nullopt;
            }
            std::string_view extra;
            if (next_token(rest, extra)) {
                return std::nullopt;
            }
            reply.has_seq = true;
            reply.seq = seq;
        }
        return reply;
    }

    if (cmd.size() >= 3U &&
        (cmd.starts_with("arf") || cmd.starts_with("arm") || cmd.starts_with("arr"))) {
        const std::string_view tag = cmd.substr(0U, 3U);
        const std::string_view suffix = cmd.substr(3U);

        std::string_view tok1;
        if (!suffix.empty()) {
            for (const char ch : suffix) {
                if (!is_ascii_digit(static_cast<std::uint8_t>(ch))) {
                    return std::nullopt;
                }
            }
            tok1 = suffix;
        } else if (!next_token(rest, tok1)) {
            return std::nullopt;
        }

        std::string_view tok2;
        std::string_view tok3;
        if (!next_token(rest, tok2) || !next_token(rest, tok3)) {
            return std::nullopt;
        }
        std::string_view extra;
        if (next_token(rest, extra)) {
            return std::nullopt;
        }
        std::uint32_t first = 0U;
        std::uint32_t second = 0U;
        std::uint16_t seq = 0U;
        if (!parse_int(tok1, first) || !parse_int(tok2, second) || !parse_int(tok3, seq)) {
            return std::nullopt;
        }
        WireReply reply;
        if (tag == "arf") {
            reply.kind = ReplyKind::FilterStarted;
        } else if (tag == "arm") {
            reply.kind = ReplyKind::PeriodicStarted;
        } else {
            reply.kind = ReplyKind::ReadValue;
        }
        reply.proto_or_param = first;
        reply.value = second;
        reply.has_seq = true;
        reply.seq = seq;
        return reply;
    }

    if (cmd == "arp") {
        WireReply reply;
        reply.kind = ReplyKind::ParamAck;
        reply.text.assign(line.data(), line.size());
        return reply;
    }

    return std::nullopt;
}

} // namespace

std::vector<std::uint8_t> build_identify() {
    std::vector<std::uint8_t> out;
    append_str(out, "\r\n\r\nati\r\n");
    return out;
}

std::vector<std::uint8_t> build_reset_channels(std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "ata ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_connect_can(std::uint32_t bitrate, std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "ato5 0 ");
    append_u64(out, bitrate);
    append_str(out, " 0 ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_set_loopback(bool enabled, std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "ats5 ");
    append_u64(out, kConfigLoopback);
    append_str(out, enabled ? " 1 " : " 0 ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_disconnect_can(std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atc5 ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_reset_device(std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atz ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_add_pass_filter(
    std::uint32_t mask,
    std::uint32_t pattern,
    std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    out.reserve(32U);
    append_str(out, "atf5 ");
    append_u64(out, kPassFilterType);
    append_str(out, " 0 4 ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    append_be32(out, mask);
    append_be32(out, pattern);
    return out;
}

std::vector<std::uint8_t> build_remove_filter(std::uint32_t filter_id, std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atk5 ");
    append_u64(out, filter_id);
    append_str(out, " ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_clear_filters(std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atk5 -1 ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_tx_can_blocking(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t timeout_ms,
    TxFlags flags,
    std::uint16_t seq) {
    const std::size_t data_size = 4U + data.size();
    const std::uint64_t timeout_us = static_cast<std::uint64_t>(timeout_ms) * 1000ULL;
    std::vector<std::uint8_t> out;
    out.reserve(32U + data_size);
    append_str(out, "att5 ");
    append_u64(out, data_size);
    append_str(out, " ");
    append_u64(out, static_cast<std::uint32_t>(flags));
    append_str(out, " ");
    append_u64(out, timeout_us);
    append_str(out, " ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    append_be32(out, can_id);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<std::uint8_t> build_tx_can_async(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    TxFlags flags) {
    const std::size_t data_size = 4U + data.size();
    std::vector<std::uint8_t> out;
    out.reserve(28U + data_size);
    append_str(out, "att5 ");
    append_u64(out, data_size);
    append_str(out, " ");
    append_u64(out, static_cast<std::uint32_t>(flags));
    append_str(out, " ");
    append_u64(out, kAsyncTxTimeoutUs);
    append_str(out, "\r\n");
    append_be32(out, can_id);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<std::uint8_t> build_start_periodic(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t interval_ms,
    TxFlags flags,
    std::uint16_t seq) {
    const std::size_t data_size = 4U + data.size();
    const std::uint64_t interval_us = static_cast<std::uint64_t>(interval_ms) * 1000ULL;
    std::vector<std::uint8_t> out;
    out.reserve(40U + data_size);
    append_str(out, "atm5 ");
    append_u64(out, interval_us);
    append_str(out, " 0 ");
    append_u64(out, static_cast<std::uint32_t>(flags));
    append_str(out, " ");
    append_u64(out, data_size);
    append_str(out, " ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    append_be32(out, can_id);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<std::uint8_t> build_stop_periodic(std::uint32_t msg_id, std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atn5 ");
    append_u64(out, msg_id);
    append_str(out, " ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_clear_periodic(std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atl5 ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

std::vector<std::uint8_t> build_read_vbatt(std::uint16_t seq) {
    std::vector<std::uint8_t> out;
    append_str(out, "atr ");
    append_u64(out, kVbattParamId);
    append_str(out, " ");
    append_u64(out, seq);
    append_str(out, "\r\n");
    return out;
}

void StreamDemuxer::feed(
    std::span<const std::uint8_t> bytes,
    std::vector<RxFrame>& out_frames,
    std::vector<WireReply>& out_replies) {
    if (!bytes.empty()) {
        buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
    }

    while (read_offset_ < buffer_.size()) {
        // Skip empty CR/LF separators at record boundaries.
        while (read_offset_ < buffer_.size() &&
               (buffer_[read_offset_] == static_cast<std::uint8_t>('\r') ||
                buffer_[read_offset_] == static_cast<std::uint8_t>('\n'))) {
            ++read_offset_;
        }

        const std::size_t avail = buffer_.size() - read_offset_;
        if (avail == 0U) {
            break;
        }

        const std::uint8_t* const data = buffer_.data() + read_offset_;

        // Every valid OpenPort 2.0 record starts with "ar" ("ar5" or "ar{i,o,e,f,m,r,p}").
        if (data[0] != static_cast<std::uint8_t>('a')) {
            const auto* next_a =
                std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
            read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
            continue;
        }

        if (avail < 3U) {
            if (avail == 2U && data[1] != static_cast<std::uint8_t>('r')) {
                ++read_offset_;
                continue;
            }
            break;
        }

        if (data[1] != static_cast<std::uint8_t>('r')) {
            const auto* next_a =
                std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
            read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
            continue;
        }

        if (data[2] == static_cast<std::uint8_t>('5')) {
            if (avail < kAr5HeaderBytes) {
                break;
            }
            const std::size_t body_len = static_cast<std::size_t>(data[3]);
            const std::size_t total_len = kAr5HeaderBytes + body_len;
            if (avail < total_len) {
                break;
            }

            const std::uint8_t* const body = data + kAr5HeaderBytes;
            if (body_len >= kAr5MinCanBodyBytes && body_len <= kAr5MaxCanBodyBytes) {
                const std::uint8_t flags = body[0];
                if ((flags & kAr5FlagSuppress) == 0U) {
                    const bool is_extended = (flags & kAr5FlagExtendedId) != 0U;
                    const std::uint32_t can_id = read_be32(body + 5U);
                    const std::uint32_t max_id = is_extended ? kMaxCan29Id : kMaxCan11Id;
                    if (can_id > max_id) {
                        const auto* next_a =
                            std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
                        read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
                        continue;
                    }
                    RxFrame frame;
                    frame.timestamp_us = read_be32(body + 1U);
                    frame.can_id = can_id;
                    frame.dlc = static_cast<std::uint8_t>(body_len - kAr5MinCanBodyBytes);
                    for (std::size_t i = 0U; i < frame.dlc; ++i) {
                        frame.data[i] = body[kAr5MinCanBodyBytes + i];
                    }
                    frame.is_extended = is_extended;
                    frame.is_tx_echo = (flags & kAr5FlagTxEcho) != 0U;
                    out_frames.push_back(frame);
                }
            }

            read_offset_ += total_len;
            continue;
        }

        if (!is_ascii_reply_tag(data[2])) {
            const auto* next_a =
                std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
            read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
            continue;
        }

        if (avail < 4U) {
            break;
        }

        if (!is_valid_reply_fourth_byte(data[2], data[3])) {
            const auto* next_a =
                std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
            read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
            continue;
        }

        // ASCII reply line delimited by '\n'. Validate bytes eagerly so an interrupted ASCII
        // reply followed by binary ar5 data or another reply resynchronizes immediately.
        const bool freeform = is_freeform_ascii_tag(data[2]);
        const std::size_t search_len = std::min(avail, kMaxAsciiLineBytes + 1U);
        const std::uint8_t* nl = nullptr;
        bool illegal_byte = false;
        for (std::size_t i = 3U; i < search_len; ++i) {
            const std::uint8_t b = data[i];
            if (b == static_cast<std::uint8_t>('\n')) {
                nl = data + i;
                break;
            }
            const bool byte_ok =
                freeform ? is_allowed_freeform_reply_byte(b) : is_allowed_numeric_reply_byte(b);
            if (!byte_ok) {
                illegal_byte = true;
                break;
            }
        }

        if (illegal_byte) {
            const auto* next_a =
                std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
            read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
            continue;
        }

        if (nl == nullptr) {
            if (avail > kMaxAsciiLineBytes) {
                const auto* next_a =
                    std::find(data + 1U, data + avail, static_cast<std::uint8_t>('a'));
                read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
                continue;
            }
            break;
        }

        const std::size_t line_len = static_cast<std::size_t>(nl - data);
        std::string line_copy;
        line_copy.reserve(line_len);
        for (std::size_t i = 0U; i < line_len; ++i) {
            line_copy.push_back(static_cast<char>(data[i]));
        }

        if (std::optional<WireReply> parsed = parse_ascii_line(line_copy); parsed.has_value()) {
            read_offset_ += line_len + 1U;
            out_replies.push_back(std::move(*parsed));
        } else {
            const auto* next_a = std::find(data + 1U, nl, static_cast<std::uint8_t>('a'));
            if (next_a != nl) {
                read_offset_ = static_cast<std::size_t>(next_a - buffer_.data());
            } else {
                read_offset_ += line_len + 1U;
            }
        }
    }

    compact_if_needed();
}

void StreamDemuxer::reset() noexcept {
    buffer_.clear();
    read_offset_ = 0U;
}

void StreamDemuxer::compact_if_needed() {
    if (read_offset_ == 0U) {
        return;
    }
    if (read_offset_ >= buffer_.size()) {
        buffer_.clear();
        read_offset_ = 0U;
        return;
    }
    if (read_offset_ >= 1024U && read_offset_ * 2U >= buffer_.size()) {
        buffer_.erase(
            buffer_.begin(),
            buffer_.begin() + static_cast<std::ptrdiff_t>(read_offset_));
        read_offset_ = 0U;
    }
}

} // namespace openport2::wire
