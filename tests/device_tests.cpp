#include "fake_openport_device.hpp"
#include "openport2/device.hpp"
#include "openport_wire.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL device_tests.cpp:" << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)

void test_open_close_lifecycle() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    fake->set_firmware_version("1.17.4877");

    std::unique_ptr<openport2::Device> dev;
    const openport2::Status st =
        openport2::detail::open_with_pipe(fake->make_pipe(), "Fake Cable", 500'000U, dev);
    CHECK(st.ok());
    CHECK(dev != nullptr);
    if (!dev) {
        return;
    }

    CHECK(dev->label() == "Fake Cable");
    CHECK(dev->firmware_version() == "1.17.4877");
    CHECK(fake->can_connected());
    CHECK(fake->can_bitrate() == 500'000U);
    CHECK(fake->loopback_disabled());

    dev->close();
    dev->close(); // Idempotent.
    CHECK(fake->saw_atc5());
    CHECK(fake->saw_atz());
    CHECK(!fake->protocol_violation());
}

void test_filters_add_remove_clear() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    fake->set_enforce_filters(true);

    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    // Install 5 exact 11-bit filters.
    const std::array<std::uint32_t, 5> exact_ids = {0x6B0U, 0x6B1U, 0x6B2U, 0x7E8U, 0x7E9U};
    std::array<std::uint32_t, 5> filter_ids{};
    for (std::size_t i = 0U; i < exact_ids.size(); ++i) {
        CHECK(dev->add_pass_filter(0x7FFU, exact_ids[i], filter_ids[i]).ok());
        CHECK(filter_ids[i] > 0U);
    }
    CHECK(fake->active_filters().size() == 5U);

    // Non-matching frame is filtered out; matching frame passes.
    const std::array<std::uint8_t, 2> d1 = {0xAA, 0xBB};
    fake->inject_can_rx(0x123U, d1, 100U);
    fake->inject_can_rx(0x6B0U, d1, 200U);

    std::array<openport2::RxFrame, 4> rx{};
    std::size_t count = 0U;
    CHECK(dev->read_can(rx, count, 200U).ok());
    CHECK(count == 1U);
    if (count == 1U) {
        CHECK(rx[0].can_id == 0x6B0U);
    }

    // Add temporary pass-all filter (listen), verify 0x123 passes, then remove it via atk5.
    std::uint32_t pass_all_id = 0U;
    CHECK(dev->add_pass_filter(0U, 0U, pass_all_id).ok());
    CHECK(fake->active_filters().size() == 6U);

    fake->inject_can_rx(0x123U, d1, 300U);
    CHECK(dev->read_can(rx, count, 200U).ok());
    CHECK(count == 1U);
    if (count == 1U) {
        CHECK(rx[0].can_id == 0x123U);
    }

    CHECK(dev->remove_filter(pass_all_id).ok());
    CHECK(fake->active_filters().size() == 5U);

    // Clear all filters via atk5 -1.
    CHECK(dev->clear_filters().ok());
    CHECK(fake->active_filters().empty());
    CHECK(!fake->protocol_violation());
}

