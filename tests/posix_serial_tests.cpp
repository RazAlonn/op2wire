#include "openport2/device.hpp"
#include "posix_serial.hpp"
#include "posix_serial_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

#if defined(__linux__)
#include <filesystem>
#include <fstream>
#include <vector>
#endif

#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

namespace {

namespace ptest = openport2::detail::posix_test;

int g_failures = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL posix_serial_tests.cpp:" << line << ": " << expr << '\n';
        ++g_failures;
    }
}

#define CHECK(expr) check_impl((expr), #expr, __LINE__)

struct ScopedFd {
    int fd = -1;

    explicit ScopedFd(int f = -1) noexcept : fd(f) {}
    ~ScopedFd() { reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    void reset(int new_fd = -1) noexcept {
        if (fd >= 0) {
            const int rc = ::close(fd);
            (void)rc;
        }
        fd = new_fd;
    }
};

struct PtyPair {
    ScopedFd master;
    ScopedFd slave;
    std::string slave_path;
};

bool create_pty(PtyPair& out) {
    int m = -1;
    int s = -1;
    char name_buf[256]{};
    if (::openpty(&m, &s, name_buf, nullptr, nullptr) != 0) {
        return false;
    }
    out.master.reset(m);
    out.slave.reset(s);
    out.slave_path = name_buf;
    return !out.slave_path.empty();
}

void write_all_fd(int fd, std::string_view text) {
    std::size_t off = 0U;
    while (off < text.size()) {
        const ssize_t n = ::write(fd, text.data() + off, text.size() - off);
        if (n > 0) {
            off += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

void verify_not_locked(const std::string& slave_path) {
    ScopedFd probe(::open(slave_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK));
    CHECK(probe.fd >= 0);
    if (probe.fd >= 0) {
        const int flock_rc = ::flock(probe.fd, LOCK_EX | LOCK_NB);
        CHECK(flock_rc == 0);
        if (flock_rc == 0) {
            const int unlock_rc = ::flock(probe.fd, LOCK_UN);
            (void)unlock_rc;
        }
    }
}

// ============================================================================
// B01: VMIN=1, VTIME=0 for non-blocking POSIX TTY reads
// ============================================================================

void test_b01_idle_tty_read_times_out_not_eof() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    pty.slave.reset();

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto open_st = openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", pipe);
    CHECK(open_st.ok());
    CHECK(pipe != nullptr);
    if (!open_st.ok() || pipe == nullptr) {
        return;
    }

    // Idle read with 0ms timeout must return Timeout, not Disconnected/EOF.
    std::array<std::uint8_t, 64> buf{};
    const auto zero_res = pipe->read_some(buf, 0U);
    CHECK(zero_res.status == openport2::detail::PipeReadStatus::Timeout);
    CHECK(zero_res.bytes_read == 0U);

    // Idle read with 60ms timeout must poll and return Timeout (not 0ms EOF).
    const auto t0 = std::chrono::steady_clock::now();
    const auto timed_res = pipe->read_some(buf, 60U);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count();
    CHECK(timed_res.status == openport2::detail::PipeReadStatus::Timeout);
    CHECK(timed_res.bytes_read == 0U);
    CHECK(elapsed_ms >= 30);

    // Actual bytes written on master must arrive cleanly.
    write_all_fd(pty.master.fd, "OPENPORT_OK");
    std::string received;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (received.size() < 11U && std::chrono::steady_clock::now() < deadline) {
        const auto res = pipe->read_some(buf, 100U);
        if (res.status == openport2::detail::PipeReadStatus::Ok) {
            for (std::size_t i = 0U; i < res.bytes_read; ++i) {
                received.push_back(static_cast<char>(buf[i]));
            }
        } else if (res.status != openport2::detail::PipeReadStatus::Timeout) {
            break;
        }
    }
    CHECK(received == "OPENPORT_OK");

    // Closing master must still report real hangup/EOF as Disconnected.
    pty.master.reset();
    const auto eof_res = pipe->read_some(buf, 200U);
    CHECK(eof_res.status == openport2::detail::PipeReadStatus::Disconnected);

    pipe->close();
}

void test_b01_device_open_over_real_pty() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    pty.slave.reset();

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto open_st = openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", pipe);
    CHECK(open_st.ok());
    if (!open_st.ok()) {
        return;
    }

    // Minimal OpenPort 2.0 firmware responder running on the PTY master side.
    std::atomic<bool> stop_emu{false};
    std::thread emu([master_fd = pty.master.fd, &stop_emu]() {
        std::string line_buf;
        std::array<char, 256> chunk{};
        while (!stop_emu.load(std::memory_order_acquire)) {
            struct pollfd pfd{};
            pfd.fd = master_fd;
            pfd.events = POLLIN;
            const int rc = ::poll(&pfd, 1U, 20);
            if (rc <= 0) {
                continue;
            }
            if ((pfd.revents & POLLIN) == 0) {
                break;
            }
            const ssize_t n = ::read(master_fd, chunk.data(), chunk.size());
            if (n <= 0) {
                break;
            }
            line_buf.append(chunk.data(), static_cast<std::size_t>(n));
            for (;;) {
                const std::size_t nl = line_buf.find('\n');
                if (nl == std::string::npos) {
                    break;
                }
                std::string cmd = line_buf.substr(0U, nl);
                line_buf.erase(0U, nl + 1U);
                if (!cmd.empty() && cmd.back() == '\r') {
                    cmd.pop_back();
                }
                // Deliberately pause briefly so Device's reader_thread hits idle TTY polls.
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                if (cmd == "ati") {
                    write_all_fd(master_fd, "ari 1.17.4877\r\n");
                } else {
                    const std::size_t sp = cmd.rfind(' ');
                    const std::string seq = (sp != std::string::npos) ? cmd.substr(sp + 1U) : "";
                    if (!seq.empty()) {
                        write_all_fd(master_fd, "aro " + seq + "\r\n");
                    }
                }
            }
        }
    });

    std::unique_ptr<openport2::Device> dev;
    const auto dev_st = openport2::detail::open_with_pipe(
        std::move(pipe), "RealPTY", 500'000U, dev);
    CHECK(dev_st.ok());
    CHECK(dev != nullptr);
    if (dev != nullptr) {
        CHECK(dev->firmware_version() == "1.17.4877");
        dev->close();
    }

    stop_emu.store(true, std::memory_order_release);
    emu.join();
}

// ============================================================================
// B03: Exclusive flock() locking protects existing holder's termios & RX queue
// ============================================================================

void test_b03_flock_mutual_exclusion() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    pty.slave.reset();

    ScopedFd holder(::open(pty.slave_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK));
    CHECK(holder.fd >= 0);
    if (holder.fd < 0) {
        return;
    }
    CHECK(::flock(holder.fd, LOCK_EX | LOCK_NB) == 0);

    // Configure sentinel termios (B9600 + IXOFF) and queue sentinel RX bytes.
    struct termios holder_tio{};
    CHECK(::tcgetattr(holder.fd, &holder_tio) == 0);
    ::cfmakeraw(&holder_tio);
    holder_tio.c_iflag |= static_cast<tcflag_t>(IXOFF);
    CHECK(::cfsetispeed(&holder_tio, static_cast<speed_t>(B9600)) == 0);
    CHECK(::cfsetospeed(&holder_tio, static_cast<speed_t>(B9600)) == 0);
    CHECK(::tcsetattr(holder.fd, TCSANOW, &holder_tio) == 0);

    write_all_fd(pty.master.fd, "SENTINEL_RX");
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    // open_posix_serial_pipe() must fail with Err::Busy without touching termios or flushing RX.
    std::unique_ptr<openport2::detail::BytePipe> busy_pipe;
    const auto busy_st =
        openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", busy_pipe);
    CHECK(!busy_st.ok());
    CHECK(busy_st.err == openport2::Err::Busy);
    CHECK(busy_pipe == nullptr);

    struct termios after_tio{};
    CHECK(::tcgetattr(holder.fd, &after_tio) == 0);
    CHECK(::cfgetispeed(&after_tio) == static_cast<speed_t>(B9600));
    CHECK(::cfgetospeed(&after_tio) == static_cast<speed_t>(B9600));
    CHECK((after_tio.c_iflag & static_cast<tcflag_t>(IXOFF)) != 0U);

    std::array<char, 32> rx_buf{};
    const ssize_t n = ::read(holder.fd, rx_buf.data(), rx_buf.size());
    CHECK(n == 11);
    if (n == 11) {
        CHECK(std::string_view(rx_buf.data(), static_cast<std::size_t>(n)) == "SENTINEL_RX");
    }

    // Release holder and confirm mutual exclusion between two open_posix_serial_pipe calls.
    CHECK(::flock(holder.fd, LOCK_UN) == 0);
    holder.reset();

    std::unique_ptr<openport2::detail::BytePipe> pipe1;
    const auto st1 = openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", pipe1);
    CHECK(st1.ok());
    CHECK(pipe1 != nullptr);

    std::unique_ptr<openport2::detail::BytePipe> pipe2;
    const auto st2 = openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", pipe2);
    CHECK(!st2.ok());
    CHECK(st2.err == openport2::Err::Busy);
    CHECK(pipe2 == nullptr);

    // Closing pipe1 must release both TIOCEXCL and flock so pipe3 succeeds.
    if (pipe1 != nullptr) {
        pipe1->close();
    }
    std::unique_ptr<openport2::detail::BytePipe> pipe3;
    const auto st3 = openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", pipe3);
    CHECK(st3.ok());
    CHECK(pipe3 != nullptr);
    if (pipe3 != nullptr) {
        pipe3->close();
    }
}

// ============================================================================
// B11: Setup failure paths release TIOCEXCL and flock
// ============================================================================

int fail_pipe_emfile(int fds[2]) noexcept {
    (void)fds;
    errno = EMFILE;
    return -1;
}

int fail_tcsetattr_eio(int fd, int actions, const struct termios* tio) noexcept {
    (void)fd;
    (void)actions;
    (void)tio;
    errno = EIO;
    return -1;
}

void test_b11_setup_failure_clears_tiocexcl_and_flock() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    // Keep pty.slave open so the kernel tty_struct persists across close(fd).

    // Case 1: wakeup pipe() failure after flock + TIOCEXCL + tcsetattr.
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.pipe_fn = &fail_pipe_emfile;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }

