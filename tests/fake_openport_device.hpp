#pragma once

#include "byte_pipe.hpp"
#include "openport2/device.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace openport2::test {

struct RecordedFilter {
    std::uint32_t id = 0U;
    std::uint32_t mask = 0U;
    std::uint32_t pattern = 0U;
};

struct RecordedTx {
    std::uint32_t can_id = 0U;
    std::vector<std::uint8_t> payload;
    std::uint32_t tx_flags = 0U;
    std::uint64_t timeout_us = 0U;
    bool blocking = false;
};

struct RecordedPeriodic {
    std::uint32_t id = 0U;
    std::uint32_t can_id = 0U;
    std::vector<std::uint8_t> payload;
    std::uint64_t interval_us = 0U;
    std::uint32_t tx_flags = 0U;
};

class FakeOpenPortDevice : public std::enable_shared_from_this<FakeOpenPortDevice> {
public:
    FakeOpenPortDevice() = default;

    [[nodiscard]] std::unique_ptr<detail::BytePipe> make_pipe() {
        return std::make_unique<PipeAdapter>(shared_from_this());
    }

    void set_firmware_version(std::string ver) {
        std::lock_guard<std::mutex> lock(mutex_);
        firmware_version_ = std::move(ver);
    }

    void set_vbatt_mv(std::uint32_t mv) {
        std::lock_guard<std::mutex> lock(mutex_);
        vbatt_mv_ = mv;
    }

    void set_max_read_chunk(std::size_t max_bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        max_read_chunk_ = max_bytes;
    }

    void set_next_error(std::int32_t j2534_code) {
        std::lock_guard<std::mutex> lock(mutex_);
        next_error_ = j2534_code;
    }

    void set_drop_next_reply(bool drop) {
        std::lock_guard<std::mutex> lock(mutex_);
        drop_next_reply_ = drop;
    }

    void set_enforce_filters(bool enforce) {
        std::lock_guard<std::mutex> lock(mutex_);
        enforce_filters_ = enforce;
    }

    void set_compact_replies(bool compact) {
        std::lock_guard<std::mutex> lock(mutex_);
        compact_replies_ = compact;
    }

    void inject_raw_bytes(std::span<const std::uint8_t> bytes) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const std::uint8_t b : bytes) {
                device_to_host_.push_back(b);
            }
        }
        cv_.notify_all();
    }

    void inject_can_rx(
        std::uint32_t can_id,
        std::span<const std::uint8_t> payload,
        std::uint32_t timestamp_us,
        std::uint8_t flags = 0U) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (enforce_filters_ && !matches_any_filter_locked(can_id)) {
                return;
            }
            const std::uint8_t body_len = static_cast<std::uint8_t>(9U + payload.size());
            device_to_host_.push_back(static_cast<std::uint8_t>('a'));
            device_to_host_.push_back(static_cast<std::uint8_t>('r'));
            device_to_host_.push_back(static_cast<std::uint8_t>('5'));
            device_to_host_.push_back(body_len);
            device_to_host_.push_back(flags);
            push_be32_locked(timestamp_us);
            push_be32_locked(can_id);
            for (const std::uint8_t b : payload) {
                device_to_host_.push_back(b);
            }
        }
        cv_.notify_all();
    }

    void simulate_unplug() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            unplugged_ = true;
        }
        cv_.notify_all();
    }

    [[nodiscard]] std::uint32_t can_bitrate() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return can_bitrate_;
    }

    [[nodiscard]] bool can_connected() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return can_connected_;
    }

    [[nodiscard]] bool loopback_disabled() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return loopback_set_ && !loopback_enabled_;
    }

    [[nodiscard]] bool saw_atc5() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return saw_atc5_;
    }

    [[nodiscard]] bool saw_atz() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return saw_atz_;
    }

    [[nodiscard]] std::vector<std::string> command_history() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return command_history_;
    }

    [[nodiscard]] std::vector<RecordedFilter> active_filters() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return filters_;
    }

    [[nodiscard]] std::vector<RecordedTx> tx_log() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return tx_log_;
    }

    [[nodiscard]] std::vector<RecordedPeriodic> active_periodics() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return periodics_;
    }

    [[nodiscard]] bool protocol_violation() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return !violation_reason_.empty();
    }

    [[nodiscard]] std::string violation_reason() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return violation_reason_;
    }

