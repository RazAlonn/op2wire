#include "openport2/device.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

namespace {

constexpr std::uint32_t kMaxListenPollMs = 100U;

[[nodiscard]] const char* summary_name(openport2::ProbeSummary summary) noexcept {
    switch (summary) {
    case openport2::ProbeSummary::Ready:
        return "Ready";
    case openport2::ProbeSummary::NotFound:
        return "NotFound";
    case openport2::ProbeSummary::DriverBlocked:
        return "DriverBlocked";
    case openport2::ProbeSummary::PermissionDenied:
        return "PermissionDenied";
    case openport2::ProbeSummary::Busy:
        return "Busy";
    }
    return "Unknown";
}

[[nodiscard]] const char* health_name(openport2::EndpointHealth health) noexcept {
    switch (health) {
    case openport2::EndpointHealth::Ready:
        return "Ready";
    case openport2::EndpointHealth::DriverBlocked:
        return "DriverBlocked";
    case openport2::EndpointHealth::PermissionDenied:
        return "PermissionDenied";
    case openport2::EndpointHealth::Busy:
        return "Busy";
    }
    return "Unknown";
}

[[nodiscard]] bool parse_bitrate(std::string_view text, std::uint32_t& out_bitrate) noexcept {
    if (text.empty()) {
        return false;
    }
    std::uint32_t mult = 1U;
    if (text.back() == 'k' || text.back() == 'K') {
        mult = 1000U;
        text.remove_suffix(1U);
    }
    if (text.empty()) {
        return false;
    }
    std::uint32_t value = 0U;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0U) {
        return false;
    }
    if (value > std::numeric_limits<std::uint32_t>::max() / mult) {
        return false;
    }
    out_bitrate = value * mult;
    return true;
}

[[nodiscard]] int finish_stdout() {
    std::cout.flush();
    if (!std::cout.good()) {
        std::cerr << "Failed to write standard output\n";
        return 1;
    }
    return 0;
}

[[nodiscard]] std::string format_can_frame(const openport2::RxFrame& frame) {
    std::ostringstream oss;
    oss << frame.timestamp_us << " us  0x" << std::hex << std::uppercase;
    if (frame.is_extended) {
        oss << std::setw(8) << std::setfill('0') << frame.can_id << 'X';
    } else {
        oss << frame.can_id;
    }
    const auto payload = frame.payload();
    oss << std::dec << " [" << payload.size() << ']';
    oss << std::hex << std::uppercase << std::setfill('0');
    for (const std::uint8_t byte : payload) {
        oss << ' ' << std::setw(2) << static_cast<unsigned>(byte);
    }
    if (frame.is_tx_echo) {
        oss << " [tx]";
    }
    return oss.str();
}

[[nodiscard]] std::chrono::steady_clock::time_point compute_listen_deadline(
    std::chrono::steady_clock::time_point start,
    std::uint32_t duration_sec) noexcept {
    using SecRep = std::chrono::seconds::rep;
    const auto max_sec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::time_point::max() - start);
    const SecRep req_sec = static_cast<SecRep>(duration_sec);
    if (req_sec >= max_sec.count()) {
        return std::chrono::steady_clock::time_point::max();
    }
    return start + std::chrono::seconds(req_sec);
}

[[nodiscard]] std::uint32_t compute_listen_poll_ms(
    std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::time_point end) noexcept {
    if (now >= end) {
        return 0U;
    }
    using MsRep = std::chrono::milliseconds::rep;
    const MsRep remaining_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(end - now).count();
    if (remaining_ms <= 0) {
        return 0U;
    }
    const MsRep clamped = std::min<MsRep>(remaining_ms, static_cast<MsRep>(kMaxListenPollMs));
    return static_cast<std::uint32_t>(clamped);
}

int run_probe() {
    const openport2::ProbeResult res = openport2::probe();
    std::cout << "summary: " << summary_name(res.summary) << '\n';
    if (!res.guidance.empty()) {
        std::cout << "guidance: " << res.guidance << '\n';
    }
    for (const openport2::Endpoint& ep : res.endpoints) {
        std::cout << "  - [" << health_name(ep.health) << "] " << ep.label
                  << " (id=" << ep.id << ")\n";
        if (!ep.guidance.empty()) {
            std::cout << "    guidance: " << ep.guidance << '\n';
        }
    }
    return finish_stdout();
}

