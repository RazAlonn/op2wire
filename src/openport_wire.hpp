#pragma once

#include "openport2/device.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace openport2::wire {

inline constexpr std::uint32_t kProtoCan = 5U;
inline constexpr std::uint32_t kPassFilterType = 1U;
inline constexpr std::uint32_t kConfigLoopback = 3U;
inline constexpr std::uint32_t kVbattParamId = 16U;
inline constexpr std::uint32_t kAsyncTxTimeoutUs = 50'000U;
inline constexpr std::uint32_t kTxReplyMarginMs = 200U;
inline constexpr std::uint32_t kMaxCan11Id = 0x7FFU;
inline constexpr std::uint32_t kMaxCan29Id = 0x1FFFFFFFU;

[[nodiscard]] constexpr std::uint32_t compute_tx_reply_wait_ms(std::uint32_t timeout_ms) noexcept {
    const std::uint64_t wait_ms =
        static_cast<std::uint64_t>(timeout_ms) + static_cast<std::uint64_t>(kTxReplyMarginMs);
    return wait_ms > std::numeric_limits<std::uint32_t>::max()
               ? std::numeric_limits<std::uint32_t>::max()
               : static_cast<std::uint32_t>(wait_ms);
}

// OpenPort 2.0 ar5 binary RX record flag bits.
inline constexpr std::uint8_t kAr5FlagExtendedId = 0x02U;
inline constexpr std::uint8_t kAr5FlagSuppress = 0x08U;
inline constexpr std::uint8_t kAr5FlagTxEcho = 0x20U;

class SequenceCounter {
public:
    SequenceCounter() = default;
    explicit SequenceCounter(std::uint16_t seed) noexcept : current_(seed) {}

    [[nodiscard]] std::uint16_t next() noexcept {
        if (current_ == 0xFFFFU) {
            current_ = 1U;
        } else {
            ++current_;
        }
        return current_;
    }

    void reset(std::uint16_t seed = 0U) noexcept { current_ = seed; }

private:
    std::uint16_t current_ = 0U;
};

enum class ReplyKind {
    Version,
    Ok,
    Error,
    FilterStarted,
    PeriodicStarted,
    ReadValue,
    ParamAck,
};

struct WireReply {
    ReplyKind kind = ReplyKind::Ok;
    bool has_seq = false;
    std::uint16_t seq = 0U;
    std::int32_t error_code = 0;
    std::uint32_t proto_or_param = 0U;
    std::uint32_t value = 0U;
    std::string text;

    [[nodiscard]] friend bool operator==(const WireReply&, const WireReply&) = default;
};

[[nodiscard]] std::vector<std::uint8_t> build_identify();
[[nodiscard]] std::vector<std::uint8_t> build_reset_channels(std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_connect_can(std::uint32_t bitrate, std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_set_loopback(bool enabled, std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_disconnect_can(std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_reset_device(std::uint16_t seq);

[[nodiscard]] std::vector<std::uint8_t> build_add_pass_filter(
    std::uint32_t mask,
    std::uint32_t pattern,
    std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_remove_filter(std::uint32_t filter_id, std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_clear_filters(std::uint16_t seq);

[[nodiscard]] std::vector<std::uint8_t> build_tx_can_blocking(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t timeout_ms,
    TxFlags flags,
    std::uint16_t seq);

[[nodiscard]] std::vector<std::uint8_t> build_tx_can_async(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    TxFlags flags);

[[nodiscard]] std::vector<std::uint8_t> build_start_periodic(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t interval_ms,
    TxFlags flags,
    std::uint16_t seq);

[[nodiscard]] std::vector<std::uint8_t> build_stop_periodic(std::uint32_t msg_id, std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_clear_periodic(std::uint16_t seq);
[[nodiscard]] std::vector<std::uint8_t> build_read_vbatt(std::uint16_t seq);

class StreamDemuxer {
public:
    StreamDemuxer() = default;

    void feed(
        std::span<const std::uint8_t> bytes,
        std::vector<RxFrame>& out_frames,
        std::vector<WireReply>& out_replies);

    void reset() noexcept;

    [[nodiscard]] std::size_t pending_bytes() const noexcept {
        return buffer_.size() - read_offset_;
    }

private:
    void compact_if_needed();

    std::vector<std::uint8_t> buffer_;
    std::size_t read_offset_ = 0U;
};

} // namespace openport2::wire