    // Case 2: tcsetattr() failure after flock + TIOCEXCL.
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcsetattr_fn = &fail_tcsetattr_eio;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }
}

// ============================================================================
// B12: Clear IXON | IXOFF | IXANY software flow control
// ============================================================================

void test_b12_clears_software_flow_control() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }

    struct termios before{};
    CHECK(::tcgetattr(pty.slave.fd, &before) == 0);
    before.c_iflag |= static_cast<tcflag_t>(IXON | IXOFF | IXANY);
    CHECK(::tcsetattr(pty.slave.fd, TCSANOW, &before) == 0);

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = openport2::detail::open_posix_serial_pipe(pty.slave_path, "perm", pipe);
    CHECK(st.ok());
    CHECK(pipe != nullptr);

    struct termios after{};
    CHECK(::tcgetattr(pty.slave.fd, &after) == 0);
    CHECK((after.c_iflag & static_cast<tcflag_t>(IXON | IXOFF | IXANY)) == 0U);
    CHECK((after.c_lflag & static_cast<tcflag_t>(ICANON | ECHO | ISIG)) == 0U);
    CHECK(after.c_cc[VMIN] == 1U);
    CHECK(after.c_cc[VTIME] == 0U);
    CHECK(::cfgetispeed(&after) == static_cast<speed_t>(B115200));
    CHECK(::cfgetospeed(&after) == static_cast<speed_t>(B115200));

    if (pipe != nullptr) {
        pipe->close();
    }
}