private:
    class PipeAdapter final : public detail::BytePipe {
    public:
        explicit PipeAdapter(std::shared_ptr<FakeOpenPortDevice> dev) : dev_(std::move(dev)) {}

        Status write_all(std::span<const std::uint8_t> data) override {
            return dev_->on_host_write(data);
        }

        detail::PipeReadResult read_some(
            std::span<std::uint8_t> buffer,
            std::uint32_t timeout_ms) override {
            return dev_->on_host_read(buffer, timeout_ms);
        }

        void close() noexcept override { dev_->on_host_close(); }

    private:
        std::shared_ptr<FakeOpenPortDevice> dev_;
    };

    static std::uint32_t read_be32(const std::uint8_t* ptr) noexcept {
        return (static_cast<std::uint32_t>(ptr[0]) << 24U) |
               (static_cast<std::uint32_t>(ptr[1]) << 16U) |
               (static_cast<std::uint32_t>(ptr[2]) << 8U) |
               static_cast<std::uint32_t>(ptr[3]);
    }

    template <typename Int>
    static bool parse_int(std::string_view tok, Int& out) noexcept {
        if (tok.empty()) {
            return false;
        }
        Int val = 0;
        const char* const b = tok.data();
        const char* const e = b + tok.size();
        const auto [ptr, ec] = std::from_chars(b, e, val);
        if (ec != std::errc{} || ptr != e) {
            return false;
        }
        out = val;
        return true;
    }

    static std::vector<std::string_view> split_tokens(std::string_view line) {
        std::vector<std::string_view> tokens;
        while (!line.empty()) {
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
                line.remove_prefix(1U);
            }
            if (line.empty()) {
                break;
            }
            const std::size_t pos = line.find_first_of(" \t\r");
            if (pos == std::string_view::npos) {
                tokens.push_back(line);
                break;
            }
            tokens.push_back(line.substr(0U, pos));
            line.remove_prefix(pos);
        }
        return tokens;
    }

    void push_str_locked(std::string_view text) {
        for (const char ch : text) {
            device_to_host_.push_back(static_cast<std::uint8_t>(ch));
        }
    }

    void push_be32_locked(std::uint32_t value) {
        device_to_host_.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
        device_to_host_.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
        device_to_host_.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
        device_to_host_.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    }

    [[nodiscard]] bool matches_any_filter_locked(std::uint32_t can_id) const noexcept {
        for (const RecordedFilter& f : filters_) {
            if ((can_id & f.mask) == (f.pattern & f.mask)) {
                return true;
            }
        }
        return false;
    }

    void flag_violation_locked(std::string reason) {
        if (violation_reason_.empty()) {
            violation_reason_ = std::move(reason);
        }
    }

    void send_ok_or_fault_locked(std::uint16_t seq) {
        if (drop_next_reply_) {
            drop_next_reply_ = false;
            return;
        }
        if (next_error_.has_value()) {
            const std::int32_t code = *next_error_;
            next_error_.reset();
            push_str_locked("are " + std::to_string(code) + " " + std::to_string(seq) + "\r\n");
            return;
        }
        push_str_locked("aro " + std::to_string(seq) + "\r\n");
    }

    Status on_host_write(std::span<const std::uint8_t> data) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (unplugged_ || closed_) {
                return Status::failure(Err::Disconnected, "Fake OpenPort 2.0 disconnected");
            }
            host_to_device_.insert(host_to_device_.end(), data.begin(), data.end());
            process_incoming_locked();
        }
        cv_.notify_all();
        return Status::success();
    }

    detail::PipeReadResult on_host_read(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        cv_.wait_until(lock, deadline, [this] {
            return !device_to_host_.empty() || unplugged_ || closed_;
        });

        if (!device_to_host_.empty()) {
            std::size_t limit = std::min(buffer.size(), device_to_host_.size());
            if (max_read_chunk_ > 0U) {
                limit = std::min(limit, max_read_chunk_);
            }
            for (std::size_t i = 0U; i < limit; ++i) {
                buffer[i] = device_to_host_.front();
                device_to_host_.pop_front();
            }
            return detail::PipeReadResult{detail::PipeReadStatus::Ok, limit, {}};
        }

        if (unplugged_) {
            return detail::PipeReadResult{
                detail::PipeReadStatus::Disconnected,
                0U,
                "Simulated USB unplug"};
        }
        if (closed_) {
            return detail::PipeReadResult{
                detail::PipeReadStatus::Disconnected,
                0U,
                "Pipe closed"};
        }
        return detail::PipeReadResult{detail::PipeReadStatus::Timeout, 0U, {}};
    }

    void on_host_close() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    void process_incoming_locked() {
        for (;;) {
            if (pending_binary_bytes_ > 0U) {
                if (host_to_device_.size() < pending_binary_bytes_) {
                    return;
                }
                std::vector<std::uint8_t> body(
                    host_to_device_.begin(),
                    host_to_device_.begin() + static_cast<std::ptrdiff_t>(pending_binary_bytes_));
                host_to_device_.erase(
                    host_to_device_.begin(),
                    host_to_device_.begin() + static_cast<std::ptrdiff_t>(pending_binary_bytes_));
                pending_binary_bytes_ = 0U;
                handle_binary_body_locked(body);
                continue;
            }

            const auto nl = std::find(
                host_to_device_.begin(),
                host_to_device_.end(),
                static_cast<std::uint8_t>('\n'));
            if (nl == host_to_device_.end()) {
                return;
            }

            std::string line;
            for (auto it = host_to_device_.begin(); it != nl; ++it) {
                if (*it != static_cast<std::uint8_t>('\r')) {
                    line.push_back(static_cast<char>(*it));
                }
            }
            host_to_device_.erase(host_to_device_.begin(), nl + 1);

            if (line.empty()) {
                continue;
            }
            handle_command_line_locked(line);
        }
    }

    void handle_command_line_locked(const std::string& line) {
        command_history_.push_back(line);
        const std::vector<std::string_view> tok = split_tokens(line);
        if (tok.empty()) {
            return;
        }

        const std::string_view cmd = tok[0];

        if (cmd == "ati") {
            if (tok.size() != 1U) {
                flag_violation_locked("ati must not carry arguments: " + line);
                return;
            }
            if (drop_next_reply_) {
                drop_next_reply_ = false;
                return;
            }
            push_str_locked("ari main code version : " + firmware_version_ + "\r\n");
            return;
        }

        if (cmd == "ata") {
            std::uint16_t seq = 0U;
            if (tok.size() != 2U || !parse_int(tok[1], seq) || seq == 0U) {
                flag_violation_locked("invalid ata: " + line);
                return;
            }
            can_connected_ = false;
            filters_.clear();
            periodics_.clear();
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "ato5") {
            std::uint32_t flags = 0U;
            std::uint32_t bitrate = 0U;
            std::uint32_t slot = 0U;
            std::uint16_t seq = 0U;
            if (tok.size() != 5U || !parse_int(tok[1], flags) || !parse_int(tok[2], bitrate) ||
                !parse_int(tok[3], slot) || !parse_int(tok[4], seq) || flags != 0U || slot != 0U ||
                seq == 0U) {
                flag_violation_locked("invalid ato5: " + line);
                return;
            }
            can_bitrate_ = bitrate;
            can_connected_ = true;
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "ats5") {
            std::uint32_t param = 0U;
            std::uint32_t val = 0U;
            std::uint16_t seq = 0U;
            if (tok.size() != 4U || !parse_int(tok[1], param) || !parse_int(tok[2], val) ||
                !parse_int(tok[3], seq) || seq == 0U) {
                flag_violation_locked("invalid ats5: " + line);
                return;
            }
            if (param == 3U) {
                loopback_set_ = true;
                loopback_enabled_ = (val != 0U);
            }
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "atc5") {
            std::uint16_t seq = 0U;
            if (tok.size() != 2U || !parse_int(tok[1], seq) || seq == 0U) {
                flag_violation_locked("invalid atc5: " + line);
                return;
            }
            saw_atc5_ = true;
            can_connected_ = false;
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "atz") {
            std::uint16_t seq = 0U;
            if (tok.size() != 2U || !parse_int(tok[1], seq) || seq == 0U) {
                flag_violation_locked("invalid atz: " + line);
                return;
            }
            saw_atz_ = true;
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "atf5") {
            std::uint32_t type = 0U;
            std::uint32_t tx_flags = 0U;
            std::uint32_t data_size = 0U;
            std::uint16_t seq = 0U;
            if (tok.size() != 5U || !parse_int(tok[1], type) || !parse_int(tok[2], tx_flags) ||
                !parse_int(tok[3], data_size) || !parse_int(tok[4], seq) || type != 1U ||
                tx_flags != 0U || data_size != 4U || seq == 0U) {
                flag_violation_locked("invalid atf5: " + line);
                return;
            }
            pending_kind_ = PendingBinaryKind::Filter;
            pending_seq_ = seq;
            pending_binary_bytes_ = 8U;
            return;
        }

        if (cmd == "atk5") {
            std::int32_t filter_id = 0;
            std::uint16_t seq = 0U;
            if (tok.size() != 3U || !parse_int(tok[1], filter_id) || !parse_int(tok[2], seq) ||
                seq == 0U) {
                flag_violation_locked("invalid atk5: " + line);
                return;
            }
            if (filter_id == -1) {
                filters_.clear();
                send_ok_or_fault_locked(seq);
                return;
            }
            const auto it = std::find_if(filters_.begin(), filters_.end(), [filter_id](const RecordedFilter& f) {
                return f.id == static_cast<std::uint32_t>(filter_id);
            });
            if (it == filters_.end()) {
                push_str_locked("are 22 " + std::to_string(seq) + "\r\n");
                return;
            }
            filters_.erase(it);
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "att5") {
            std::uint32_t data_size = 0U;
            std::uint32_t tx_flags = 0U;
            std::uint64_t timeout_us = 0U;
            if ((tok.size() != 4U && tok.size() != 5U) || !parse_int(tok[1], data_size) ||
                !parse_int(tok[2], tx_flags) || !parse_int(tok[3], timeout_us) ||
                data_size < 4U || data_size > 12U) {
                flag_violation_locked("invalid att5: " + line);
                return;
            }
            if (tok.size() == 5U) {
                std::uint16_t seq = 0U;
                if (!parse_int(tok[4], seq) || seq == 0U) {
                    flag_violation_locked("invalid att5 seq: " + line);
                    return;
                }
                pending_tx_blocking_ = true;
                pending_seq_ = seq;
            } else {
                if (timeout_us != 50'000ULL) {
                    flag_violation_locked("async att5 must use 50000 us default: " + line);
                    return;
                }
                pending_tx_blocking_ = false;
                pending_seq_ = 0U;
            }
            pending_kind_ = PendingBinaryKind::Tx;
            pending_tx_flags_ = tx_flags;
            pending_timeout_or_interval_us_ = timeout_us;
            pending_binary_bytes_ = data_size;
            return;
        }

        if (cmd == "atm5") {
            std::uint64_t interval_us = 0U;
            std::uint32_t reserved_zero = 0U;
            std::uint32_t tx_flags = 0U;
            std::uint32_t data_size = 0U;
            std::uint16_t seq = 0U;
            if (tok.size() != 6U || !parse_int(tok[1], interval_us) ||
                !parse_int(tok[2], reserved_zero) || !parse_int(tok[3], tx_flags) ||
                !parse_int(tok[4], data_size) || !parse_int(tok[5], seq) || reserved_zero != 0U ||
                data_size < 4U || data_size > 12U || seq == 0U) {
                flag_violation_locked("invalid atm5: " + line);
                return;
            }
            pending_kind_ = PendingBinaryKind::Periodic;
            pending_timeout_or_interval_us_ = interval_us;
            pending_tx_flags_ = tx_flags;
            pending_seq_ = seq;
            pending_binary_bytes_ = data_size;
            return;
        }

        if (cmd == "atn5") {
            std::uint32_t msg_id = 0U;
            std::uint16_t seq = 0U;
            if (tok.size() != 3U || !parse_int(tok[1], msg_id) || !parse_int(tok[2], seq) ||
                seq == 0U) {
                flag_violation_locked("invalid atn5: " + line);
                return;
            }
            const auto it = std::find_if(
                periodics_.begin(),
                periodics_.end(),
                [msg_id](const RecordedPeriodic& p) { return p.id == msg_id; });
            if (it == periodics_.end()) {
                push_str_locked("are 23 " + std::to_string(seq) + "\r\n");
                return;
            }
            periodics_.erase(it);
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "atl5") {
            std::uint16_t seq = 0U;
            if (tok.size() != 2U || !parse_int(tok[1], seq) || seq == 0U) {
                flag_violation_locked("invalid atl5: " + line);
                return;
            }
            periodics_.clear();
            send_ok_or_fault_locked(seq);
            return;
        }

        if (cmd == "atr") {
            std::uint32_t param = 0U;
            std::uint16_t seq = 0U;
            if (tok.size() != 3U || !parse_int(tok[1], param) || !parse_int(tok[2], seq) ||
                param != 16U || seq == 0U) {
                flag_violation_locked("invalid atr: " + line);
                return;
            }
            if (drop_next_reply_) {
                drop_next_reply_ = false;
                return;
            }
            if (next_error_.has_value()) {
                const std::int32_t code = *next_error_;
                next_error_.reset();
                push_str_locked("are " + std::to_string(code) + " " + std::to_string(seq) + "\r\n");
                return;
            }
            push_str_locked(
                std::string(compact_replies_ ? "arr16 " : "arr 16 ") + std::to_string(vbatt_mv_) +
                " " + std::to_string(seq) + "\r\n");
            return;
        }

        flag_violation_locked("unknown command: " + line);
    }

    void handle_binary_body_locked(const std::vector<std::uint8_t>& body) {
        switch (pending_kind_) {
        case PendingBinaryKind::Filter: {
            if (drop_next_reply_) {
                drop_next_reply_ = false;
                return;
            }
            if (next_error_.has_value()) {
                const std::int32_t code = *next_error_;
                next_error_.reset();
                push_str_locked(
                    "are " + std::to_string(code) + " " + std::to_string(pending_seq_) + "\r\n");
                return;
            }
            const std::uint32_t mask = read_be32(body.data());
            const std::uint32_t pattern = read_be32(body.data() + 4U);
            const std::uint32_t id = next_filter_id_++;
            filters_.push_back(RecordedFilter{id, mask, pattern});
            push_str_locked(
                std::string(compact_replies_ ? "arf5 " : "arf 5 ") + std::to_string(id) + " " +
                std::to_string(pending_seq_) + "\r\n");
            return;
        }

        case PendingBinaryKind::Tx: {
            RecordedTx rec;
            rec.can_id = read_be32(body.data());
            rec.payload.assign(body.begin() + 4, body.end());
            rec.tx_flags = pending_tx_flags_;
            rec.timeout_us = pending_timeout_or_interval_us_;
            rec.blocking = pending_tx_blocking_;
            tx_log_.push_back(std::move(rec));
            if (pending_tx_blocking_) {
                send_ok_or_fault_locked(pending_seq_);
            }
            return;
        }

        case PendingBinaryKind::Periodic: {
            if (drop_next_reply_) {
                drop_next_reply_ = false;
                return;
            }
            if (next_error_.has_value()) {
                const std::int32_t code = *next_error_;
                next_error_.reset();
                push_str_locked(
                    "are " + std::to_string(code) + " " + std::to_string(pending_seq_) + "\r\n");
                return;
            }
            RecordedPeriodic rec;
            rec.id = next_periodic_id_++;
            rec.can_id = read_be32(body.data());
            rec.payload.assign(body.begin() + 4, body.end());
            rec.interval_us = pending_timeout_or_interval_us_;
            rec.tx_flags = pending_tx_flags_;
            const std::uint32_t id = rec.id;
            periodics_.push_back(std::move(rec));
            push_str_locked(
                std::string(compact_replies_ ? "arm5 " : "arm 5 ") + std::to_string(id) + " " +
                std::to_string(pending_seq_) + "\r\n");
            return;
        }

        case PendingBinaryKind::None:
            flag_violation_locked("unexpected binary body");
            return;
        }
    }

    enum class PendingBinaryKind {
        None,
        Filter,
        Tx,
        Periodic,
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;

    std::vector<std::uint8_t> host_to_device_;
    std::deque<std::uint8_t> device_to_host_;

    PendingBinaryKind pending_kind_ = PendingBinaryKind::None;
    std::size_t pending_binary_bytes_ = 0U;
    std::uint16_t pending_seq_ = 0U;
    std::uint32_t pending_tx_flags_ = 0U;
    std::uint64_t pending_timeout_or_interval_us_ = 0U;
    bool pending_tx_blocking_ = false;

    std::string firmware_version_ = "1.17.4877";
    std::uint32_t vbatt_mv_ = 12450U;
    std::size_t max_read_chunk_ = 0U;
    std::optional<std::int32_t> next_error_;
    bool drop_next_reply_ = false;
    bool enforce_filters_ = false;
    bool compact_replies_ = true;
    bool unplugged_ = false;
    bool closed_ = false;

    std::uint32_t can_bitrate_ = 0U;
    bool can_connected_ = false;
    bool loopback_set_ = false;
    bool loopback_enabled_ = true;
    bool saw_atc5_ = false;
    bool saw_atz_ = false;
    std::uint32_t next_filter_id_ = 1U;
    std::uint32_t next_periodic_id_ = 10U;

    std::vector<std::string> command_history_;
    std::vector<RecordedFilter> filters_;
    std::vector<RecordedTx> tx_log_;
    std::vector<RecordedPeriodic> periodics_;
    std::string violation_reason_;
};

} // namespace openport2::test