int run_vbatt() {
    std::unique_ptr<openport2::Device> dev;
    const openport2::Status st = openport2::Device::open(dev, 500'000U);
    if (!st.ok()) {
        std::cerr << "open failed: " << st.detail << '\n';
        if (!st.guidance.empty()) {
            std::cerr << "guidance: " << st.guidance << '\n';
        }
        return 1;
    }
    std::cout << "device: " << dev->label() << " (fw " << dev->firmware_version() << ")\n";

    std::uint32_t mv = 0U;
    const openport2::Status vst = dev->read_vbatt_mv(mv);
    if (!vst.ok()) {
        std::cerr << "read_vbatt_mv failed: " << vst.detail << '\n';
        return 1;
    }
    std::cout << "vbatt: " << mv << " mV (" << std::fixed << std::setprecision(2)
              << (static_cast<double>(mv) / 1000.0) << " V)\n";
    return finish_stdout();
}

int run_listen(std::uint32_t bitrate, std::uint32_t duration_sec) {
    std::unique_ptr<openport2::Device> dev;
    const openport2::Status st = openport2::Device::open(dev, bitrate);
    if (!st.ok()) {
        std::cerr << "open failed: " << st.detail << '\n';
        if (!st.guidance.empty()) {
            std::cerr << "guidance: " << st.guidance << '\n';
        }
        return 1;
    }
    std::cout << "listening on " << dev->label() << " (fw " << dev->firmware_version()
              << ") at " << bitrate << " bps for " << duration_sec << "s...\n";

    std::uint32_t filter_id = 0U;
    const openport2::Status fst = dev->add_pass_filter(0U, 0U, filter_id);
    if (!fst.ok()) {
        std::cerr << "add_pass_filter failed: " << fst.detail << '\n';
        return 1;
    }
    dev->clear_rx();

    const auto end = compute_listen_deadline(std::chrono::steady_clock::now(), duration_sec);
    std::array<openport2::RxFrame, 32> batch{};
    std::size_t total = 0U;
    for (;;) {
        const std::uint32_t poll_ms =
            compute_listen_poll_ms(std::chrono::steady_clock::now(), end);
        if (poll_ms == 0U) {
            break;
        }
        std::size_t count = 0U;
        const openport2::Status rst = dev->read_can(batch, count, poll_ms);
        if (!rst.ok()) {
            std::cerr << "read_can failed: " << rst.detail << '\n';
            return 1;
        }
        if (std::chrono::steady_clock::now() > end) {
            break;
        }
        for (std::size_t i = 0U; i < count; ++i) {
            std::cout << format_can_frame(batch[i]) << '\n';
            ++total;
        }
        if (!std::cout.good()) {
            return finish_stdout();
        }
    }

    std::cout << "received " << total << " frame(s)\n";
    return finish_stdout();
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view cmd = (argc >= 2) ? std::string_view(argv[1]) : std::string_view("probe");
    if (cmd == "probe" && argc <= 2) {
        return run_probe();
    }
    if (cmd == "vbatt" && argc == 2) {
        return run_vbatt();
    }
    if (cmd == "listen" && argc <= 4) {
        std::uint32_t bitrate = 500'000U;
        if (argc >= 3 && !parse_bitrate(argv[2], bitrate)) {
            std::cerr << "Invalid bitrate: " << argv[2] << '\n';
            return 2;
        }
        std::uint32_t seconds = 5U;
        if (argc >= 4) {
            const std::string_view sec_arg(argv[3]);
            const auto [ptr, ec] =
                std::from_chars(sec_arg.data(), sec_arg.data() + sec_arg.size(), seconds);
            if (ec != std::errc{} || ptr != sec_arg.data() + sec_arg.size() || seconds == 0U) {
                std::cerr << "Invalid duration: " << argv[3] << '\n';
                return 2;
            }
        }
        return run_listen(bitrate, seconds);
    }

    std::cerr << "Usage: openport2_probe [probe | vbatt | listen [500k] [seconds]]\n";
    return 2;
}