// ============================================================================
// U05: Clamp poll() timeout to INT_MAX and loop if deadline not yet reached
// ============================================================================

struct U05State {
    int poll_calls = 0;
    int first_poll_timeout = 0;
    int second_poll_timeout = 0;
    int master_fd = -1;
};

U05State g_u05;

int u05_mock_poll(struct pollfd* fds, nfds_t nfds, int timeout_ms) noexcept {
    ++g_u05.poll_calls;
    if (g_u05.poll_calls == 1) {
        g_u05.first_poll_timeout = timeout_ms;
        // Return 0 (timeout) even though full UINT32_MAX deadline has NOT elapsed yet.
        return 0;
    }
    g_u05.second_poll_timeout = timeout_ms;
    // Inject data on master so read_some() finishes cleanly on the next iteration.
    if (g_u05.master_fd >= 0) {
        const char msg[2] = {'O', 'K'};
        const ssize_t ignored = ::write(g_u05.master_fd, msg, sizeof(msg));
        (void)ignored;
    }
    if (nfds >= 1U) {
        fds[0].revents = POLLIN;
    }
    return 1;
}

void test_u05_poll_timeout_clamped_to_int_max() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    pty.slave.reset();

    g_u05 = U05State{};
    g_u05.master_fd = pty.master.fd;

    ptest::PosixOps ops = ptest::default_posix_ops();
    ops.poll_fn = &u05_mock_poll;

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
    CHECK(st.ok());
    CHECK(pipe != nullptr);
    if (!st.ok() || pipe == nullptr) {
        return;
    }

    std::array<std::uint8_t, 16> buf{};
    const auto res = pipe->read_some(buf, std::numeric_limits<std::uint32_t>::max());

    CHECK(g_u05.poll_calls >= 2);
    CHECK(g_u05.first_poll_timeout == std::numeric_limits<int>::max());
    CHECK(g_u05.second_poll_timeout == std::numeric_limits<int>::max());
    CHECK(res.status == openport2::detail::PipeReadStatus::Ok);
    CHECK(res.bytes_read >= 1U);

    pipe->close();
}

// ============================================================================
// U06: Drain POLLIN before handling POLLHUP / POLLERR
// ============================================================================

struct U06State {
    int read_calls = 0;
    int poll_calls = 0;
    short poll_revents = 0;
};

U06State g_u06;

ssize_t u06_mock_read(int fd, void* buf, std::size_t count) noexcept {
    (void)fd;
    ++g_u06.read_calls;
    if (g_u06.read_calls == 1) {
        errno = EAGAIN;
        return -1;
    }
    if (g_u06.read_calls == 2) {
        constexpr std::string_view kPayload = "FINAL_BYTES";
        const std::size_t to_copy = count < kPayload.size() ? count : kPayload.size();
        std::memcpy(buf, kPayload.data(), to_copy);
        return static_cast<ssize_t>(to_copy);
    }
    return 0;
}

int u06_mock_poll(struct pollfd* fds, nfds_t nfds, int timeout_ms) noexcept {
    (void)timeout_ms;
    ++g_u06.poll_calls;
    if (nfds >= 1U) {
        fds[0].revents = g_u06.poll_revents;
    }
    if (nfds >= 2U) {
        fds[1].revents = 0;
    }
    return 1;
}

