#include "posix_serial.hpp"
#include "posix_serial_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <utility>

namespace openport2::detail {

namespace {

constexpr int kWriteTimeoutMs = 2000;

[[nodiscard]] std::string format_errno(std::string_view prefix, int err_num) {
    return std::string(prefix) + ": " + std::strerror(err_num) + " (errno " +
           std::to_string(err_num) + ")";
}

[[nodiscard]] bool is_disconnect_errno(int err_num) noexcept {
    return err_num == EIO || err_num == ENXIO || err_num == ENODEV || err_num == EBADF ||
           err_num == EPIPE || err_num == ESHUTDOWN;
}

void set_cloexec_nonblock(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        const int rc = ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        (void)rc;
    }
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        const int rc = ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
        (void)rc;
    }
}

int default_open(const char* path, int flags) noexcept {
    return ::open(path, flags);
}

int default_close(int fd) noexcept {
    return ::close(fd);
}

ssize_t default_read(int fd, void* buf, std::size_t count) noexcept {
    return ::read(fd, buf, count);
}

ssize_t default_write(int fd, const void* buf, std::size_t count) noexcept {
    return ::write(fd, buf, count);
}

int default_poll(struct pollfd* fds, nfds_t nfds, int timeout_ms) noexcept {
    return ::poll(fds, nfds, timeout_ms);
}

int default_flock(int fd, int operation) noexcept {
    return ::flock(fd, operation);
}

int default_ioctl_void(int fd, unsigned long request) noexcept {
    return ::ioctl(fd, request);
}

int default_ioctl_int(int fd, unsigned long request, int* arg) noexcept {
    return ::ioctl(fd, request, arg);
}

int default_tcgetattr(int fd, struct termios* tio) noexcept {
    return ::tcgetattr(fd, tio);
}

int default_tcsetattr(int fd, int actions, const struct termios* tio) noexcept {
    return ::tcsetattr(fd, actions, tio);
}

int default_cfsetispeed(struct termios* tio, speed_t speed) noexcept {
    return ::cfsetispeed(tio, speed);
}

int default_cfsetospeed(struct termios* tio, speed_t speed) noexcept {
    return ::cfsetospeed(tio, speed);
}

int default_tcflush(int fd, int queue_selector) noexcept {
    return ::tcflush(fd, queue_selector);
}

int default_pipe(int fds[2]) noexcept {
    return ::pipe(fds);
}

class PosixSerialPipe final : public BytePipe {
public:
    PosixSerialPipe(
        int fd,
        int wake_read_fd,
        int wake_write_fd,
        const posix_test::PosixOps& ops) noexcept
        : ops_(ops), fd_(fd), wake_read_fd_(wake_read_fd), wake_write_fd_(wake_write_fd) {}

    ~PosixSerialPipe() override { close(); }

    PosixSerialPipe(const PosixSerialPipe&) = delete;
    PosixSerialPipe& operator=(const PosixSerialPipe&) = delete;
    PosixSerialPipe(PosixSerialPipe&&) = delete;
    PosixSerialPipe& operator=(PosixSerialPipe&&) = delete;

    [[nodiscard]] Status write_all(std::span<const std::uint8_t> data) override {
        if (data.empty()) {
            return Status::success();
        }

        const IoGuard io(*this);
        if (!io.active()) {
            return Status::failure(Err::Disconnected, "OpenPort 2.0 serial port is closed");
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kWriteTimeoutMs);
        std::size_t offset = 0U;

        while (offset < data.size()) {
            if (closed_.load(std::memory_order_acquire)) {
                return Status::failure(Err::Disconnected, "OpenPort 2.0 serial port closed");
            }

            const ssize_t written =
                ops_.write_fn(io.fd(), data.data() + offset, data.size() - offset);
            if (written > 0) {
                offset += static_cast<std::size_t>(written);
                continue;
            }
            if (written == 0) {
                return Status::failure(Err::IoError, "OpenPort 2.0 serial write returned zero");
            }

            const int err = errno;
            if (err == EINTR) {
                continue;
            }
            if (err == EAGAIN || err == EWOULDBLOCK) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    return Status::failure(Err::Timeout, "OpenPort 2.0 serial write timed out");
                }
                const auto rem_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                const int poll_ms = rem_ms > 0 ? static_cast<int>(rem_ms) : 1;

                struct pollfd fds[2]{};
                fds[0].fd = io.fd();
                fds[0].events = POLLOUT;
                fds[1].fd = io.wake_fd();
                fds[1].events = POLLIN;

                const int rc = ops_.poll_fn(fds, 2U, poll_ms);
                if (rc < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return Status::failure(
                        Err::IoError,
                        format_errno("OpenPort 2.0 serial write poll failed", errno));
                }
                if (rc == 0) {
                    return Status::failure(Err::Timeout, "OpenPort 2.0 serial write timed out");
                }
                if ((fds[1].revents & POLLIN) != 0) {
                    return Status::failure(Err::Disconnected, "OpenPort 2.0 serial port closed");
                }
                if ((fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    return Status::failure(
                        Err::Disconnected,
                        "OpenPort 2.0 serial device disconnected during write");
                }
                continue;
            }

            if (is_disconnect_errno(err)) {
                return Status::failure(
                    Err::Disconnected,
                    format_errno("OpenPort 2.0 serial write disconnected", err));
            }
            return Status::failure(
                Err::IoError,
                format_errno("OpenPort 2.0 serial write failed", err));
        }

