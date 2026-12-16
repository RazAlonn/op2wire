#include "openport2/device.hpp"

#include "byte_pipe.hpp"
#include "openport_wire.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace openport2 {

namespace {

constexpr std::uint32_t kReaderPollMs = 50U;
constexpr std::uint32_t kCancelWaitSliceMs = 25U;
constexpr std::uint32_t kIdentifyFirstTimeoutMs = 500U;
constexpr std::uint32_t kDefaultCmdTimeoutMs = 1000U;
constexpr std::uint32_t kCloseCmdTimeoutMs = 150U;
constexpr std::size_t kMaxRxQueueFrames = 4096U;
constexpr std::uint32_t kSeqSeedStride = 257U;
constexpr std::uint32_t kValidTxFlagsMask =
    static_cast<std::uint32_t>(TxFlags::PadTo8 | TxFlags::Can29Bit);

[[nodiscard]] std::uint16_t next_initial_seq_seed() noexcept {
    static std::atomic<std::uint32_t> g_seed_counter{0U};
    const std::uint32_t raw = g_seed_counter.fetch_add(kSeqSeedStride, std::memory_order_relaxed);
    return static_cast<std::uint16_t>((raw % 65535U) + 1U);
}

[[nodiscard]] std::chrono::steady_clock::time_point compute_deadline(
    std::uint32_t timeout_ms) noexcept {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto wait =
        std::chrono::milliseconds(static_cast<std::chrono::milliseconds::rep>(timeout_ms));
    const auto max_tp = Clock::time_point::max();
    if (now >= Clock::time_point{} &&
        std::chrono::duration_cast<std::chrono::milliseconds>(max_tp - now) <= wait) {
        return max_tp;
    }
    return now + wait;
}

[[nodiscard]] Status validate_can_tx_args(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    TxFlags flags) {
    if (data.size() > 8U) {
        return Status::failure(Err::InvalidArgument, "CAN payload cannot exceed 8 bytes");
    }
    if ((static_cast<std::uint32_t>(flags) & ~kValidTxFlagsMask) != 0U) {
        return Status::failure(Err::InvalidArgument, "Invalid CAN TX flags");
    }
    if (!has_flag(flags, TxFlags::Can29Bit) && can_id > wire::kMaxCan11Id) {
        return Status::failure(
            Err::InvalidArgument,
            "11-bit CAN ID exceeds 0x7FF (set TxFlags::Can29Bit for 29-bit IDs)");
    }
    if (can_id > wire::kMaxCan29Id) {
        return Status::failure(Err::InvalidArgument, "CAN ID exceeds 29-bit range");
    }
    return Status::success();
}

constexpr std::int32_t kJ2534ErrDeviceNotConnected = 0x08;
constexpr std::int32_t kJ2534ErrTimeout = 0x09;
constexpr std::int32_t kJ2534ErrDeviceInUse = 0x0E;

[[nodiscard]] Status map_device_error(std::int32_t code) {
    switch (code) {
    case kJ2534ErrDeviceNotConnected:
        return Status::failure(
            Err::Disconnected,
            "OpenPort 2.0 reported device not connected (code 8)",
            {},
            code);
    case kJ2534ErrTimeout:
        return Status::failure(
            Err::Timeout,
            "OpenPort 2.0 reported timeout (code 9)",
            {},
            code);
    case kJ2534ErrDeviceInUse:
        return Status::failure(
            Err::Busy,
            "OpenPort 2.0 reported device in use (code 14)",
            {},
            code);
    default:
        return Status::failure(
            Err::ProtocolError,
            "OpenPort 2.0 returned error code " + std::to_string(code),
            {},
            code);
    }
}

[[nodiscard]] bool is_cancelled(const std::atomic<bool>* cancel) noexcept {
    return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

[[nodiscard]] Status cancelled_status() {
    return Status::failure(Err::Cancelled, "OpenPort 2.0 open cancelled");
}

[[nodiscard]] int endpoint_health_priority(EndpointHealth health) noexcept {
    switch (health) {
    case EndpointHealth::DriverBlocked:
        return 3;
    case EndpointHealth::PermissionDenied:
        return 2;
    case EndpointHealth::Busy:
        return 1;
    case EndpointHealth::Ready:
        return 0;
    }
    return 0;
}

[[nodiscard]] std::optional<Status> best_non_ready_endpoint_status(const ProbeResult& probed) {
    const Endpoint* best = nullptr;
    for (const Endpoint& ep : probed.endpoints) {
        if (ep.health == EndpointHealth::Ready) {
            continue;
        }
        if (best == nullptr ||
            endpoint_health_priority(ep.health) > endpoint_health_priority(best->health)) {
            best = &ep;
        }
    }
    if (best == nullptr) {
        return std::nullopt;
    }
    switch (best->health) {
    case EndpointHealth::DriverBlocked:
        return Status::failure(
            Err::DriverBlocked,
            "OpenPort 2.0 driver is blocked by Windows",
            best->guidance);
    case EndpointHealth::PermissionDenied:
        return Status::failure(
            Err::PermissionDenied,
            "Permission denied opening OpenPort 2.0",
            best->guidance);
    case EndpointHealth::Busy:
        return Status::failure(
            Err::Busy,
            "OpenPort 2.0 is in use by another application",
            best->guidance);
    case EndpointHealth::Ready:
        break;
    }
    return std::nullopt;
}

} // namespace

struct Device::Impl {
    struct PendingCommand {
        bool active = false;
        bool expect_version = false;
        std::uint16_t expected_seq = 0U;
        std::optional<wire::WireReply> reply;
    };