void run_u06_case(short revents) {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    pty.slave.reset();

    g_u06 = U06State{};
    g_u06.poll_revents = revents;

    ptest::PosixOps ops = ptest::default_posix_ops();
    ops.read_fn = &u06_mock_read;
    ops.poll_fn = &u06_mock_poll;

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
    CHECK(st.ok());
    CHECK(pipe != nullptr);
    if (!st.ok() || pipe == nullptr) {
        return;
    }

    std::array<std::uint8_t, 32> buf{};
    const auto first = pipe->read_some(buf, 500U);
    CHECK(g_u06.poll_calls == 1);
    CHECK(first.status == openport2::detail::PipeReadStatus::Ok);
    CHECK(first.bytes_read == 11U);
    if (first.bytes_read == 11U) {
        const std::string got(
            reinterpret_cast<const char*>(buf.data()), first.bytes_read);
        CHECK(got == "FINAL_BYTES");
    }

    // Subsequent read hits EOF -> Disconnected.
    const auto second = pipe->read_some(buf, 500U);
    CHECK(second.status == openport2::detail::PipeReadStatus::Disconnected);

    pipe->close();
}

void test_u06_pollin_drained_before_hup_and_err() {
    run_u06_case(static_cast<short>(POLLIN | POLLHUP));
    run_u06_case(static_cast<short>(POLLIN | POLLERR));
}

// ============================================================================
// U07: Check cfset*speed() and verify tcsetattr() via tcgetattr()
// ============================================================================

int u07_fail_cfsetspeed(struct termios* tio, speed_t speed) noexcept {
    (void)tio;
    (void)speed;
    errno = EINVAL;
    return -1;
}

int u07_partial_tcsetattr_wrong_baud(int fd, int actions, const struct termios* tio) noexcept {
    struct termios modified = *tio;
    const int r1 = ::cfsetispeed(&modified, static_cast<speed_t>(B9600));
    const int r2 = ::cfsetospeed(&modified, static_cast<speed_t>(B9600));
    (void)r1;
    (void)r2;
    return ::tcsetattr(fd, actions, &modified);
}

int u07_partial_tcsetattr_ixoff_stuck(int fd, int actions, const struct termios* tio) noexcept {
    struct termios modified = *tio;
    modified.c_iflag |= static_cast<tcflag_t>(IXOFF);
    return ::tcsetattr(fd, actions, &modified);
}

int u07_partial_tcsetattr_vmin_zero(int fd, int actions, const struct termios* tio) noexcept {
    struct termios modified = *tio;
    modified.c_cc[VMIN] = 0U;
    return ::tcsetattr(fd, actions, &modified);
}

int u07_partial_tcsetattr_canonical_stuck(int fd, int actions, const struct termios* tio) noexcept {
    struct termios modified = *tio;
    modified.c_lflag |= static_cast<tcflag_t>(ICANON);
    return ::tcsetattr(fd, actions, &modified);
}

void test_u07_cfsetspeed_and_tcsetattr_verification() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    // Keep pty.slave open so we also verify TIOCEXCL & flock cleanup on every U07 failure.

    // 1. cfsetispeed failure
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.cfsetispeed_fn = &u07_fail_cfsetspeed;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }

    // 2. cfsetospeed failure
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.cfsetospeed_fn = &u07_fail_cfsetspeed;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }

    // 3. tcsetattr silently keeps B9600 instead of B115200
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcsetattr_fn = &u07_partial_tcsetattr_wrong_baud;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }

    // 4. tcsetattr silently leaves IXOFF set
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcsetattr_fn = &u07_partial_tcsetattr_ixoff_stuck;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }

    // 5. tcsetattr silently leaves VMIN=0
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcsetattr_fn = &u07_partial_tcsetattr_vmin_zero;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }

    // 6. tcsetattr silently leaves ICANON set
    {
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcsetattr_fn = &u07_partial_tcsetattr_canonical_stuck;
        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        verify_not_locked(pty.slave_path);
    }
}

// ============================================================================
// #15: Full raw 8N1 tcgetattr readback verification
// ============================================================================

struct Issue15State {
    int getattr_calls = 0;
    tcflag_t set_iflag = static_cast<tcflag_t>(0);
    tcflag_t set_oflag = static_cast<tcflag_t>(0);
    tcflag_t set_lflag = static_cast<tcflag_t>(0);
    tcflag_t set_cflag = static_cast<tcflag_t>(0);
    tcflag_t clear_cflag = static_cast<tcflag_t>(0);
};

Issue15State g_i15;

int i15_mock_tcgetattr(int fd, struct termios* tio) noexcept {
    const int rc = ::tcgetattr(fd, tio);
    if (rc != 0) {
        return rc;
    }
    ++g_i15.getattr_calls;
    if (g_i15.getattr_calls >= 2) {
        tio->c_iflag |= g_i15.set_iflag;
        tio->c_oflag |= g_i15.set_oflag;
        tio->c_lflag |= g_i15.set_lflag;
        tio->c_cflag &= ~g_i15.clear_cflag;
        tio->c_cflag |= g_i15.set_cflag;
    }
    return 0;
}

void run_i15_stuck_flag_case(
    const std::string& slave_path,
    tcflag_t set_iflag,
    tcflag_t set_oflag,
    tcflag_t set_lflag,
    tcflag_t set_cflag,
    tcflag_t clear_cflag) {
    g_i15 = Issue15State{};
    g_i15.set_iflag = set_iflag;
    g_i15.set_oflag = set_oflag;
    g_i15.set_lflag = set_lflag;
    g_i15.set_cflag = set_cflag;
    g_i15.clear_cflag = clear_cflag;

    ptest::PosixOps ops = ptest::default_posix_ops();
    ops.tcgetattr_fn = &i15_mock_tcgetattr;

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    const auto st = ptest::open_posix_serial_pipe_with_ops(slave_path, "perm", ops, pipe);
    CHECK(!st.ok());
    CHECK(st.err == openport2::Err::IoError);
    CHECK(pipe == nullptr);
    verify_not_locked(slave_path);
}