void test_tx_blocking_and_async() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    // Blocking TX with PadTo8 (0x40).
    const std::array<std::uint8_t, 6> p1 = {0xA0, 0x0F, 0x8A, 0xFF, 0x32, 0xFF};
    CHECK(dev->write_can(0x740U, p1, 150U, openport2::TxFlags::PadTo8).ok());

    // Fire-and-forget TX (timeout_ms == 0, true DLC, no seq).
    const std::array<std::uint8_t, 3> p2 = {0x01, 0x02, 0x03};
    CHECK(dev->write_can(0x200U, p2, 0U, openport2::TxFlags::None).ok());

    // Sync barrier via VBATT so async write has definitely been processed by fake.
    std::uint32_t mv = 0U;
    CHECK(dev->read_vbatt_mv(mv).ok());

    const auto log = fake->tx_log();
    CHECK(log.size() == 2U);
    if (log.size() == 2U) {
        CHECK(log[0].can_id == 0x740U);
        CHECK(log[0].blocking);
        CHECK(log[0].tx_flags == 0x40U);
        CHECK(log[0].timeout_us == 150'000ULL);
        CHECK(log[0].payload.size() == 6U);

        CHECK(log[1].can_id == 0x200U);
        CHECK(!log[1].blocking);
        CHECK(log[1].tx_flags == 0x00U);
        CHECK(log[1].timeout_us == 50'000ULL);
        CHECK(log[1].payload.size() == 3U);
    }

    // Device error mapping on blocking TX.
    fake->set_next_error(9);
    const openport2::Status st_to = dev->write_can(0x740U, p1, 50U, openport2::TxFlags::None);
    CHECK(st_to.err == openport2::Err::Timeout);
    CHECK(st_to.device_code == 9);

    fake->set_next_error(7);
    const openport2::Status st_err = dev->write_can(0x740U, p1, 50U, openport2::TxFlags::None);
    CHECK(st_err.err == openport2::Err::ProtocolError);
    CHECK(st_err.device_code == 7);

    // Payload > 8 bytes rejected client-side.
    const std::array<std::uint8_t, 9> too_long{};
    const openport2::Status st_arg = dev->write_can(0x200U, too_long, 0U, openport2::TxFlags::None);
    CHECK(st_arg.err == openport2::Err::InvalidArgument);
    CHECK(!fake->protocol_violation());
}

void test_periodic_messages() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    const std::array<std::uint8_t, 7> c0 = {0x01, 0xC0, 0x00, 0x10, 0x00, 0x03, 0x01};
    std::uint32_t msg1 = 0U;
    std::uint32_t msg2 = 0U;
    CHECK(dev->start_periodic(0x200U, c0, 5U, openport2::TxFlags::PadTo8, msg1).ok());
    CHECK(dev->start_periodic(0x201U, c0, 20U, openport2::TxFlags::None, msg2).ok());
    CHECK(msg1 != msg2);

    const auto active = fake->active_periodics();
    CHECK(active.size() == 2U);
    if (active.size() == 2U) {
        CHECK(active[0].can_id == 0x200U);
        CHECK(active[0].interval_us == 5'000ULL);
        CHECK(active[0].tx_flags == 0x40U);
        CHECK(active[1].can_id == 0x201U);
        CHECK(active[1].interval_us == 20'000ULL);
        CHECK(active[1].tx_flags == 0x00U);
    }

    dev->stop_periodic(msg1);
    CHECK(fake->active_periodics().size() == 1U);

    CHECK(dev->clear_periodic().ok());
    CHECK(fake->active_periodics().empty());
    CHECK(!fake->protocol_violation());
}

void test_interleaved_rx_vbatt_and_fragmentation() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    fake->set_vbatt_mv(12780U);
    fake->set_max_read_chunk(7U); // Heavy USB fragmentation.

    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    // Stream 64 frames concurrently while reading VBATT multiple times.
    std::thread producer([&] {
        for (std::uint32_t i = 0U; i < 64U; ++i) {
            const std::array<std::uint8_t, 4> payload = {
                static_cast<std::uint8_t>(i & 0xFFU),
                static_cast<std::uint8_t>('\r'),
                static_cast<std::uint8_t>('\n'),
                0x5AU};
            fake->inject_can_rx(0x6B0U, payload, 1000U + i * 10U, 0x00U);
            // Interleave a suppressed frame every 8th frame (must never reach caller).
            if ((i % 8U) == 0U) {
                fake->inject_can_rx(0x7FFU, payload, 1000U + i, openport2::wire::kAr5FlagSuppress);
            }
        }
    });

    for (int k = 0; k < 5; ++k) {
        std::uint32_t mv = 0U;
        CHECK(dev->read_vbatt_mv(mv).ok());
        CHECK(mv == 12780U);
    }

    producer.join();

    // Drain all 64 real frames in order.
    std::vector<openport2::RxFrame> received;
    std::array<openport2::RxFrame, 16> batch{};
    while (received.size() < 64U) {
        std::size_t n = 0U;
        CHECK(dev->read_can(batch, n, 500U).ok());
        if (n == 0U) {
            break;
        }
        for (std::size_t i = 0U; i < n; ++i) {
            received.push_back(batch[i]);
        }
    }

    CHECK(received.size() == 64U);
    for (std::size_t i = 0U; i < received.size(); ++i) {
        CHECK(received[i].can_id == 0x6B0U);
        CHECK(received[i].data[0] == static_cast<std::uint8_t>(i));
    }

    // Verify extended (0x02) and TX echo (0x20) flags propagate intact through Device::read_can.
    {
        const std::array<std::uint8_t, 2> ext_data = {0xCA, 0xFE};
        fake->inject_can_rx(0x18DAF110U, ext_data, 5000U, openport2::wire::kAr5FlagExtendedId);
        fake->inject_can_rx(0x200U, ext_data, 5001U, openport2::wire::kAr5FlagTxEcho);
        std::vector<openport2::RxFrame> flagged;
        while (flagged.size() < 2U) {
            std::size_t n = 0U;
            CHECK(dev->read_can(batch, n, 200U).ok());
            if (n == 0U) {
                break;
            }
            for (std::size_t i = 0U; i < n; ++i) {
                flagged.push_back(batch[i]);
            }
        }
        CHECK(flagged.size() == 2U);
        if (flagged.size() == 2U) {
            CHECK(flagged[0].can_id == 0x18DAF110U && flagged[0].is_extended && !flagged[0].is_tx_echo);
            CHECK(flagged[1].can_id == 0x200U && !flagged[1].is_extended && flagged[1].is_tx_echo);
        }
    }

    // Quiet timeout returns Ok with count == 0.
    std::size_t quiet_count = 99U;
    CHECK(dev->read_can(batch, quiet_count, 20U).ok());
    CHECK(quiet_count == 0U);

    // clear_rx drains buffered frames without sending any wire command.
    const std::size_t cmds_before = fake->command_history().size();
    const std::array<std::uint8_t, 1> b = {0x42};
    fake->inject_can_rx(0x300U, b, 999U);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    dev->clear_rx();
    CHECK(fake->command_history().size() == cmds_before);
    CHECK(dev->read_can(batch, quiet_count, 0U).ok());
    CHECK(quiet_count == 0U);
    CHECK(!fake->protocol_violation());
}

void test_cv_immediate_wakeup() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    std::thread injector([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const std::array<std::uint8_t, 2> d = {0x12, 0x34};
        fake->inject_can_rx(0x6B0U, d, 12345U);
    });

    const auto t0 = std::chrono::steady_clock::now();
    std::array<openport2::RxFrame, 4> rx{};
    std::size_t count = 0U;
    CHECK(dev->read_can(rx, count, 2000U).ok());
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    injector.join();

    CHECK(count == 1U);
    CHECK(elapsed_ms < 500);
}

void test_unplug_wakes_read_and_command() {
    // 1. Unplug while read_can is blocked.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
        if (!dev) {
            return;
        }

        std::thread unplugger([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            fake->simulate_unplug();
        });

        std::array<openport2::RxFrame, 4> rx{};
        std::size_t count = 0U;
        const auto t0 = std::chrono::steady_clock::now();
        const openport2::Status st = dev->read_can(rx, count, 2000U);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        unplugger.join();

        CHECK(st.err == openport2::Err::Disconnected);
        CHECK(count == 0U);
        CHECK(elapsed_ms < 500);

        // Subsequent commands immediately report Disconnected.
        std::uint32_t mv = 0U;
        CHECK(dev->read_vbatt_mv(mv).err == openport2::Err::Disconnected);
        dev->close();
    }

    // 2. Unplug while waiting for a command reply.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
        if (!dev) {
            return;
        }

        fake->set_drop_next_reply(true);
        std::thread unplugger([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            fake->simulate_unplug();
        });

        std::uint32_t mv = 0U;
        const openport2::Status st = dev->read_vbatt_mv(mv);
        unplugger.join();
        CHECK(st.err == openport2::Err::Disconnected);
    }
}

