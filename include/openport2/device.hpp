#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace openport2 {

enum class Err {
    Ok = 0,
    NotFound,
    DriverBlocked,
    PermissionDenied,
    Busy,
    Timeout,
    Disconnected,
    ProtocolError,
    InvalidArgument,
    IoError,
    Cancelled,
};

struct [[nodiscard]] Status {
    Err err = Err::Ok;
    std::string detail;
    std::string guidance;
    std::int32_t device_code = 0;

    [[nodiscard]] bool ok() const noexcept { return err == Err::Ok; }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] static Status success() { return Status{}; }

    [[nodiscard]] static Status failure(
        Err code,
        std::string detail_msg,
        std::string guidance_msg = {},
        std::int32_t raw_device_code = 0) {
        return Status{code, std::move(detail_msg), std::move(guidance_msg), raw_device_code};
    }
};

enum class EndpointHealth {
    Ready,
    DriverBlocked,
    PermissionDenied,
    Busy,
};

struct Endpoint {
    std::string id;
    std::string label;
    EndpointHealth health = EndpointHealth::Ready;
    std::string guidance;
};

enum class ProbeSummary {
    Ready,
    NotFound,
    DriverBlocked,
    PermissionDenied,
    Busy,
};

struct ProbeResult {
    ProbeSummary summary = ProbeSummary::NotFound;
    std::string guidance;
    std::vector<Endpoint> endpoints;
};

enum class TxFlags : std::uint32_t {
    None = 0x00U,
    PadTo8 = 0x40U,
    Can29Bit = 0x100U,
};

[[nodiscard]] constexpr TxFlags operator|(TxFlags lhs, TxFlags rhs) noexcept {
    return static_cast<TxFlags>(static_cast<std::uint32_t>(lhs) | static_cast<std::uint32_t>(rhs));
}

[[nodiscard]] constexpr TxFlags operator&(TxFlags lhs, TxFlags rhs) noexcept {
    return static_cast<TxFlags>(static_cast<std::uint32_t>(lhs) & static_cast<std::uint32_t>(rhs));
}

[[nodiscard]] constexpr bool has_flag(TxFlags value, TxFlags flag) noexcept {
    return (static_cast<std::uint32_t>(value) & static_cast<std::uint32_t>(flag)) != 0U;
}

struct RxFrame {
    std::uint32_t can_id = 0U;
    std::uint32_t timestamp_us = 0U;
    std::array<std::uint8_t, 8> data{};
    std::uint8_t dlc = 0U;
    bool is_extended = false;
    bool is_tx_echo = false;

    [[nodiscard]] std::span<const std::uint8_t> payload() const noexcept {
        return {data.data(), std::min<std::size_t>(dlc, data.size())};
    }

    [[nodiscard]] friend bool operator==(const RxFrame&, const RxFrame&) = default;
};

[[nodiscard]] ProbeResult probe();

class Device;

namespace detail {
class BytePipe;

[[nodiscard]] Status open_with_pipe(
    std::unique_ptr<BytePipe> pipe,
    std::string label,
    std::uint32_t can_bitrate,
    std::unique_ptr<Device>& out_device,
    const std::atomic<bool>* cancel = nullptr);
} // namespace detail

// Handle to an open OpenPort 2.0 CAN session.
// Err::Disconnected is always terminal for a Device handle: whether caused by USB unplug,
// transport failure, explicit close(), or firmware status 8 (ERR_DEVICE_NOT_CONNECTED),
// the underlying transport is permanently retired and the caller must open a new Device.
class Device {
public:
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    [[nodiscard]] static Status open(
        std::unique_ptr<Device>& out,
        std::uint32_t can_bitrate = 500'000U,
        std::string_view endpoint_id = {},
        const std::atomic<bool>* cancel = nullptr);

    [[nodiscard]] Status add_pass_filter(
        std::uint32_t mask,
        std::uint32_t pattern,
        std::uint32_t& out_filter_id);

    [[nodiscard]] Status remove_filter(std::uint32_t filter_id);
    [[nodiscard]] Status clear_filters();
    void clear_rx() noexcept;

    [[nodiscard]] Status write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms,
        TxFlags flags = TxFlags::None);

    // Drains 1..out.size() queued frames; blocks up to timeout_ms until at least one frame arrives.
    // Returns Status::success() with out_count == 0 if timeout_ms expires while connected.
    // Returns Err::Disconnected if the device has been unplugged or closed.
    [[nodiscard]] Status read_can(
        std::span<RxFrame> out,
        std::size_t& out_count,
        std::uint32_t timeout_ms);

    [[nodiscard]] Status read_vbatt_mv(std::uint32_t& out_mv);

    // Registers a periodic CAN transmission on the cable and writes its message ID to out_msg_id.
    // Note: If this call returns Err::Timeout, the commit state on the cable is unknown (the
    // command may have succeeded before the reply was lost). Callers that must avoid duplicate
    // periodic transmissions should call clear_periodic() before retrying.
    [[nodiscard]] Status start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms,
        TxFlags flags,
        std::uint32_t& out_msg_id);

    void stop_periodic(std::uint32_t msg_id) noexcept;
    [[nodiscard]] Status clear_periodic();

    [[nodiscard]] std::string_view label() const noexcept;
    [[nodiscard]] std::string_view firmware_version() const noexcept;
    void close() noexcept;

private:
    struct Impl;
    explicit Device(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend Status detail::open_with_pipe(
        std::unique_ptr<detail::BytePipe> pipe,
        std::string label,
        std::uint32_t can_bitrate,
        std::unique_ptr<Device>& out_device,
        const std::atomic<bool>* cancel);
};

} // namespace openport2