        return Status::success();
    }

    [[nodiscard]] PipeReadResult read_some(
        std::span<std::uint8_t> buffer,
        std::uint32_t timeout_ms) override {
        if (buffer.empty()) {
            return PipeReadResult{PipeReadStatus::Ok, 0U, {}};
        }

        const IoGuard io(*this);
        if (!io.active()) {
            return PipeReadResult{
                PipeReadStatus::Disconnected,
                0U,
                "OpenPort 2.0 serial port is closed"};
        }

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

        for (;;) {
            if (closed_.load(std::memory_order_acquire)) {
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 serial port closed"};
            }

            const ssize_t n = ops_.read_fn(io.fd(), buffer.data(), buffer.size());
            if (n > 0) {
                return PipeReadResult{PipeReadStatus::Ok, static_cast<std::size_t>(n), {}};
            }
            if (n == 0) {
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 serial device reached EOF"};
            }

            const int err = errno;
            if (err == EINTR) {
                continue;
            }
            if (err != EAGAIN && err != EWOULDBLOCK) {
                if (is_disconnect_errno(err)) {
                    return PipeReadResult{
                        PipeReadStatus::Disconnected,
                        0U,
                        format_errno("OpenPort 2.0 serial read disconnected", err)};
                }
                return PipeReadResult{
                    PipeReadStatus::IoError,
                    0U,
                    format_errno("OpenPort 2.0 serial read failed", err)};
            }

            if (timeout_ms == 0U) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }

            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            const auto rem_ms = static_cast<std::int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            const int poll_ms = static_cast<int>(std::clamp<std::int64_t>(
                rem_ms,
                1,
                static_cast<std::int64_t>(std::numeric_limits<int>::max())));

            struct pollfd fds[2]{};
            fds[0].fd = io.fd();
            fds[0].events = POLLIN;
            fds[1].fd = io.wake_fd();
            fds[1].events = POLLIN;

            const int rc = ops_.poll_fn(fds, 2U, poll_ms);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return PipeReadResult{
                    PipeReadStatus::IoError,
                    0U,
                    format_errno("OpenPort 2.0 serial poll failed", errno)};
            }
            if (rc == 0) {
                if (std::chrono::steady_clock::now() < deadline) {
                    continue;
                }
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            if ((fds[1].revents & POLLIN) != 0) {
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 serial port closed"};
            }
            if ((fds[0].revents & POLLIN) != 0) {
                continue;
            }
            if ((fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 serial device disconnected"};
            }
        }
    }

    void close() noexcept override {
        std::unique_lock<std::mutex> lock(handle_mutex_);
        closed_.store(true, std::memory_order_release);
        if (wake_write_fd_ >= 0) {
            const std::uint8_t byte = 1U;
            const ssize_t ignored = ops_.write_fn(wake_write_fd_, &byte, sizeof(byte));
            (void)ignored;
        }
        io_done_cv_.wait(lock, [this] { return active_ops_ == 0U; });

        if (fd_ >= 0) {
            const int excl_rc = ops_.ioctl_void_fn(fd_, TIOCNXCL);
            (void)excl_rc;
            const int flock_rc = ops_.flock_fn(fd_, LOCK_UN);
            (void)flock_rc;
            const int close_rc = ops_.close_fn(fd_);
            (void)close_rc;
            fd_ = -1;
        }
        if (wake_read_fd_ >= 0) {
            const int close_rc = ops_.close_fn(wake_read_fd_);
            (void)close_rc;
            wake_read_fd_ = -1;
        }
        if (wake_write_fd_ >= 0) {
            const int close_rc = ops_.close_fn(wake_write_fd_);
            (void)close_rc;
            wake_write_fd_ = -1;
        }
    }