    Impl(std::unique_ptr<detail::BytePipe> pipe_in, std::string label_in)
        : pipe_(std::move(pipe_in)), label_(std::move(label_in)), seq_(next_initial_seq_seed()) {}

    ~Impl() { shutdown(is_can_connected()); }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    [[nodiscard]] bool is_can_connected() noexcept {
        std::lock_guard<std::mutex> lock(state_mutex_);
        return can_connected_;
    }

    void start_reader() {
        reader_thread_ = std::thread([this] { reader_loop(); });
    }

    void retire_transport(Err err, std::string_view detail) {
        stop_requested_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            mark_disconnected_locked(err, detail);
        }
        rx_cv_.notify_all();
        reply_cv_.notify_all();
        if (pipe_ != nullptr) {
            pipe_->close();
        }
    }

    [[nodiscard]] Status handle_device_error(std::int32_t code) {
        const Status st = map_device_error(code);
        if (st.err == Err::Disconnected) {
            retire_transport(Err::Disconnected, st.detail);
        }
        return st;
    }

    void mark_disconnected_locked(Err err, std::string_view reason) {
        if (!disconnected_) {
            disconnected_ = true;
            terminal_err_ = (err == Err::IoError) ? Err::IoError : Err::Disconnected;
            if (disconnect_detail_.empty()) {
                if (!reason.empty()) {
                    disconnect_detail_.assign(reason.data(), reason.size());
                } else {
                    disconnect_detail_ = (terminal_err_ == Err::IoError)
                                             ? "OpenPort 2.0 I/O error"
                                             : "OpenPort 2.0 disconnected";
                }
            }
        }
    }

    void mark_disconnected_noexcept_locked(Err err, const char* reason) noexcept {
        if (!disconnected_) {
            disconnected_ = true;
            terminal_err_ = (err == Err::IoError) ? Err::IoError : Err::Disconnected;
            if (disconnect_detail_.empty()) {
                try {
                    if (reason != nullptr && reason[0] != '\0') {
                        disconnect_detail_.assign(reason);
                    }
                } catch (...) {
                    // Best-effort detail string; terminal_err_ and disconnected_ are already set.
                }
            }
        }
    }

    [[nodiscard]] Status disconnected_status_locked() const {
        const Err code = (closed_ || closing_) ? Err::Disconnected : terminal_err_;
        const std::string msg =
            disconnect_detail_.empty()
                ? (code == Err::IoError ? "OpenPort 2.0 I/O error" : "OpenPort 2.0 disconnected")
                : disconnect_detail_;
        return Status::failure(code, msg);
    }