void test_command_timeout() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    fake->set_drop_next_reply(true);
    const std::array<std::uint8_t, 2> d = {0x01, 0x02};
    const openport2::Status st = dev->write_can(0x740U, d, 30U, openport2::TxFlags::None);
    CHECK(st.err == openport2::Err::Timeout);
}

void test_open_failure_cleans_up() {
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    fake->set_next_error(8); // Fail ata right after ati.

    std::unique_ptr<openport2::Device> dev;
    const openport2::Status st =
        openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev);
    CHECK(st.err == openport2::Err::Disconnected);
    CHECK(st.device_code == 8);
    CHECK(dev == nullptr);
}

void test_platform_probe_and_open() {
    const openport2::ProbeResult res = openport2::probe();
    if (res.endpoints.empty()) {
        CHECK(res.summary == openport2::ProbeSummary::NotFound);
    }

    std::unique_ptr<openport2::Device> dev;
    const openport2::Status st =
        openport2::Device::open(dev, 500'000U, "nonexistent-openport2-endpoint");
    CHECK(st.err == openport2::Err::NotFound);
    CHECK(dev == nullptr);
}

void test_demuxer_resync_end_to_end() {
    // B02 end-to-end through Device.
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    fake->set_vbatt_mv(12450U);

    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    const std::array<std::uint8_t, 1> stray = {0xFFU};
    fake->inject_raw_bytes(stray);
    const std::array<std::uint8_t, 1> payload = {0x42U};
    for (std::uint32_t i = 0U; i < 50U; ++i) {
        fake->inject_can_rx(0x300U, payload, 0x01010101U + i, 0x00U);
    }

    std::uint32_t mv = 0U;
    CHECK(dev->read_vbatt_mv(mv).ok());
    CHECK(mv == 12450U);

    std::array<openport2::RxFrame, 64> rx_buf{};
    std::size_t rx_count = 0U;
    CHECK(dev->read_can(rx_buf, rx_count, 200U).ok());
    CHECK(rx_count == 50U);
    dev->close();
}

void test_unsequenced_error_does_not_hijack_sequenced_cmd() {
    // B04: Unsequenced "are 9\r\n" from prior async write_can(timeout=0) must not hijack start_periodic().
    class AsyncErrorInjectPipe final : public openport2::detail::BytePipe {
    public:
        AsyncErrorInjectPipe(
            std::shared_ptr<openport2::test::FakeOpenPortDevice> fake,
            std::unique_ptr<openport2::detail::BytePipe> inner)
            : fake_(std::move(fake)), inner_(std::move(inner)) {}

        openport2::Status write_all(std::span<const std::uint8_t> data) override {
            const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
            if (text.starts_with("atm5 ")) {
                const std::string_view unseq_err = "are 9\r\n";
                fake_->inject_raw_bytes(std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t*>(unseq_err.data()),
                    unseq_err.size()));
            }
            return inner_->write_all(data);
        }

        openport2::detail::PipeReadResult read_some(
            std::span<std::uint8_t> buffer,
            std::uint32_t timeout_ms) override {
            return inner_->read_some(buffer, timeout_ms);
        }

        void close() noexcept override { inner_->close(); }

    private:
        std::shared_ptr<openport2::test::FakeOpenPortDevice> fake_;
        std::unique_ptr<openport2::detail::BytePipe> inner_;
    };

    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    auto pipe = std::make_unique<AsyncErrorInjectPipe>(fake, fake->make_pipe());

    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    const std::array<std::uint8_t, 2> payload = {0x11, 0x22};
    CHECK(dev->write_can(0x200U, payload, 0U, openport2::TxFlags::None).ok());

    std::uint32_t msg_id = 0U;
    const openport2::Status st =
        dev->start_periodic(0x300U, payload, 10U, openport2::TxFlags::None, msg_id);
    CHECK(st.ok());
    CHECK(msg_id > 0U);
    CHECK(fake->active_periodics().size() == 1U);
    dev->close();
}