private:
    class IoGuard {
    public:
        explicit IoGuard(PosixSerialPipe& owner) : owner_(owner) {
            std::lock_guard<std::mutex> lock(owner_.handle_mutex_);
            if (!owner_.closed_.load(std::memory_order_acquire) && owner_.fd_ >= 0) {
                fd_ = owner_.fd_;
                wake_fd_ = owner_.wake_read_fd_;
                ++owner_.active_ops_;
            }
        }

        ~IoGuard() {
            if (fd_ >= 0) {
                std::lock_guard<std::mutex> lock(owner_.handle_mutex_);
                --owner_.active_ops_;
                if (owner_.active_ops_ == 0U) {
                    owner_.io_done_cv_.notify_all();
                }
            }
        }

        IoGuard(const IoGuard&) = delete;
        IoGuard& operator=(const IoGuard&) = delete;

        [[nodiscard]] bool active() const noexcept { return fd_ >= 0; }
        [[nodiscard]] int fd() const noexcept { return fd_; }
        [[nodiscard]] int wake_fd() const noexcept { return wake_fd_; }

    private:
        PosixSerialPipe& owner_;
        int fd_ = -1;
        int wake_fd_ = -1;
    };

    posix_test::PosixOps ops_;
    std::mutex handle_mutex_;
    std::condition_variable io_done_cv_;
    std::size_t active_ops_ = 0U;
    std::atomic<bool> closed_{false};

    int fd_ = -1;
    int wake_read_fd_ = -1;
    int wake_write_fd_ = -1;
};

} // namespace

namespace posix_test {

PosixOps default_posix_ops() noexcept {
    PosixOps ops;
    ops.open_fn = &default_open;
    ops.close_fn = &default_close;
    ops.read_fn = &default_read;
    ops.write_fn = &default_write;
    ops.poll_fn = &default_poll;
    ops.flock_fn = &default_flock;
    ops.ioctl_void_fn = &default_ioctl_void;
    ops.ioctl_int_fn = &default_ioctl_int;
    ops.tcgetattr_fn = &default_tcgetattr;
    ops.tcsetattr_fn = &default_tcsetattr;
    ops.cfsetispeed_fn = &default_cfsetispeed;
    ops.cfsetospeed_fn = &default_cfsetospeed;
    ops.tcflush_fn = &default_tcflush;
    ops.pipe_fn = &default_pipe;
    return ops;
}

Status open_posix_serial_pipe_with_ops(
    const std::string& device_path,
    std::string_view permission_guidance,
    const PosixOps& ops,
    std::unique_ptr<BytePipe>& out_pipe) {
    out_pipe.reset();

    const int fd = ops.open_fn(device_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        const int err = errno;
        if (err == EACCES || err == EPERM) {
            return Status::failure(
                Err::PermissionDenied,
                format_errno("Permission denied opening " + device_path, err),
                std::string(permission_guidance));
        }
        if (err == EBUSY) {
            return Status::failure(
                Err::Busy,
                device_path + " is in use by another application",
                "Close other tuning or diagnostic apps using the OpenPort 2.0 cable and try again.");
        }
        if (err == ENOENT || err == ENODEV || err == ENXIO) {
            return Status::failure(
                Err::NotFound,
                format_errno("OpenPort 2.0 device disappeared: " + device_path, err));
        }
        return Status::failure(
            Err::IoError,
            format_errno("Failed to open " + device_path, err));
    }

    bool flock_acquired = false;
    bool excl_acquired = false;
    auto close_fd_guard = [fd, &ops, &flock_acquired, &excl_acquired]() noexcept {
        if (excl_acquired) {
            const int excl_rc = ops.ioctl_void_fn(fd, TIOCNXCL);
            (void)excl_rc;
        }
        if (flock_acquired) {
            const int flock_rc = ops.flock_fn(fd, LOCK_UN);
            (void)flock_rc;
        }
        const int rc = ops.close_fn(fd);
        (void)rc;
    };
    set_cloexec_nonblock(fd);

    int flock_rc = -1;
    do {
        flock_rc = ops.flock_fn(fd, LOCK_EX | LOCK_NB);
    } while (flock_rc != 0 && errno == EINTR);
    if (flock_rc != 0) {
        const int err = errno;
        close_fd_guard();
        if (err == EWOULDBLOCK || err == EAGAIN) {
            return Status::failure(
                Err::Busy,
                device_path + " is already locked by another process",
                "Close other tuning or diagnostic apps using the OpenPort 2.0 cable and try again.");
        }
        return Status::failure(
            Err::IoError,
            format_errno("Failed to acquire advisory lock on " + device_path, err));
    }
    flock_acquired = true;

    if (ops.ioctl_void_fn(fd, TIOCEXCL) != 0) {
        const int err = errno;
        close_fd_guard();
        if (err == EBUSY) {
            return Status::failure(
                Err::Busy,
                device_path + " is already locked by another process",
                "Close other tuning or diagnostic apps using the OpenPort 2.0 cable and try again.");
        }
        return Status::failure(
            Err::IoError,
            format_errno("Failed to acquire exclusive lock on " + device_path, err));
    }
    excl_acquired = true;

    struct termios tio{};
    if (ops.tcgetattr_fn(fd, &tio) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("tcgetattr failed on " + device_path, err));
    }