    void reader_loop() noexcept {
        try {
            std::array<std::uint8_t, 512> chunk{};
            wire::StreamDemuxer demuxer;
            std::vector<RxFrame> frames;
            std::vector<wire::WireReply> replies;
            frames.reserve(32U);
            replies.reserve(8U);

            while (!stop_requested_.load(std::memory_order_acquire)) {
                const detail::PipeReadResult res = pipe_->read_some(chunk, kReaderPollMs);
                switch (res.status) {
                case detail::PipeReadStatus::Timeout:
                    continue;

                case detail::PipeReadStatus::Ok: {
                    if (res.bytes_read == 0U) {
                        continue;
                    }
                    frames.clear();
                    replies.clear();
                    demuxer.feed(
                        std::span<const std::uint8_t>(chunk.data(), res.bytes_read),
                        frames,
                        replies);

                    if (frames.empty() && replies.empty()) {
                        continue;
                    }

                    bool wake_rx = false;
                    bool wake_reply = false;
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        if (closed_ || disconnected_) {
                            return;
                        }
                        if (rx_enabled_ && !closing_) {
                            for (const RxFrame& frame : frames) {
                                if (rx_queue_.size() >= kMaxRxQueueFrames) {
                                    rx_queue_.pop_front();
                                }
                                rx_queue_.push_back(frame);
                                wake_rx = true;
                            }
                        }

                        for (const wire::WireReply& reply : replies) {
                            if (!pending_.active || pending_.reply.has_value()) {
                                continue;
                            }
                            bool matches = false;
                            if (pending_.expect_version) {
                                matches = (reply.kind == wire::ReplyKind::Version ||
                                           (reply.kind == wire::ReplyKind::Error && !reply.has_seq));
                            } else if (reply.has_seq && reply.seq == pending_.expected_seq) {
                                matches = true;
                            }

                            if (matches) {
                                pending_.reply = reply;
                                wake_reply = true;
                            }
                        }
                    }

                    if (wake_rx) {
                        rx_cv_.notify_all();
                    }
                    if (wake_reply) {
                        reply_cv_.notify_all();
                    }
                    break;
                }

                case detail::PipeReadStatus::Disconnected: {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        mark_disconnected_locked(Err::Disconnected, res.detail);
                    }
                    rx_cv_.notify_all();
                    reply_cv_.notify_all();
                    return;
                }

                case detail::PipeReadStatus::IoError: {
                    {
                        std::lock_guard<std::mutex> lock(state_mutex_);
                        mark_disconnected_locked(Err::IoError, res.detail);
                    }
                    rx_cv_.notify_all();
                    reply_cv_.notify_all();
                    return;
                }
                }
            }
        } catch (const std::exception& ex) {
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                mark_disconnected_noexcept_locked(Err::IoError, ex.what());
            }
            rx_cv_.notify_all();
            reply_cv_.notify_all();
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                mark_disconnected_noexcept_locked(
                    Err::IoError,
                    "Unexpected exception in OpenPort 2.0 reader thread");
            }
            rx_cv_.notify_all();
            reply_cv_.notify_all();
        }
    }

    // Caller must already hold cmd_mutex_.
    [[nodiscard]] Status transact_with_cmd_lock(
        std::span<const std::uint8_t> cmd_bytes,
        bool expect_version,
        std::uint16_t expected_seq,
        std::uint32_t timeout_ms,
        wire::WireReply& out_reply,
        const std::atomic<bool>* cancel = nullptr,
        bool allow_during_close = false) {
        if (is_cancelled(cancel)) {
            return cancelled_status();
        }
        auto is_stopped = [this, allow_during_close]() noexcept {
            return closed_ || disconnected_ || (!allow_during_close && closing_);
        };
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (is_stopped()) {
                return disconnected_status_locked();
            }
            pending_.active = true;
            pending_.expect_version = expect_version;
            pending_.expected_seq = expected_seq;
            pending_.reply.reset();
        }

        Status wr = Status::success();
        try {
            wr = pipe_->write_all(cmd_bytes);
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                pending_.active = false;
                pending_.reply.reset();
            }
            throw;
        }
        if (!wr.ok()) {
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                pending_.active = false;
                pending_.reply.reset();
            }
            retire_transport(
                wr.err == Err::Disconnected ? Err::Disconnected : Err::IoError,
                wr.detail);
            return wr;
        }

        const auto deadline = compute_deadline(timeout_ms);
        std::optional<wire::WireReply> received;
        Status fail_status = Status::success();
        bool timed_out = false;

        {
            std::unique_lock<std::mutex> lock(state_mutex_);
            if (cancel == nullptr) {
                reply_cv_.wait_until(lock, deadline, [this, &is_stopped] {
                    return pending_.reply.has_value() || is_stopped();
                });
            } else {
                const auto slice = std::chrono::milliseconds(kCancelWaitSliceMs);
                while (!pending_.reply.has_value() && !is_stopped() && !is_cancelled(cancel)) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        break;
                    }
                    const auto remaining = deadline - now;
                    const auto wake_at = (remaining > slice) ? (now + slice) : deadline;
                    reply_cv_.wait_until(lock, wake_at, [this, &is_stopped] {
                        return pending_.reply.has_value() || is_stopped();
                    });
                }
            }

            if (pending_.reply.has_value()) {
                received = std::move(pending_.reply);
            } else if (is_stopped()) {
                fail_status = disconnected_status_locked();
            } else if (is_cancelled(cancel)) {
                fail_status = cancelled_status();
            } else {
                timed_out = true;
            }
            pending_.active = false;
            pending_.reply.reset();
        }

        if (received.has_value()) {
            out_reply = std::move(*received);
            return Status::success();
        }
        if (timed_out) {
            return Status::failure(Err::Timeout, "Timed out waiting for OpenPort 2.0 reply");
        }
        return fail_status;
    }

    template <typename Builder>
    [[nodiscard]] Status send_sequenced(
        Builder&& build_cmd,
        std::uint32_t timeout_ms,
        wire::WireReply& out_reply,
        const std::atomic<bool>* cancel = nullptr) {
        if (is_cancelled(cancel)) {
            return cancelled_status();
        }
        std::lock_guard<std::timed_mutex> cmd_lock(cmd_mutex_);
        const std::uint16_t seq = seq_.next();
        const std::vector<std::uint8_t> bytes = build_cmd(seq);
        return transact_with_cmd_lock(bytes, false, seq, timeout_ms, out_reply, cancel);
    }

    [[nodiscard]] Status expect_ok_reply(const wire::WireReply& reply) {
        if (reply.kind == wire::ReplyKind::Ok) {
            return Status::success();
        }
        if (reply.kind == wire::ReplyKind::Error) {
            return handle_device_error(reply.error_code);
        }
        return Status::failure(Err::ProtocolError, "Unexpected OpenPort 2.0 reply");
    }

    [[nodiscard]] Status initialize(
        std::uint32_t can_bitrate,
        const std::atomic<bool>* cancel = nullptr) {
        if (is_cancelled(cancel)) {
            return cancelled_status();
        }
        start_reader();

        // 1. Identify firmware version: \r\n\r\nati\r\n -> ari main code version : <ver>
        // Retry once on transient timeout/protocol/unsequenced error to tolerate stale
        // cable buffer state or wake-up lag on older OpenPort 2.0 firmware.
        {
            constexpr std::array<std::uint32_t, 2> kAttemptTimeouts = {
                kIdentifyFirstTimeoutMs,
                kDefaultCmdTimeoutMs};
            std::lock_guard<std::timed_mutex> cmd_lock(cmd_mutex_);
            const std::vector<std::uint8_t> cmd = wire::build_identify();
            Status last_err = Status::success();
            bool identified = false;
            for (std::size_t attempt = 0U; attempt < kAttemptTimeouts.size(); ++attempt) {
                if (is_cancelled(cancel)) {
                    return cancelled_status();
                }
                const bool has_retry = (attempt + 1U) < kAttemptTimeouts.size();
                wire::WireReply reply;
                const Status st = transact_with_cmd_lock(
                    cmd, true, 0U, kAttemptTimeouts[attempt], reply, cancel);
                if (!st.ok()) {
                    last_err = st;
                    if (st.err == Err::Timeout && has_retry && !is_cancelled(cancel)) {
                        continue;
                    }
                    return st;
                }
                if (reply.kind == wire::ReplyKind::Error) {
                    last_err = handle_device_error(reply.error_code);
                    if (last_err.err != Err::Disconnected && last_err.err != Err::Busy &&
                        has_retry && !is_cancelled(cancel)) {
                        continue;
                    }
                    return last_err;
                }
                if (reply.kind != wire::ReplyKind::Version || reply.text.empty()) {
                    last_err = Status::failure(
                        Err::ProtocolError,
                        reply.kind == wire::ReplyKind::Version
                            ? "Empty firmware version in OpenPort 2.0 ati reply"
                            : "Unexpected reply to OpenPort 2.0 ati");
                    if (has_retry && !is_cancelled(cancel)) {
                        continue;
                    }
                    return last_err;
                }
                firmware_version_ = std::move(reply.text);
                identified = true;
                break;
            }
            if (!identified) {
                return last_err;
            }
        }

        // 2. Reset any lingering channels: ata <seq>
        {
            wire::WireReply reply;
            const Status st = send_sequenced(
                [](std::uint16_t seq) { return wire::build_reset_channels(seq); },
                kDefaultCmdTimeoutMs,
                reply,
                cancel);
            if (!st.ok()) {
                return st;
            }
            const Status ok = expect_ok_reply(reply);
            if (!ok.ok()) {
                return ok;
            }
        }

        // 3. Connect raw CAN: ato5 0 <bitrate> 0 <seq>
        {
            wire::WireReply reply;
            const Status st = send_sequenced(
                [can_bitrate](std::uint16_t seq) {
                    return wire::build_connect_can(can_bitrate, seq);
                },
                kDefaultCmdTimeoutMs,
                reply,
                cancel);
            if (!st.ok()) {
                return st;
            }
            const Status ok = expect_ok_reply(reply);
            if (!ok.ok()) {
                return ok;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                can_connected_ = true;
            }
        }

        // 4. Disable TX loopback: ats5 3 0 <seq>
        {
            wire::WireReply reply;
            const Status st = send_sequenced(
                [](std::uint16_t seq) { return wire::build_set_loopback(false, seq); },
                kDefaultCmdTimeoutMs,
                reply,
                cancel);
            if (!st.ok()) {
                return st;
            }
            const Status ok = expect_ok_reply(reply);
            if (!ok.ok()) {
                return ok;
            }
        }

        if (is_cancelled(cancel)) {
            return cancelled_status();
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            if (closed_ || closing_ || disconnected_) {
                return disconnected_status_locked();
            }
            rx_enabled_ = true;
        }

        return Status::success();
    }

    void shutdown(bool send_close_cmds) noexcept {
        std::lock_guard<std::mutex> close_lock(close_mutex_);
        if (shutdown_complete_) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            closing_ = true;
        }
        rx_cv_.notify_all();
        reply_cv_.notify_all();

        {
            std::unique_lock<std::timed_mutex> cmd_lock(cmd_mutex_, std::defer_lock);
            if (send_close_cmds) {
                try {
                    if (cmd_lock.try_lock_for(std::chrono::milliseconds(kCloseCmdTimeoutMs))) {
                        bool can_send_close = false;
                        {
                            std::lock_guard<std::mutex> lock(state_mutex_);
                            can_send_close =
                                (!closed_ && !disconnected_ && reader_thread_.joinable());
                        }
                        if (can_send_close) {
                            wire::WireReply ignored;
                            const std::uint16_t s1 = seq_.next();
                            const std::vector<std::uint8_t> atc = wire::build_disconnect_can(s1);
                            const Status st1 = transact_with_cmd_lock(
                                atc, false, s1, kCloseCmdTimeoutMs, ignored, nullptr, true);
                            (void)st1;

                            const std::uint16_t s2 = seq_.next();
                            const std::vector<std::uint8_t> atz = wire::build_reset_device(s2);
                            const Status st2 = transact_with_cmd_lock(
                                atz, false, s2, kCloseCmdTimeoutMs, ignored, nullptr, true);
                            (void)st2;
                        }
                    }
                } catch (...) {
                    // Best-effort close commands must never abort or skip teardown.
                }
            }

            stop_requested_.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                closed_ = true;
                rx_queue_.clear();
            }
        }

        rx_cv_.notify_all();
        reply_cv_.notify_all();

        if (pipe_ != nullptr) {
            pipe_->close();
        }
        if (reader_thread_.joinable()) {
            reader_thread_.join();
        }

        shutdown_complete_ = true;
    }

    std::unique_ptr<detail::BytePipe> pipe_;
    std::string label_;
    std::string firmware_version_;

    std::mutex close_mutex_;
    bool shutdown_complete_ = false;

    std::timed_mutex cmd_mutex_;
    wire::SequenceCounter seq_;

    std::mutex state_mutex_;
    std::condition_variable rx_cv_;
    std::condition_variable reply_cv_;
    std::deque<RxFrame> rx_queue_;
    PendingCommand pending_;
    bool can_connected_ = false;
    bool rx_enabled_ = false;
    bool disconnected_ = false;
    bool closing_ = false;
    bool closed_ = false;
    Err terminal_err_ = Err::Disconnected;
    std::string disconnect_detail_;

    std::atomic<bool> stop_requested_{false};
    std::thread reader_thread_;
};

