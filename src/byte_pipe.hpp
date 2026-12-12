#pragma once

#include "openport2/device.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace openport2::detail {

enum class PipeReadStatus {
    Ok,
    Timeout,
    Disconnected,
    IoError,
};

struct PipeReadResult {
    PipeReadStatus status = PipeReadStatus::Timeout;
    std::size_t bytes_read = 0U;
    std::string detail;
};

class BytePipe {
public:
    virtual ~BytePipe() = default;
    BytePipe(const BytePipe&) = delete;
    BytePipe& operator=(const BytePipe&) = delete;
    BytePipe(BytePipe&&) = delete;
    BytePipe& operator=(BytePipe&&) = delete;

    [[nodiscard]] virtual Status write_all(std::span<const std::uint8_t> data) = 0;
    [[nodiscard]] virtual PipeReadResult read_some(std::span<std::uint8_t> buffer, std::uint32_t timeout_ms) = 0;
    virtual void close() noexcept = 0;

protected:
    BytePipe() = default;
};

[[nodiscard]] ProbeResult platform_probe();

[[nodiscard]] Status platform_open_pipe(
    std::string_view endpoint_id,
    std::unique_ptr<BytePipe>& out_pipe,
    std::string& out_label);

struct PlatformOpenHooks {
    std::function<ProbeResult()> probe;
    std::function<Status(std::string_view, std::unique_ptr<BytePipe>&, std::string&)> open_pipe;
};

[[nodiscard]] Status open_with_hooks(
    std::uint32_t can_bitrate,
    std::string_view endpoint_id,
    const PlatformOpenHooks& hooks,
    std::unique_ptr<Device>& out_device,
    const std::atomic<bool>* cancel = nullptr);

} // namespace openport2::detail
