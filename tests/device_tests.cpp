#include "fake_openport_device.hpp"
#include "openport2/device.hpp"
#include "openport_wire.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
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

    if (g_failures != 0) {
        std::cerr << "openport2_device_tests: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "openport2_device_tests: ALL PASSED\n";
    return 0;
}