ProbeResult probe() {
    return detail::platform_probe();
}

namespace detail {

Status open_with_pipe(
    std::unique_ptr<BytePipe> pipe,
    std::string label,
    std::uint32_t can_bitrate,
    std::unique_ptr<Device>& out_device,
    const std::atomic<bool>* cancel) {
    out_device.reset();

    if (pipe == nullptr) {
        return Status::failure(Err::InvalidArgument, "OpenPort 2.0 pipe must not be null");
    }
    if (can_bitrate == 0U) {
        return Status::failure(Err::InvalidArgument, "CAN bitrate must be greater than zero");
    }
    if (is_cancelled(cancel)) {
        pipe->close();
        return cancelled_status();
    }

    auto impl = std::make_unique<Device::Impl>(std::move(pipe), std::move(label));
    const Status st = impl->initialize(can_bitrate, cancel);
    if (!st.ok()) {
        impl->shutdown(impl->is_can_connected());
        return st;
    }

    out_device = std::unique_ptr<Device>(new Device(std::move(impl)));
    return Status::success();
}

Status open_with_hooks(
    std::uint32_t can_bitrate,
    std::string_view endpoint_id,
    const PlatformOpenHooks& hooks,
    std::unique_ptr<Device>& out_device,
    const std::atomic<bool>* cancel) {
    out_device.reset();
    if (can_bitrate == 0U) {
        return Status::failure(Err::InvalidArgument, "CAN bitrate must be greater than zero");
    }
    if (!hooks.open_pipe) {
        return Status::failure(Err::IoError, "OpenPort 2.0 platform opener is not configured");
    }
    if (is_cancelled(cancel)) {
        return cancelled_status();
    }

    if (!endpoint_id.empty()) {
        std::unique_ptr<BytePipe> pipe;
        std::string label;
        const Status st = hooks.open_pipe(endpoint_id, pipe, label);
        if (!st.ok()) {
            return st;
        }
        return open_with_pipe(std::move(pipe), std::move(label), can_bitrate, out_device, cancel);
    }

    if (!hooks.probe) {
        std::unique_ptr<BytePipe> pipe;
        std::string label;
        const Status st = hooks.open_pipe({}, pipe, label);
        if (!st.ok()) {
            return st;
        }
        return open_with_pipe(std::move(pipe), std::move(label), can_bitrate, out_device, cancel);
    }

    const ProbeResult probed = hooks.probe();
    if (is_cancelled(cancel)) {
        return cancelled_status();
    }
    bool tried_ready = false;
    std::optional<Status> best_failure;
    auto record_failure = [&](Status st) {
        if (!best_failure.has_value() ||
            (best_failure->err == Err::NotFound && st.err != Err::NotFound)) {
            best_failure = std::move(st);
        }
    };

    for (const Endpoint& ep : probed.endpoints) {
        if (ep.health != EndpointHealth::Ready) {
            continue;
        }
        if (is_cancelled(cancel)) {
            return cancelled_status();
        }
        tried_ready = true;
        std::unique_ptr<BytePipe> pipe;
        std::string label;
        const Status pst = hooks.open_pipe(ep.id, pipe, label);
        if (!pst.ok()) {
            record_failure(pst);
            continue;
        }
        if (label.empty()) {
            label = ep.label;
        }
        const Status ost =
            open_with_pipe(std::move(pipe), std::move(label), can_bitrate, out_device, cancel);
        if (ost.ok()) {
            return Status::success();
        }
        if (ost.err == Err::Cancelled) {
            return ost;
        }
        record_failure(ost);
    }

    if (tried_ready && best_failure.has_value()) {
        if (best_failure->err == Err::NotFound) {
            if (std::optional<Status> non_ready = best_non_ready_endpoint_status(probed);
                non_ready.has_value()) {
                return std::move(*non_ready);
            }
        }
        return std::move(*best_failure);
    }

    switch (probed.summary) {
    case ProbeSummary::DriverBlocked:
        return Status::failure(
            Err::DriverBlocked,
            "OpenPort 2.0 driver is blocked by Windows",
            probed.guidance);
    case ProbeSummary::PermissionDenied:
        return Status::failure(
            Err::PermissionDenied,
            "Permission denied opening OpenPort 2.0",
            probed.guidance);
    case ProbeSummary::Busy:
        return Status::failure(
            Err::Busy,
            "OpenPort 2.0 is in use by another application",
            probed.guidance);
    case ProbeSummary::Ready:
    case ProbeSummary::NotFound:
        return Status::failure(
            Err::NotFound,
            "No OpenPort 2.0 device found",
            probed.guidance.empty() ? "Connect an OpenPort 2.0 cable over USB." : probed.guidance);
    }
    return Status::failure(
        Err::NotFound,
        "No OpenPort 2.0 device found",
        "Connect an OpenPort 2.0 cable over USB.");
}

} // namespace detail