void test_shutdown_blocks_concurrent_commands_after_atz() {
    // B05: No concurrent write_can() may slip between cmd_mutex_ unlock and closed_=true in shutdown().
    struct GateState {
        std::mutex m;
        std::condition_variable cv;
        bool atz_seen = false;
        bool release_atz = false;
        bool cmd_after_atz = false;
    };

    class AtzGatePipe final : public openport2::detail::BytePipe {
    public:
        AtzGatePipe(
            std::unique_ptr<openport2::detail::BytePipe> inner,
            std::shared_ptr<GateState> gate)
            : inner_(std::move(inner)), gate_(std::move(gate)) {}

        openport2::Status write_all(std::span<const std::uint8_t> data) override {
            const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
            if (text.starts_with("atz ")) {
                {
                    std::lock_guard<std::mutex> lk(gate_->m);
                    gate_->atz_seen = true;
                }
                gate_->cv.notify_all();
                std::unique_lock<std::mutex> lk(gate_->m);
                gate_->cv.wait(lk, [this] { return gate_->release_atz; });
            } else {
                std::lock_guard<std::mutex> lk(gate_->m);
                if (gate_->atz_seen) {
                    gate_->cmd_after_atz = true;
                }
            }
            return inner_->write_all(data);
        }

        openport2::detail::PipeReadResult read_some(
            std::span<std::uint8_t> buffer,
            std::uint32_t timeout_ms) override {
            return inner_->read_some(buffer, timeout_ms);
        }

        void close() noexcept override { inner_->close(); }

    private:
        std::unique_ptr<openport2::detail::BytePipe> inner_;
        std::shared_ptr<GateState> gate_;
    };

    for (int iter = 0; iter < 15; ++iter) {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        auto gate = std::make_shared<GateState>();
        auto pipe = std::make_unique<AtzGatePipe>(fake->make_pipe(), gate);

        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
        if (!dev) {
            return;
        }

        std::thread closer([&] { dev->close(); });

        {
            std::unique_lock<std::mutex> lk(gate->m);
            gate->cv.wait(lk, [&] { return gate->atz_seen; });
        }

        // Launch 3 writer threads that will block on cmd_mutex_ while closer is inside atz.
        std::atomic<int> writers_started{0};
        std::atomic<int> writers_succeeded{0};
        std::vector<std::thread> writers;
        writers.reserve(3U);
        for (int w = 0; w < 3; ++w) {
            writers.emplace_back([&] {
                writers_started.fetch_add(1, std::memory_order_release);
                const std::array<std::uint8_t, 2> d = {0xAA, 0xBB};
                const openport2::Status st = dev->write_can(0x200U, d, 0U, openport2::TxFlags::None);
                if (st.ok()) {
                    writers_succeeded.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        while (writers_started.load(std::memory_order_acquire) < 3) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        {
            std::lock_guard<std::mutex> lk(gate->m);
            gate->release_atz = true;
        }
        gate->cv.notify_all();

        closer.join();
        for (std::thread& t : writers) {
            t.join();
        }

        CHECK(!gate->cmd_after_atz);
        CHECK(writers_succeeded.load(std::memory_order_relaxed) == 0);
    }
}

void test_can_id_and_tx_flags_validation() {
    // B06: 11-bit CAN ID > 0x7FF without TxFlags::Can29Bit and unknown TxFlags bits must be rejected.
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    const std::array<std::uint8_t, 2> payload = {0x01, 0x02};
    std::uint32_t msg_id = 0U;

    CHECK(dev->write_can(0x800U, payload, 100U, openport2::TxFlags::None).err ==
          openport2::Err::InvalidArgument);
    CHECK(dev->write_can(0x18DAF110U, payload, 100U, openport2::TxFlags::None).err ==
          openport2::Err::InvalidArgument);
    CHECK(dev->write_can(0x20000000U, payload, 100U, openport2::TxFlags::Can29Bit).err ==
          openport2::Err::InvalidArgument);
    CHECK(dev->write_can(0x740U, payload, 100U, static_cast<openport2::TxFlags>(0xDEAD0000U)).err ==
          openport2::Err::InvalidArgument);

    CHECK(dev->start_periodic(0x18DAF110U, payload, 10U, openport2::TxFlags::None, msg_id).err ==
          openport2::Err::InvalidArgument);
    CHECK(dev->start_periodic(
                 0x740U,
                 payload,
                 10U,
                 static_cast<openport2::TxFlags>(0xDEAD0000U),
                 msg_id)
              .err == openport2::Err::InvalidArgument);
    CHECK(dev->start_periodic(0x20000000U, payload, 10U, openport2::TxFlags::Can29Bit, msg_id)
              .err == openport2::Err::InvalidArgument);

    // Nothing should have been emitted on wire.
    CHECK(fake->tx_log().empty());
    CHECK(fake->active_periodics().empty());

    // Valid max 11-bit and 29-bit calls must succeed.
    CHECK(dev->write_can(0x7FFU, payload, 100U, openport2::TxFlags::None).ok());
    CHECK(dev->write_can(0x18DAF110U, payload, 100U, openport2::TxFlags::Can29Bit).ok());
    CHECK(dev->start_periodic(
                 0x18DAF110U,
                 payload,
                 10U,
                 openport2::TxFlags::Can29Bit | openport2::TxFlags::PadTo8,
                 msg_id)
              .ok());
    CHECK(msg_id > 0U);
    dev->close();
}

void test_write_disconnect_stops_reader_thread() {
    // B07: write_all() disconnect must stop reader_thread_ and close pipe_ so read_can() never keeps succeeding.
    struct SharedControl {
        std::atomic<bool> fail_writes{false};
        std::atomic<bool> pipe_closed{false};
        openport2::Err fail_err = openport2::Err::Disconnected;
    };

    class WriteFailPipe final : public openport2::detail::BytePipe {
    public:
        WriteFailPipe(
            std::unique_ptr<openport2::detail::BytePipe> inner,
            std::shared_ptr<SharedControl> ctrl)
            : inner_(std::move(inner)), ctrl_(std::move(ctrl)) {}

        openport2::Status write_all(std::span<const std::uint8_t> data) override {
            if (ctrl_->fail_writes.load(std::memory_order_acquire)) {
                return openport2::Status::failure(ctrl_->fail_err, "Simulated write failure");
            }
            return inner_->write_all(data);
        }

        openport2::detail::PipeReadResult read_some(
            std::span<std::uint8_t> buffer,
            std::uint32_t timeout_ms) override {
            return inner_->read_some(buffer, timeout_ms);
        }

        void close() noexcept override {
            ctrl_->pipe_closed.store(true, std::memory_order_release);
            inner_->close();
        }

    private:
        std::unique_ptr<openport2::detail::BytePipe> inner_;
        std::shared_ptr<SharedControl> ctrl_;
    };

    // Part 1: Sequenced command write_all() fails with Err::Disconnected.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        auto ctrl = std::make_shared<SharedControl>();
        auto pipe = std::make_unique<WriteFailPipe>(fake->make_pipe(), ctrl);

        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
        if (!dev) {
            return;
        }

        ctrl->fail_writes.store(true, std::memory_order_release);
        std::uint32_t mv = 0U;
        CHECK(dev->read_vbatt_mv(mv).err == openport2::Err::Disconnected);
        CHECK(ctrl->pipe_closed.load(std::memory_order_acquire));

        dev->clear_rx();
        const std::array<std::uint8_t, 2> d = {0x11, 0x22};
        fake->inject_can_rx(0x6B0U, d, 100U);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        std::array<openport2::RxFrame, 4> rx{};
        std::size_t count = 0U;
        const openport2::Status rx_st = dev->read_can(rx, count, 100U);
        CHECK(rx_st.err == openport2::Err::Disconnected);
        CHECK(count == 0U);
        dev->close();
    }

    // Part 2: Async write_can(timeout=0) fails with Err::IoError -> preserves IoError and stops reader.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        auto ctrl = std::make_shared<SharedControl>();
        ctrl->fail_err = openport2::Err::IoError;
        auto pipe = std::make_unique<WriteFailPipe>(fake->make_pipe(), ctrl);

        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
        if (!dev) {
            return;
        }

        ctrl->fail_writes.store(true, std::memory_order_release);
        const std::array<std::uint8_t, 2> d = {0x33, 0x44};
        CHECK(dev->write_can(0x200U, d, 0U, openport2::TxFlags::None).err == openport2::Err::IoError);
        CHECK(ctrl->pipe_closed.load(std::memory_order_acquire));

        dev->clear_rx();
        fake->inject_can_rx(0x6B0U, d, 200U);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));

        std::array<openport2::RxFrame, 4> rx{};
        std::size_t count = 0U;
        CHECK(dev->read_can(rx, count, 100U).err == openport2::Err::IoError);
        CHECK(count == 0U);
        dev->close();
    }
}