    ::cfmakeraw(&tio);
    tio.c_iflag &= ~static_cast<tcflag_t>(IXON | IXOFF | IXANY);
    tio.c_cflag |= static_cast<tcflag_t>(CLOCAL | CREAD | CS8);
    tio.c_cflag &= ~static_cast<tcflag_t>(PARENB | CSTOPB);
#ifdef CRTSCTS
    tio.c_cflag &= ~static_cast<tcflag_t>(CRTSCTS);
#endif
    tio.c_cc[VMIN] = 1U;
    tio.c_cc[VTIME] = 0U;

    if (ops.cfsetispeed_fn(&tio, static_cast<speed_t>(B115200)) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("cfsetispeed failed on " + device_path, err));
    }
    if (ops.cfsetospeed_fn(&tio, static_cast<speed_t>(B115200)) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("cfsetospeed failed on " + device_path, err));
    }

    if (ops.tcsetattr_fn(fd, TCSANOW, &tio) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("tcsetattr failed on " + device_path, err));
    }

    struct termios actual{};
    if (ops.tcgetattr_fn(fd, &actual) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("tcgetattr verification failed on " + device_path, err));
    }
    const bool speed_ok =
        (::cfgetispeed(&actual) == static_cast<speed_t>(B115200)) &&
        (::cfgetospeed(&actual) == static_cast<speed_t>(B115200));
    const bool mode_ok =
        (actual.c_lflag & static_cast<tcflag_t>(ICANON | ECHO | ISIG)) == 0U &&
        (actual.c_iflag & static_cast<tcflag_t>(IXON | IXOFF | IXANY)) == 0U &&
        actual.c_cc[VMIN] == 1U && actual.c_cc[VTIME] == 0U;
    if (!speed_ok || !mode_ok) {
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            "tcsetattr failed to apply required serial settings on " + device_path);
    }

    int modem_bits = 0;
    if (ops.ioctl_int_fn(fd, TIOCMGET, &modem_bits) == 0) {
        modem_bits |= (TIOCM_DTR | TIOCM_RTS);
        const int set_rc = ops.ioctl_int_fn(fd, TIOCMSET, &modem_bits);
        (void)set_rc;
    }

    const int flush_rc = ops.tcflush_fn(fd, TCIOFLUSH);
    (void)flush_rc;

    int wake_fds[2] = {-1, -1};
    if (ops.pipe_fn(wake_fds) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("Failed to create wakeup pipe", err));
    }
    set_cloexec_nonblock(wake_fds[0]);
    set_cloexec_nonblock(wake_fds[1]);

    out_pipe = std::make_unique<PosixSerialPipe>(fd, wake_fds[0], wake_fds[1], ops);
    return Status::success();
}

} // namespace posix_test

Status open_posix_serial_pipe(
    const std::string& device_path,
    std::string_view permission_guidance,
    std::unique_ptr<BytePipe>& out_pipe) {
    return posix_test::open_posix_serial_pipe_with_ops(
        device_path, permission_guidance, posix_test::default_posix_ops(), out_pipe);
}

} // namespace openport2::detail