Device::Device(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Device::~Device() {
    close();
}

Status Device::open(
    std::unique_ptr<Device>& out,
    std::uint32_t can_bitrate,
    std::string_view endpoint_id,
    const std::atomic<bool>* cancel) {
    const detail::PlatformOpenHooks hooks{
        []() { return detail::platform_probe(); },
        [](std::string_view id, std::unique_ptr<detail::BytePipe>& pipe, std::string& label) {
            return detail::platform_open_pipe(id, pipe, label);
        },
    };
    return detail::open_with_hooks(can_bitrate, endpoint_id, hooks, out, cancel);
}

Status Device::add_pass_filter(
    std::uint32_t mask,
    std::uint32_t pattern,
    std::uint32_t& out_filter_id) {
    out_filter_id = 0U;
    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [mask, pattern](std::uint16_t seq) {
            return wire::build_add_pass_filter(mask, pattern, seq);
        },
        kDefaultCmdTimeoutMs,
        reply);
    if (!st.ok()) {
        return st;
    }
    if (reply.kind == wire::ReplyKind::Error) {
        return impl_->handle_device_error(reply.error_code);
    }
    if (reply.kind != wire::ReplyKind::FilterStarted || reply.proto_or_param != wire::kProtoCan) {
        return Status::failure(Err::ProtocolError, "Unexpected reply to OpenPort 2.0 atf5");
    }
    out_filter_id = reply.value;
    return Status::success();
}