void test_issue15_tcgetattr_readback_verifies_full_raw_8n1() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }

    const tcflag_t kZero = static_cast<tcflag_t>(0);
    // Input flags: ISTRIP, ICRNL, INLCR, IGNCR
    run_i15_stuck_flag_case(
        pty.slave_path, static_cast<tcflag_t>(ISTRIP), kZero, kZero, kZero, kZero);
    run_i15_stuck_flag_case(
        pty.slave_path, static_cast<tcflag_t>(ICRNL), kZero, kZero, kZero, kZero);
    run_i15_stuck_flag_case(
        pty.slave_path, static_cast<tcflag_t>(INLCR), kZero, kZero, kZero, kZero);
    run_i15_stuck_flag_case(
        pty.slave_path, static_cast<tcflag_t>(IGNCR), kZero, kZero, kZero, kZero);
    // Output flag: OPOST
    run_i15_stuck_flag_case(
        pty.slave_path, kZero, static_cast<tcflag_t>(OPOST), kZero, kZero, kZero);
    // Local flag: IEXTEN
    run_i15_stuck_flag_case(
        pty.slave_path, kZero, kZero, static_cast<tcflag_t>(IEXTEN), kZero, kZero);
    // Control flags: PARENB, CSTOPB, CS7 (!= CS8), missing CLOCAL, missing CREAD
    run_i15_stuck_flag_case(
        pty.slave_path, kZero, kZero, kZero, static_cast<tcflag_t>(PARENB), kZero);
    run_i15_stuck_flag_case(
        pty.slave_path, kZero, kZero, kZero, static_cast<tcflag_t>(CSTOPB), kZero);
    run_i15_stuck_flag_case(
        pty.slave_path,
        kZero,
        kZero,
        kZero,
        static_cast<tcflag_t>(CS7),
        static_cast<tcflag_t>(CSIZE));
    run_i15_stuck_flag_case(
        pty.slave_path, kZero, kZero, kZero, kZero, static_cast<tcflag_t>(CLOCAL));
    run_i15_stuck_flag_case(
        pty.slave_path, kZero, kZero, kZero, kZero, static_cast<tcflag_t>(CREAD));
}

// ============================================================================
// #16: tcflush retries on EINTR and maps errors cleanly
// ============================================================================

struct Issue16State {
    int flush_calls = 0;
    int eintr_count = 0;
    int fail_errno = 0;
};

Issue16State g_i16;

int i16_mock_tcflush(int fd, int queue_selector) noexcept {
    ++g_i16.flush_calls;
    if (g_i16.flush_calls <= g_i16.eintr_count) {
        errno = EINTR;
        return -1;
    }
    if (g_i16.fail_errno != 0) {
        errno = g_i16.fail_errno;
        return -1;
    }
    return ::tcflush(fd, queue_selector);
}

void test_issue16_tcflush_eintr_retry_and_error_mapping() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }

    // Case 1: tcflush returns EINTR once, retries, and succeeds.
    {
        g_i16 = Issue16State{};
        g_i16.eintr_count = 1;
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcflush_fn = &i16_mock_tcflush;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(st.ok());
        CHECK(pipe != nullptr);
        CHECK(g_i16.flush_calls == 2);
        if (pipe != nullptr) {
            pipe->close();
        }
        verify_not_locked(pty.slave_path);
    }

    // Case 2: tcflush fails with EIO -> Err::IoError and locks released.
    {
        g_i16 = Issue16State{};
        g_i16.fail_errno = EIO;
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcflush_fn = &i16_mock_tcflush;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::IoError);
        CHECK(pipe == nullptr);
        CHECK(g_i16.flush_calls == 1);
        verify_not_locked(pty.slave_path);
    }

    // Case 3: tcflush fails with ENODEV / ENOENT / ENXIO -> Err::NotFound and locks released.
    for (const int vanished_err : {ENODEV, ENOENT, ENXIO}) {
        g_i16 = Issue16State{};
        g_i16.fail_errno = vanished_err;
        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.tcflush_fn = &i16_mock_tcflush;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(!st.ok());
        CHECK(st.err == openport2::Err::NotFound);
        CHECK(pipe == nullptr);
        CHECK(g_i16.flush_calls == 1);
        verify_not_locked(pty.slave_path);
    }
}

// ============================================================================
// #17: RAII cleanup of serial fd, wake pipe fds, and locks on std::bad_alloc
// ============================================================================

struct Issue17State {
    int opened_serial_fd = -1;
    int wake_fds[2] = {-1, -1};
    int tio_nxcl_calls = 0;
    int flock_unlock_calls = 0;
    std::array<int, 16> closed_fds{};
    std::size_t closed_count = 0U;
};

Issue17State g_i17;

int i17_track_open(const char* path, int flags) noexcept {
    const int fd = ::open(path, flags);
    if (fd >= 0) {
        g_i17.opened_serial_fd = fd;
    }
    return fd;
}