void test_reader_preserves_io_error() {
    // B08: PipeReadStatus::IoError must surface as Err::IoError, not Err::Disconnected.
    struct IoErrControl {
        std::atomic<bool> trigger{false};
    };

    class IoErrReadPipe final : public openport2::detail::BytePipe {
    public:
        IoErrReadPipe(
            std::unique_ptr<openport2::detail::BytePipe> inner,
            std::shared_ptr<IoErrControl> ctrl)
            : inner_(std::move(inner)), ctrl_(std::move(ctrl)) {}

        openport2::Status write_all(std::span<const std::uint8_t> data) override {
            return inner_->write_all(data);
        }

        openport2::detail::PipeReadResult read_some(
            std::span<std::uint8_t> buffer,
            std::uint32_t timeout_ms) override {
            if (ctrl_->trigger.load(std::memory_order_acquire)) {
                return openport2::detail::PipeReadResult{
                    openport2::detail::PipeReadStatus::IoError,
                    0U,
                    "Simulated non-disconnect OS I/O error"};
            }
            return inner_->read_some(buffer, timeout_ms);
        }

        void close() noexcept override { inner_->close(); }

    private:
        std::unique_ptr<openport2::detail::BytePipe> inner_;
        std::shared_ptr<IoErrControl> ctrl_;
    };

    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    auto ctrl = std::make_shared<IoErrControl>();
    auto pipe = std::make_unique<IoErrReadPipe>(fake->make_pipe(), ctrl);

    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    ctrl->trigger.store(true, std::memory_order_release);

    std::array<openport2::RxFrame, 4> rx{};
    std::size_t count = 0U;
    const openport2::Status read_st = dev->read_can(rx, count, 500U);
    CHECK(read_st.err == openport2::Err::IoError);
    CHECK(count == 0U);

    std::uint32_t mv = 0U;
    CHECK(dev->read_vbatt_mv(mv).err == openport2::Err::IoError);

    // After explicit close(), status transitions to Err::Disconnected.
    dev->close();
    CHECK(dev->read_can(rx, count, 0U).err == openport2::Err::Disconnected);
}

void test_stale_sequenced_error_ignored_during_ati() {
    // B09: Leftover sequenced "are 9 42\r\n" must not hijack unsequenced ati during Device::open().
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    fake->set_firmware_version("1.17.4877");
    const std::string_view stale_err = "are 9 42\r\n";
    fake->inject_raw_bytes(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(stale_err.data()),
        stale_err.size()));

    std::unique_ptr<openport2::Device> dev;
    const openport2::Status st =
        openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev);
    CHECK(st.ok());
    if (dev) {
        CHECK(dev->firmware_version() == "1.17.4877");
        dev->close();
    }
}

void test_stale_pre_init_rx_frames_dropped() {
    // B10: Stale pre-ata CAN RX frames must be dropped during initialize().
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    const std::array<std::uint8_t, 3> stale_payload = {0xBA, 0xAD, 0xF0};
    fake->inject_can_rx(0x7FEU, stale_payload, 123U);
    fake->set_enforce_filters(true);

    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    std::array<openport2::RxFrame, 4> rx{};
    std::size_t count = 0U;
    CHECK(dev->read_can(rx, count, 20U).ok());
    CHECK(count == 0U);

    // Post-init frames after adding a filter must arrive normally.
    std::uint32_t filter_id = 0U;
    CHECK(dev->add_pass_filter(0U, 0U, filter_id).ok());
    const std::array<std::uint8_t, 2> fresh_payload = {0xCA, 0xFE};
    fake->inject_can_rx(0x123U, fresh_payload, 456U);
    CHECK(dev->read_can(rx, count, 200U).ok());
    CHECK(count == 1U);
    if (count == 1U) {
        CHECK(rx[0].can_id == 0x123U);
    }
    dev->close();
}

void test_rxframe_payload_clamps_dlc() {
    // B13: RxFrame::payload() must clamp dlc to data.size() (8) to prevent OOB span.
    auto frame = std::make_unique<openport2::RxFrame>();
    frame->data = {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U};
    frame->dlc = 64U;

    const auto sp = frame->payload();
    CHECK(sp.size() == 8U);
    std::uint32_t sum = 0U;
    for (const std::uint8_t b : sp) {
        sum += b;
    }
    CHECK(sum == 36U);

    frame->dlc = 255U;
    CHECK(frame->payload().size() == 8U);
}