Status Device::remove_filter(std::uint32_t filter_id) {
    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [filter_id](std::uint16_t seq) { return wire::build_remove_filter(filter_id, seq); },
        kDefaultCmdTimeoutMs,
        reply);
    if (!st.ok()) {
        return st;
    }
    return impl_->expect_ok_reply(reply);
}

Status Device::clear_filters() {
    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [](std::uint16_t seq) { return wire::build_clear_filters(seq); },
        kDefaultCmdTimeoutMs,
        reply);
    if (!st.ok()) {
        return st;
    }
    return impl_->expect_ok_reply(reply);
}

void Device::clear_rx() noexcept {
    std::lock_guard<std::mutex> lock(impl_->state_mutex_);
    impl_->rx_queue_.clear();
}

Status Device::write_can(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t timeout_ms,
    TxFlags flags) {
    if (const Status valid = validate_can_tx_args(can_id, data, flags); !valid.ok()) {
        return valid;
    }

    if (timeout_ms == 0U) {
        const std::vector<std::uint8_t> cmd = wire::build_tx_can_async(can_id, data, flags);
        std::lock_guard<std::timed_mutex> cmd_lock(impl_->cmd_mutex_);
        {
            std::lock_guard<std::mutex> lock(impl_->state_mutex_);
            if (impl_->closed_ || impl_->closing_ || impl_->disconnected_) {
                return impl_->disconnected_status_locked();
            }
        }
        const Status wr = impl_->pipe_->write_all(cmd);
        if (!wr.ok()) {
            impl_->retire_transport(
                wr.err == Err::Disconnected ? Err::Disconnected : Err::IoError,
                wr.detail);
            return wr;
        }
        return Status::success();
    }

    const std::uint32_t wait_ms = wire::compute_tx_reply_wait_ms(timeout_ms);

    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [can_id, data, timeout_ms, flags](std::uint16_t seq) {
            return wire::build_tx_can_blocking(can_id, data, timeout_ms, flags, seq);
        },
        wait_ms,
        reply);
    if (!st.ok()) {
        return st;
    }
    return impl_->expect_ok_reply(reply);
}