int i17_track_pipe(int fds[2]) noexcept {
    const int rc = ::pipe(fds);
    if (rc == 0) {
        g_i17.wake_fds[0] = fds[0];
        g_i17.wake_fds[1] = fds[1];
    }
    return rc;
}

int i17_track_ioctl_void(int fd, unsigned long request) noexcept {
    if (request == static_cast<unsigned long>(TIOCNXCL) && fd == g_i17.opened_serial_fd) {
        ++g_i17.tio_nxcl_calls;
    }
    return ::ioctl(fd, request);
}

int i17_track_flock(int fd, int operation) noexcept {
    if (operation == LOCK_UN && fd == g_i17.opened_serial_fd) {
        ++g_i17.flock_unlock_calls;
    }
    return ::flock(fd, operation);
}

int i17_track_close(int fd) noexcept {
    if (g_i17.closed_count < g_i17.closed_fds.size()) {
        g_i17.closed_fds[g_i17.closed_count] = fd;
    }
    ++g_i17.closed_count;
    return ::close(fd);
}

std::unique_ptr<openport2::detail::BytePipe> i17_throw_bad_alloc(
    int fd,
    int wake_read_fd,
    int wake_write_fd,
    const ptest::PosixOps& ops) {
    (void)fd;
    (void)wake_read_fd;
    (void)wake_write_fd;
    (void)ops;
    throw std::bad_alloc();
}

void test_issue17_bad_alloc_releases_all_fds_and_locks() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }

    g_i17 = Issue17State{};
    ptest::PosixOps ops = ptest::default_posix_ops();
    ops.open_fn = &i17_track_open;
    ops.pipe_fn = &i17_track_pipe;
    ops.ioctl_void_fn = &i17_track_ioctl_void;
    ops.flock_fn = &i17_track_flock;
    ops.close_fn = &i17_track_close;
    ops.make_pipe_fn = &i17_throw_bad_alloc;

    std::unique_ptr<openport2::detail::BytePipe> pipe;
    bool caught_bad_alloc = false;
    try {
        const auto ignored =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        (void)ignored;
    } catch (const std::bad_alloc&) {
        caught_bad_alloc = true;
    }

    CHECK(caught_bad_alloc);
    CHECK(pipe == nullptr);
    CHECK(g_i17.opened_serial_fd >= 0);
    CHECK(g_i17.wake_fds[0] >= 0);
    CHECK(g_i17.wake_fds[1] >= 0);
    CHECK(g_i17.tio_nxcl_calls == 1);
    CHECK(g_i17.flock_unlock_calls == 1);
    CHECK(g_i17.closed_count == 3U);

    const auto was_closed = [](int fd) {
        const std::size_t limit = std::min(g_i17.closed_count, g_i17.closed_fds.size());
        return std::find(g_i17.closed_fds.begin(), g_i17.closed_fds.begin() + static_cast<std::ptrdiff_t>(limit), fd) !=
               g_i17.closed_fds.begin() + static_cast<std::ptrdiff_t>(limit);
    };
    CHECK(was_closed(g_i17.opened_serial_fd));
    CHECK(was_closed(g_i17.wake_fds[0]));
    CHECK(was_closed(g_i17.wake_fds[1]));

    for (const int fd : {g_i17.opened_serial_fd, g_i17.wake_fds[0], g_i17.wake_fds[1]}) {
        errno = 0;
        const int rc = ::fcntl(fd, F_GETFD);
        CHECK(rc == -1 && errno == EBADF);
    }

    verify_not_locked(pty.slave_path);
}

// ============================================================================
// #25: EINTR past deadline returns Timeout without extra read()/write()
// ============================================================================

struct Issue25State {
    int read_calls = 0;
    int write_calls = 0;
    int poll_calls = 0;
    int sleep_ms_on_poll = 0;
    int sleep_ms_on_io = 0;
    bool io_returns_eintr = false;
};

Issue25State g_i25;

ssize_t i25_mock_read(int fd, void* buf, std::size_t count) noexcept {
    (void)fd;
    ++g_i25.read_calls;
    if (g_i25.read_calls == 1) {
        if (g_i25.io_returns_eintr) {
            if (g_i25.sleep_ms_on_io > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(g_i25.sleep_ms_on_io));
            }
            errno = EINTR;
            return -1;
        }
        errno = EAGAIN;
        return -1;
    }
    constexpr std::string_view kLate = "LATE";
    const std::size_t to_copy = count < kLate.size() ? count : kLate.size();
    std::memcpy(buf, kLate.data(), to_copy);
    return static_cast<ssize_t>(to_copy);
}

ssize_t i25_mock_write(int fd, const void* buf, std::size_t count) noexcept {
    (void)fd;
    (void)buf;
    ++g_i25.write_calls;
    if (g_i25.write_calls == 1) {
        if (g_i25.io_returns_eintr) {
            if (g_i25.sleep_ms_on_io > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(g_i25.sleep_ms_on_io));
            }
            errno = EINTR;
            return -1;
        }
        errno = EAGAIN;
        return -1;
    }
    return static_cast<ssize_t>(count);
}