void test_noexcept_and_reader_thread_exception_safety() {
    // B14, B15, B16: Exceptions from BytePipe must never call std::terminate().
    struct ThrowControl {
        std::atomic<bool> throw_write{false};
        std::atomic<bool> throw_read{false};
        std::atomic<bool> closed{false};
    };

    class ThrowingPipe final : public openport2::detail::BytePipe {
    public:
        ThrowingPipe(
            std::unique_ptr<openport2::detail::BytePipe> inner,
            std::shared_ptr<ThrowControl> ctrl)
            : inner_(std::move(inner)), ctrl_(std::move(ctrl)) {}

        openport2::Status write_all(std::span<const std::uint8_t> data) override {
            if (ctrl_->throw_write.load(std::memory_order_acquire)) {
                throw std::runtime_error("simulated write_all exception");
            }
            return inner_->write_all(data);
        }

        openport2::detail::PipeReadResult read_some(
            std::span<std::uint8_t> buffer,
            std::uint32_t timeout_ms) override {
            if (ctrl_->throw_read.load(std::memory_order_acquire)) {
                throw std::runtime_error("simulated read_some exception");
            }
            return inner_->read_some(buffer, timeout_ms);
        }

        void close() noexcept override {
            ctrl_->closed.store(true, std::memory_order_release);
            inner_->close();
        }

    private:
        std::unique_ptr<openport2::detail::BytePipe> inner_;
        std::shared_ptr<ThrowControl> ctrl_;
    };

    // B15: stop_periodic() noexcept swallows write_all exception and cleans up pending state.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        auto ctrl = std::make_shared<ThrowControl>();
        auto pipe = std::make_unique<ThrowingPipe>(fake->make_pipe(), ctrl);
        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
        if (dev) {
            ctrl->throw_write.store(true, std::memory_order_release);
            dev->stop_periodic(1U);
            ctrl->throw_write.store(false, std::memory_order_release);

            // Device remains usable after transient exception in stop_periodic().
            std::uint32_t mv = 0U;
            CHECK(dev->read_vbatt_mv(mv).ok());
            dev->close();
        }
    }

    // B14: close() noexcept swallows write_all exception and still closes pipe & joins reader.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        auto ctrl = std::make_shared<ThrowControl>();
        auto pipe = std::make_unique<ThrowingPipe>(fake->make_pipe(), ctrl);
        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
        if (dev) {
            ctrl->throw_write.store(true, std::memory_order_release);
            dev->close();
            CHECK(ctrl->closed.load(std::memory_order_acquire));
        }
    }

    // B16: reader_loop() catches read_some exception and marks device with Err::IoError.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        auto ctrl = std::make_shared<ThrowControl>();
        auto pipe = std::make_unique<ThrowingPipe>(fake->make_pipe(), ctrl);
        std::unique_ptr<openport2::Device> dev;
        CHECK(openport2::detail::open_with_pipe(std::move(pipe), "Fake", 500'000U, dev).ok());
        if (dev) {
            ctrl->throw_read.store(true, std::memory_order_release);
            std::array<openport2::RxFrame, 4> rx{};
            std::size_t count = 0U;
            const openport2::Status st = dev->read_can(rx, count, 1000U);
            CHECK(st.err == openport2::Err::IoError);
            CHECK(count == 0U);
            dev->close();
        }
    }
}