Status Device::read_can(
    std::span<RxFrame> out,
    std::size_t& out_count,
    std::uint32_t timeout_ms) {
    out_count = 0U;

    std::unique_lock<std::mutex> lock(impl_->state_mutex_);
    if (impl_->closed_ || impl_->closing_ || impl_->disconnected_) {
        return impl_->disconnected_status_locked();
    }

    auto drain = [&] {
        while (out_count < out.size() && !impl_->rx_queue_.empty()) {
            out[out_count] = impl_->rx_queue_.front();
            impl_->rx_queue_.pop_front();
            ++out_count;
        }
    };

    drain();
    if (out_count > 0U) {
        return Status::success();
    }
    if (out.empty() || timeout_ms == 0U) {
        return Status::success();
    }

    const auto deadline = compute_deadline(timeout_ms);
    impl_->rx_cv_.wait_until(lock, deadline, [this] {
        return !impl_->rx_queue_.empty() || impl_->closed_ || impl_->closing_ ||
               impl_->disconnected_;
    });

    if (impl_->closed_ || impl_->closing_ || impl_->disconnected_) {
        return impl_->disconnected_status_locked();
    }
    drain();
    return Status::success();
}

Status Device::read_vbatt_mv(std::uint32_t& out_mv) {
    out_mv = 0U;
    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [](std::uint16_t seq) { return wire::build_read_vbatt(seq); },
        kDefaultCmdTimeoutMs,
        reply);
    if (!st.ok()) {
        return st;
    }
    if (reply.kind == wire::ReplyKind::Error) {
        return impl_->handle_device_error(reply.error_code);
    }
    if (reply.kind != wire::ReplyKind::ReadValue || reply.proto_or_param != wire::kVbattParamId) {
        return Status::failure(Err::ProtocolError, "Unexpected reply to OpenPort 2.0 atr 16");
    }
    out_mv = reply.value;
    return Status::success();
}

