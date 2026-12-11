#include "posix_serial.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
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

class PosixSerialPipe final : public BytePipe {
public:
    PosixSerialPipe(int fd, int wake_read_fd, int wake_write_fd) noexcept
        : fd_(fd), wake_read_fd_(wake_read_fd), wake_write_fd_(wake_write_fd) {}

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
                ::write(io.fd(), data.data() + offset, data.size() - offset);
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

                const int rc = ::poll(fds, 2U, poll_ms);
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

            const ssize_t n = ::read(io.fd(), buffer.data(), buffer.size());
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
            const auto rem_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int poll_ms = rem_ms > 0 ? static_cast<int>(rem_ms) : 1;

            struct pollfd fds[2]{};
            fds[0].fd = io.fd();
            fds[0].events = POLLIN;
            fds[1].fd = io.wake_fd();
            fds[1].events = POLLIN;

            const int rc = ::poll(fds, 2U, poll_ms);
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
                return PipeReadResult{PipeReadStatus::Timeout, 0U, {}};
            }
            if ((fds[1].revents & POLLIN) != 0) {
                return PipeReadResult{
                    PipeReadStatus::Disconnected,
                    0U,
                    "OpenPort 2.0 serial port closed"};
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
            const ssize_t ignored = ::write(wake_write_fd_, &byte, sizeof(byte));
            (void)ignored;
        }
        io_done_cv_.wait(lock, [this] { return active_ops_ == 0U; });

        if (fd_ >= 0) {
            const int rc = ::ioctl(fd_, TIOCNXCL);
            (void)rc;
            ::close(fd_);
            fd_ = -1;
        }
        if (wake_read_fd_ >= 0) {
            ::close(wake_read_fd_);
            wake_read_fd_ = -1;
        }
        if (wake_write_fd_ >= 0) {
            ::close(wake_write_fd_);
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

    std::mutex handle_mutex_;
    std::condition_variable io_done_cv_;
    std::size_t active_ops_ = 0U;
    std::atomic<bool> closed_{false};

    int fd_ = -1;
    int wake_read_fd_ = -1;
    int wake_write_fd_ = -1;
};

} // namespace

Status open_posix_serial_pipe(
    const std::string& device_path,
    std::string_view permission_guidance,
    std::unique_ptr<BytePipe>& out_pipe) {
    out_pipe.reset();

    const int fd = ::open(device_path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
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

    auto close_fd_guard = [fd]() noexcept { ::close(fd); };
    set_cloexec_nonblock(fd);

    if (::ioctl(fd, TIOCEXCL) != 0) {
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

    struct termios tio{};
    if (::tcgetattr(fd, &tio) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("tcgetattr failed on " + device_path, err));
    }

    ::cfmakeraw(&tio);
    tio.c_cflag |= static_cast<tcflag_t>(CLOCAL | CREAD | CS8);
    tio.c_cflag &= ~static_cast<tcflag_t>(PARENB | CSTOPB);
#ifdef CRTSCTS
    tio.c_cflag &= ~static_cast<tcflag_t>(CRTSCTS);
#endif
    tio.c_cc[VMIN] = 0U;
    tio.c_cc[VTIME] = 0U;

    const int speed_in_rc = ::cfsetispeed(&tio, B115200);
    const int speed_out_rc = ::cfsetospeed(&tio, B115200);
    (void)speed_in_rc;
    (void)speed_out_rc;

    if (::tcsetattr(fd, TCSANOW, &tio) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("tcsetattr failed on " + device_path, err));
    }

    int modem_bits = 0;
    if (::ioctl(fd, TIOCMGET, &modem_bits) == 0) {
        modem_bits |= (TIOCM_DTR | TIOCM_RTS);
        const int set_rc = ::ioctl(fd, TIOCMSET, &modem_bits);
        (void)set_rc;
    }

    const int flush_rc = ::tcflush(fd, TCIOFLUSH);
    (void)flush_rc;

    int wake_fds[2] = {-1, -1};
    if (::pipe(wake_fds) != 0) {
        const int err = errno;
        close_fd_guard();
        return Status::failure(
            Err::IoError,
            format_errno("Failed to create wakeup pipe", err));
    }
    set_cloexec_nonblock(wake_fds[0]);
    set_cloexec_nonblock(wake_fds[1]);

    out_pipe = std::make_unique<PosixSerialPipe>(fd, wake_fds[0], wake_fds[1]);
    return Status::success();
}

} // namespace openport2::detail