int i25_mock_poll(struct pollfd* fds, nfds_t nfds, int timeout_ms) noexcept {
    (void)fds;
    (void)nfds;
    (void)timeout_ms;
    ++g_i25.poll_calls;
    if (g_i25.sleep_ms_on_poll > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(g_i25.sleep_ms_on_poll));
    }
    errno = EINTR;
    return -1;
}

void test_issue25_eintr_after_deadline_returns_timeout_without_retry() {
    PtyPair pty;
    CHECK(create_pty(pty));
    if (pty.slave_path.empty()) {
        return;
    }
    pty.slave.reset();

    // Case 1: read_some() poll() returns EINTR after deadline -> no second read().
    {
        g_i25 = Issue25State{};
        g_i25.sleep_ms_on_poll = 35;

        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.read_fn = &i25_mock_read;
        ops.poll_fn = &i25_mock_poll;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(st.ok());
        CHECK(pipe != nullptr);
        if (st.ok() && pipe != nullptr) {
            std::array<std::uint8_t, 16> buf{};
            const auto res = pipe->read_some(buf, 15U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(res.bytes_read == 0U);
            CHECK(g_i25.read_calls == 1);
            CHECK(g_i25.poll_calls == 1);
            pipe->close();
        }
    }

    // Case 2: read_some() read() returns EINTR after deadline -> no second read().
    {
        g_i25 = Issue25State{};
        g_i25.io_returns_eintr = true;
        g_i25.sleep_ms_on_io = 30;

        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.read_fn = &i25_mock_read;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(st.ok());
        CHECK(pipe != nullptr);
        if (st.ok() && pipe != nullptr) {
            std::array<std::uint8_t, 16> buf{};
            const auto res = pipe->read_some(buf, 15U);
            CHECK(res.status == openport2::detail::PipeReadStatus::Timeout);
            CHECK(res.bytes_read == 0U);
            CHECK(g_i25.read_calls == 1);
            pipe->close();
        }
    }

    // Case 3: write_all() poll() returns EINTR after deadline -> no second write().
    {
        g_i25 = Issue25State{};
        g_i25.sleep_ms_on_poll = 35;

        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.write_fn = &i25_mock_write;
        ops.poll_fn = &i25_mock_poll;
        ops.write_timeout_ms = 15;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(st.ok());
        CHECK(pipe != nullptr);
        if (st.ok() && pipe != nullptr) {
            const std::array<std::uint8_t, 4> payload{
                static_cast<std::uint8_t>('a'),
                static_cast<std::uint8_t>('t'),
                static_cast<std::uint8_t>('i'),
                static_cast<std::uint8_t>('\n')};
            const auto wr = pipe->write_all(payload);
            CHECK(!wr.ok());
            CHECK(wr.err == openport2::Err::Timeout);
            CHECK(g_i25.write_calls == 1);
            CHECK(g_i25.poll_calls == 1);
            pipe->close();
        }
    }

    // Case 4: write_all() write() returns EINTR after deadline -> no second write().
    {
        g_i25 = Issue25State{};
        g_i25.io_returns_eintr = true;
        g_i25.sleep_ms_on_io = 30;

        ptest::PosixOps ops = ptest::default_posix_ops();
        ops.write_fn = &i25_mock_write;
        ops.write_timeout_ms = 15;

        std::unique_ptr<openport2::detail::BytePipe> pipe;
        const auto st =
            ptest::open_posix_serial_pipe_with_ops(pty.slave_path, "perm", ops, pipe);
        CHECK(st.ok());
        CHECK(pipe != nullptr);
        if (st.ok() && pipe != nullptr) {
            const std::array<std::uint8_t, 4> payload{
                static_cast<std::uint8_t>('a'),
                static_cast<std::uint8_t>('t'),
                static_cast<std::uint8_t>('i'),
                static_cast<std::uint8_t>('\n')};
            const auto wr = pipe->write_all(payload);
            CHECK(!wr.ok());
            CHECK(wr.err == openport2::Err::Timeout);
            CHECK(g_i25.write_calls == 1);
            pipe->close();
        }
    }
}

#if defined(__linux__)
// ============================================================================
// #26, #27, #28: Linux discovery PID guidance + vanished / EIO node skipping
// ============================================================================

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(std::filesystem::path p) : path(std::move(p)) {}
    ~ScopedTempDir() {
        if (!path.empty()) {
            std::error_code ec;
            const auto removed = std::filesystem::remove_all(path, ec);
            (void)removed;
        }
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

bool write_text_file(const std::filesystem::path& path, std::string_view content) {
    std::error_code ec;
    const bool created = std::filesystem::create_directories(path.parent_path(), ec);
    (void)created;
    if (ec) {
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return out.good();
}

struct LinuxAccessRule {
    std::string path_suffix;
    int err = 0;
};

struct LinuxDiscState {
    std::vector<LinuxAccessRule> rules;
};

LinuxDiscState g_linux_disc;

int linux_disc_mock_access(const char* path, int mode) noexcept {
    (void)mode;
    const std::string_view p = path != nullptr ? std::string_view(path) : std::string_view{};
    for (const auto& rule : g_linux_disc.rules) {
        if (p.ends_with(rule.path_suffix)) {
            if (rule.err == 0) {
                return 0;
            }
            errno = rule.err;
            return -1;
        }
    }
    return 0;
}

void test_linux_discovery_pid_guidance_and_access_errors() {
    static std::atomic<int> dir_seq{0};
    const int seq = dir_seq.fetch_add(1, std::memory_order_relaxed);
    const std::filesystem::path root =
        std::filesystem::path("/tmp") /
        ("openport2_linux_disc_" + std::to_string(static_cast<long>(::getpid())) + "_" +
         std::to_string(seq));
    ScopedTempDir guard(root);

    const std::filesystem::path sys_tty = root / "sys_class_tty";
    const std::filesystem::path dev_dir = root / "dev";

    auto add_fake_node = [&](std::string_view tty_name, std::string_view vid, std::string_view pid) {
        const std::filesystem::path dev_sys = sys_tty / tty_name / "device";
        CHECK(write_text_file(dev_sys / "idVendor", std::string(vid) + "\n"));
        CHECK(write_text_file(dev_sys / "idProduct", std::string(pid) + "\n"));
        CHECK(write_text_file(dev_dir / tty_name, ""));
    };

    add_fake_node("ttyACM0", "0403", "CC4C");
    add_fake_node("ttyACM1", "0403", "cc4d");
    add_fake_node("ttyACM2", "0403", "cc4d");
    add_fake_node("ttyACM3", "0403", "cc4d");
    add_fake_node("ttyACM4", "1234", "5678");

    openport2::detail::linux_test::DiscoveryOps ops;
    ops.sys_tty_dir = sys_tty.string();
    ops.dev_dir = dev_dir.string();
    ops.access_fn = &linux_disc_mock_access;

    // #26: cc4c vs cc4d permission guidance uses the matched PID.
    {
        g_linux_disc.rules = {
            {"/ttyACM0", EACCES},
            {"/ttyACM1", EPERM},
            {"/ttyACM2", ENOENT},
            {"/ttyACM3", EIO},
        };
        const auto res = openport2::detail::linux_test::probe_with_ops(ops);
        CHECK(res.summary == openport2::ProbeSummary::PermissionDenied);
        CHECK(res.endpoints.size() == 2U);
        if (res.endpoints.size() == 2U) {
            CHECK(res.endpoints[0].health == openport2::EndpointHealth::PermissionDenied);
            CHECK(res.endpoints[0].guidance.find("0403:cc4c") != std::string::npos);
            CHECK(res.endpoints[0].guidance.find("0403:cc4d") == std::string::npos);
            CHECK(res.endpoints[1].health == openport2::EndpointHealth::PermissionDenied);
            CHECK(res.endpoints[1].guidance.find("0403:cc4d") != std::string::npos);
            CHECK(res.endpoints[1].guidance.find("0403:cc4c") == std::string::npos);
        }
        CHECK(res.guidance.find("0403:cc4c") != std::string::npos);
    }

    // #27 & #28: ENOENT, ENODEV, ENXIO, and EIO are skipped and never reported as Ready.
    {
        g_linux_disc.rules = {
            {"/ttyACM0", ENOENT},
            {"/ttyACM1", ENODEV},
            {"/ttyACM2", ENXIO},
            {"/ttyACM3", EIO},
        };
        const auto res = openport2::detail::linux_test::probe_with_ops(ops);
        CHECK(res.summary == openport2::ProbeSummary::NotFound);
        CHECK(res.endpoints.empty());
    }

    // Mixed Ready + PermissionDenied + vanished + EIO returns only Ready and PermissionDenied.
    {
        g_linux_disc.rules = {
            {"/ttyACM0", 0},
            {"/ttyACM1", ENOENT},
            {"/ttyACM2", EIO},
            {"/ttyACM3", EACCES},
        };
        const auto res = openport2::detail::linux_test::probe_with_ops(ops);
        CHECK(res.summary == openport2::ProbeSummary::Ready);
        CHECK(res.endpoints.size() == 2U);
        if (res.endpoints.size() == 2U) {
            CHECK(res.endpoints[0].health == openport2::EndpointHealth::Ready);
            CHECK(res.endpoints[1].health == openport2::EndpointHealth::PermissionDenied);
            CHECK(res.endpoints[1].guidance.find("0403:cc4d") != std::string::npos);
        }
    }
}
#endif

} // namespace

int main() {
    test_b01_idle_tty_read_times_out_not_eof();
    test_b01_device_open_over_real_pty();
    test_b03_flock_mutual_exclusion();
    test_b11_setup_failure_clears_tiocexcl_and_flock();
    test_b12_clears_software_flow_control();
    test_u05_poll_timeout_clamped_to_int_max();
    test_u06_pollin_drained_before_hup_and_err();
    test_u07_cfsetspeed_and_tcsetattr_verification();
    test_issue15_tcgetattr_readback_verifies_full_raw_8n1();
    test_issue16_tcflush_eintr_retry_and_error_mapping();
    test_issue17_bad_alloc_releases_all_fds_and_locks();
    test_issue25_eintr_after_deadline_returns_timeout_without_retry();
#if defined(__linux__)
    test_linux_discovery_pid_guidance_and_access_errors();
#endif

    if (g_failures != 0) {
        std::cerr << "posix_serial_tests FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "posix_serial_tests PASSED\n";
    return 0;
}