Status Device::start_periodic(
    std::uint32_t can_id,
    std::span<const std::uint8_t> data,
    std::uint32_t interval_ms,
    TxFlags flags,
    std::uint32_t& out_msg_id) {
    out_msg_id = 0U;
    if (const Status valid = validate_can_tx_args(can_id, data, flags); !valid.ok()) {
        return valid;
    }
    if (interval_ms == 0U) {
        return Status::failure(Err::InvalidArgument, "Periodic interval must be greater than zero");
    }

    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [can_id, data, interval_ms, flags](std::uint16_t seq) {
            return wire::build_start_periodic(can_id, data, interval_ms, flags, seq);
        },
        kDefaultCmdTimeoutMs,
        reply);
    if (!st.ok()) {
        return st;
    }
    if (reply.kind == wire::ReplyKind::Error) {
        return impl_->handle_device_error(reply.error_code);
    }
    if (reply.kind != wire::ReplyKind::PeriodicStarted || reply.proto_or_param != wire::kProtoCan) {
        return Status::failure(Err::ProtocolError, "Unexpected reply to OpenPort 2.0 atm5");
    }
    out_msg_id = reply.value;
    return Status::success();
}

void Device::stop_periodic(std::uint32_t msg_id) noexcept {
    try {
        wire::WireReply reply;
        const Status st = impl_->send_sequenced(
            [msg_id](std::uint16_t seq) { return wire::build_stop_periodic(msg_id, seq); },
            500U,
            reply);
        if (st.ok() && reply.kind == wire::ReplyKind::Error) {
            const Status err_st = impl_->handle_device_error(reply.error_code);
            (void)err_st;
        }
    } catch (...) {
        // Best-effort noexcept helper must never abort the process.
    }
}

Status Device::clear_periodic() {
    wire::WireReply reply;
    const Status st = impl_->send_sequenced(
        [](std::uint16_t seq) { return wire::build_clear_periodic(seq); },
        kDefaultCmdTimeoutMs,
        reply);
    if (!st.ok()) {
        return st;
    }
    return impl_->expect_ok_reply(reply);
}

std::string_view Device::label() const noexcept {
    return impl_->label_;
}

std::string_view Device::firmware_version() const noexcept {
    return impl_->firmware_version_;
}

void Device::close() noexcept {
    if (impl_ != nullptr) {
        impl_->shutdown(impl_->is_can_connected());
    }
}

} // namespace openport2