void test_read_can_after_close_returns_disconnected() {
    // B18: read_can() after explicit close() must immediately return Err::Disconnected even if frames were buffered.
    auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
    std::unique_ptr<openport2::Device> dev;
    CHECK(openport2::detail::open_with_pipe(fake->make_pipe(), "Fake", 500'000U, dev).ok());
    if (!dev) {
        return;
    }

    const std::array<std::uint8_t, 2> d = {0x11, 0x22};
    fake->inject_can_rx(0x300U, d, 555U);
    std::uint32_t mv = 0U;
    CHECK(dev->read_vbatt_mv(mv).ok()); // Sync barrier so reader_loop has queued the frame.

    dev->close();

    std::array<openport2::RxFrame, 4> rx{};
    std::size_t count = 99U;
    const openport2::Status st = dev->read_can(rx, count, 0U);
    CHECK(st.err == openport2::Err::Disconnected);
    CHECK(count == 0U);
}

void test_ati_retries_once_on_transient_failure() {
    // 1. First ati drops reply (timeout), second ati succeeds.
    {
        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        fake->set_firmware_version("1.16.4769");
        fake->set_drop_next_reply(true);

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_pipe(fake->make_pipe(), "Fake Retry", 500'000U, dev);
        CHECK(st.ok());
        if (dev) {
            CHECK(dev->firmware_version() == "1.16.4769");
            dev->close();
        }
    }

    // 2. First ati receives transient unsequenced error ("are 7\r\n"), second ati succeeds.
    {
        class FirstAtiErrPipe final : public openport2::detail::BytePipe {
        public:
            FirstAtiErrPipe(
                std::shared_ptr<openport2::test::FakeOpenPortDevice> fake,
                std::unique_ptr<openport2::detail::BytePipe> inner)
                : fake_(std::move(fake)), inner_(std::move(inner)) {}

            openport2::Status write_all(std::span<const std::uint8_t> data) override {
                const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
                if (text.find("ati") != std::string_view::npos && ati_count_++ == 0) {
                    const std::string_view err_reply = "are 7\r\n";
                    fake_->inject_raw_bytes(std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t*>(err_reply.data()),
                        err_reply.size()));
                    return openport2::Status::success();
                }
                return inner_->write_all(data);
            }

            openport2::detail::PipeReadResult read_some(
                std::span<std::uint8_t> buffer,
                std::uint32_t timeout_ms) override {
                return inner_->read_some(buffer, timeout_ms);
            }

            void close() noexcept override { inner_->close(); }

        private:
            std::shared_ptr<openport2::test::FakeOpenPortDevice> fake_;
            std::unique_ptr<openport2::detail::BytePipe> inner_;
            int ati_count_ = 0;
        };

        auto fake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        fake->set_firmware_version("1.17.4877");
        auto pipe = std::make_unique<FirstAtiErrPipe>(fake, fake->make_pipe());

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_pipe(std::move(pipe), "Fake Err Retry", 500'000U, dev);
        CHECK(st.ok());
        if (dev) {
            CHECK(dev->firmware_version() == "1.17.4877");
            dev->close();
        }
    }
}

void test_auto_open_falls_back_across_ready_candidates() {
    // 1. First ready candidate fails pipe open (IoError), second fails handshake (Disconnected),
    //    third succeeds -> auto-open skips the first two and opens the third.
    {
        auto bad_handshake = std::make_shared<openport2::test::FakeOpenPortDevice>();
        bad_handshake->set_next_error(8); // Fail ata immediately after ati.

        auto good = std::make_shared<openport2::test::FakeOpenPortDevice>();
        good->set_firmware_version("1.17.4877");

        std::vector<std::string> attempted;
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = []() {
            openport2::ProbeResult res;
            res.summary = openport2::ProbeSummary::Ready;
            res.endpoints.push_back(openport2::Endpoint{
                "blocked-ep", "Blocked", openport2::EndpointHealth::DriverBlocked, "blocked"});
            res.endpoints.push_back(openport2::Endpoint{
                "ep-1", "First Ready", openport2::EndpointHealth::Ready, {}});
            res.endpoints.push_back(openport2::Endpoint{
                "ep-2", "Second Ready", openport2::EndpointHealth::Ready, {}});
            res.endpoints.push_back(openport2::Endpoint{
                "ep-3", "Third Ready", openport2::EndpointHealth::Ready, {}});
            return res;
        };
        hooks.open_pipe = [&](std::string_view id,
                              std::unique_ptr<openport2::detail::BytePipe>& out_pipe,
                              std::string& out_label) -> openport2::Status {
            attempted.emplace_back(id);
            if (id == "ep-1") {
                return openport2::Status::failure(openport2::Err::IoError, "no bulk endpoints");
            }
            if (id == "ep-2") {
                out_pipe = bad_handshake->make_pipe();
                out_label = "Second Ready";
                return openport2::Status::success();
            }
            if (id == "ep-3") {
                out_pipe = good->make_pipe();
                out_label = "Third Ready";
                return openport2::Status::success();
            }
            return openport2::Status::failure(openport2::Err::NotFound, "unknown endpoint");
        };

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev);
        CHECK(st.ok());
        CHECK(dev != nullptr);
        CHECK(attempted.size() == 3U);
        if (dev) {
            CHECK(dev->label() == "Third Ready");
            CHECK(dev->firmware_version() == "1.17.4877");
            dev->close();
        }
    }

    // 2. When all ready candidates fail, preserve a non-NotFound error over NotFound.
    {
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = []() {
            openport2::ProbeResult res;
            res.summary = openport2::ProbeSummary::Ready;
            res.endpoints.push_back(openport2::Endpoint{
                "gone-ep", "Gone", openport2::EndpointHealth::Ready, {}});
            res.endpoints.push_back(openport2::Endpoint{
                "busy-ep", "Busy", openport2::EndpointHealth::Ready, {}});
            return res;
        };
        hooks.open_pipe = [](std::string_view id,
                             std::unique_ptr<openport2::detail::BytePipe>&,
                             std::string&) -> openport2::Status {
            if (id == "gone-ep") {
                return openport2::Status::failure(openport2::Err::NotFound, "disappeared");
            }
            return openport2::Status::failure(openport2::Err::Busy, "in use");
        };

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::Busy);
        CHECK(dev == nullptr);
    }

    // 3. When no ready candidates exist, return probe summary status with guidance.
    {
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = []() {
            openport2::ProbeResult res;
            res.summary = openport2::ProbeSummary::DriverBlocked;
            res.guidance = "Uninstall openport.sys";
            return res;
        };
        hooks.open_pipe = [](std::string_view,
                             std::unique_ptr<openport2::detail::BytePipe>&,
                             std::string&) -> openport2::Status {
            return openport2::Status::failure(openport2::Err::NotFound, "should not be called");
        };

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev);
        CHECK(st.err == openport2::Err::DriverBlocked);
        CHECK(st.guidance == "Uninstall openport.sys");
        CHECK(dev == nullptr);
    }
}

void test_open_cooperative_cancel_aborts_ati_and_skips_candidates() {
    struct SilentPipeState {
        std::mutex mu;
        std::condition_variable cv;
        bool closed = false;
    };

    class SilentPipe final : public openport2::detail::BytePipe {
    public:
        explicit SilentPipe(std::shared_ptr<SilentPipeState> state) : state_(std::move(state)) {}

        openport2::Status write_all(std::span<const std::uint8_t>) override {
            return openport2::Status::success();
        }

        openport2::detail::PipeReadResult read_some(
            std::span<std::uint8_t>,
            std::uint32_t timeout_ms) override {
            std::unique_lock<std::mutex> lock(state_->mu);
            if (state_->cv.wait_for(
                    lock,
                    std::chrono::milliseconds(timeout_ms),
                    [this] { return state_->closed; })) {
                return openport2::detail::PipeReadResult{
                    openport2::detail::PipeReadStatus::Disconnected,
                    0U,
                    "closed"};
            }
            return openport2::detail::PipeReadResult{
                openport2::detail::PipeReadStatus::Timeout,
                0U,
                {}};
        }

        void close() noexcept override {
            {
                std::lock_guard<std::mutex> lock(state_->mu);
                state_->closed = true;
            }
            state_->cv.notify_all();
        }

    private:
        std::shared_ptr<SilentPipeState> state_;
    };

    // 1. Cancel while blocked inside ati exits promptly and skips remaining candidates.
    {
        auto pipe_state = std::make_shared<SilentPipeState>();
        std::vector<std::string> attempted;
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = []() {
            openport2::ProbeResult res;
            res.summary = openport2::ProbeSummary::Ready;
            res.endpoints.push_back(
                openport2::Endpoint{"ep-1", "Silent 1", openport2::EndpointHealth::Ready, {}});
            res.endpoints.push_back(
                openport2::Endpoint{"ep-2", "Silent 2", openport2::EndpointHealth::Ready, {}});
            return res;
        };
        hooks.open_pipe = [&](std::string_view id,
                              std::unique_ptr<openport2::detail::BytePipe>& out_pipe,
                              std::string& out_label) -> openport2::Status {
            attempted.emplace_back(id);
            out_pipe = std::make_unique<SilentPipe>(pipe_state);
            out_label = std::string(id);
            return openport2::Status::success();
        };

        std::atomic<bool> cancel{false};
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            cancel.store(true, std::memory_order_release);
        });

        const auto t0 = std::chrono::steady_clock::now();
        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev, &cancel);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        canceller.join();

        CHECK(st.err == openport2::Err::Cancelled);
        CHECK(dev == nullptr);
        CHECK(attempted.size() == 1U);
        CHECK(elapsed_ms < 200);
        {
            std::lock_guard<std::mutex> lock(pipe_state->mu);
            CHECK(pipe_state->closed);
        }
    }

    // 2. Pre-set cancel flag skips probing and opening entirely.
    {
        int probe_calls = 0;
        int open_calls = 0;
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = [&]() {
            ++probe_calls;
            return openport2::ProbeResult{};
        };
        hooks.open_pipe = [&](std::string_view,
                              std::unique_ptr<openport2::detail::BytePipe>&,
                              std::string&) -> openport2::Status {
            ++open_calls;
            return openport2::Status::failure(openport2::Err::NotFound, "unused");
        };

        std::atomic<bool> cancel{true};
        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev, &cancel);
        CHECK(st.err == openport2::Err::Cancelled);
        CHECK(dev == nullptr);
        CHECK(probe_calls == 0);
        CHECK(open_calls == 0);
    }
}

void test_auto_open_preserves_non_ready_guidance_when_ready_disappears() {
    // Disappearing Ready endpoint + DriverBlocked + Busy -> DriverBlocked wins with its guidance.
    {
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = []() {
            openport2::ProbeResult res;
            res.summary = openport2::ProbeSummary::Ready;
            res.endpoints.push_back(
                openport2::Endpoint{"gone-ready", "COM5", openport2::EndpointHealth::Ready, {}});
            res.endpoints.push_back(openport2::Endpoint{
                "busy-ep", "Busy Ep", openport2::EndpointHealth::Busy, "Close other apps"});
            res.endpoints.push_back(openport2::Endpoint{
                "blocked-ep",
                "OpenPort Direct",
                openport2::EndpointHealth::DriverBlocked,
                "Switch OpenPort 2.0 to WinUSB"});
            return res;
        };
        hooks.open_pipe = [](std::string_view,
                             std::unique_ptr<openport2::detail::BytePipe>&,
                             std::string&) -> openport2::Status {
            return openport2::Status::failure(openport2::Err::NotFound, "disappeared");
        };

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev);
        CHECK(st.err == openport2::Err::DriverBlocked);
        CHECK(st.guidance == "Switch OpenPort 2.0 to WinUSB");
        CHECK(dev == nullptr);
    }

    // Disappearing Ready endpoint + PermissionDenied + Busy -> PermissionDenied wins.
    {
        openport2::detail::PlatformOpenHooks hooks;
        hooks.probe = []() {
            openport2::ProbeResult res;
            res.summary = openport2::ProbeSummary::Ready;
            res.endpoints.push_back(
                openport2::Endpoint{"gone-ready", "COM5", openport2::EndpointHealth::Ready, {}});
            res.endpoints.push_back(openport2::Endpoint{
                "busy-ep", "Busy Ep", openport2::EndpointHealth::Busy, "Close other apps"});
            res.endpoints.push_back(openport2::Endpoint{
                "perm-ep",
                "Perm Ep",
                openport2::EndpointHealth::PermissionDenied,
                "Check udev/permissions"});
            return res;
        };
        hooks.open_pipe = [](std::string_view,
                             std::unique_ptr<openport2::detail::BytePipe>&,
                             std::string&) -> openport2::Status {
            return openport2::Status::failure(openport2::Err::NotFound, "disappeared");
        };

        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st =
            openport2::detail::open_with_hooks(500'000U, {}, hooks, dev);
        CHECK(st.err == openport2::Err::PermissionDenied);
        CHECK(st.guidance == "Check udev/permissions");
        CHECK(dev == nullptr);
    }
}

} // namespace

int main() {
    test_open_close_lifecycle();
    test_filters_add_remove_clear();
    test_tx_blocking_and_async();
    test_periodic_messages();
    test_interleaved_rx_vbatt_and_fragmentation();
    test_cv_immediate_wakeup();
    test_unplug_wakes_read_and_command();
    test_command_timeout();
    test_open_failure_cleans_up();
    test_platform_probe_and_open();
    test_demuxer_resync_end_to_end();
    test_unsequenced_error_does_not_hijack_sequenced_cmd();
    test_shutdown_blocks_concurrent_commands_after_atz();
    test_can_id_and_tx_flags_validation();
    test_write_disconnect_stops_reader_thread();
    test_reader_preserves_io_error();
    test_stale_sequenced_error_ignored_during_ati();
    test_stale_pre_init_rx_frames_dropped();
    test_rxframe_payload_clamps_dlc();
    test_noexcept_and_reader_thread_exception_safety();
    test_read_can_after_close_returns_disconnected();
    test_ati_retries_once_on_transient_failure();
    test_auto_open_falls_back_across_ready_candidates();
    test_open_cooperative_cancel_aborts_ati_and_skips_candidates();
    test_auto_open_preserves_non_ready_guidance_when_ready_disappears();

    if (g_failures != 0) {
        std::cerr << "openport2_device_tests: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "openport2_device_tests: ALL PASSED\n";
    return 0;
}
