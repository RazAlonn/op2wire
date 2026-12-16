#pragma once

#include "byte_pipe.hpp"

#include <cstddef>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <termios.h>

namespace openport2::detail::posix_test {

struct PosixOps {
    int (*open_fn)(const char* path, int flags) noexcept = nullptr;
    int (*close_fn)(int fd) noexcept = nullptr;
    ssize_t (*read_fn)(int fd, void* buf, std::size_t count) noexcept = nullptr;
    ssize_t (*write_fn)(int fd, const void* buf, std::size_t count) noexcept = nullptr;
    int (*poll_fn)(struct pollfd* fds, nfds_t nfds, int timeout_ms) noexcept = nullptr;
    int (*flock_fn)(int fd, int operation) noexcept = nullptr;
    int (*ioctl_void_fn)(int fd, unsigned long request) noexcept = nullptr;
    int (*ioctl_int_fn)(int fd, unsigned long request, int* arg) noexcept = nullptr;
    int (*tcgetattr_fn)(int fd, struct termios* tio) noexcept = nullptr;
    int (*tcsetattr_fn)(int fd, int actions, const struct termios* tio) noexcept = nullptr;
    int (*cfsetispeed_fn)(struct termios* tio, speed_t speed) noexcept = nullptr;
    int (*cfsetospeed_fn)(struct termios* tio, speed_t speed) noexcept = nullptr;
    int (*tcflush_fn)(int fd, int queue_selector) noexcept = nullptr;
    int (*pipe_fn)(int fds[2]) noexcept = nullptr;
    std::unique_ptr<BytePipe> (*make_pipe_fn)(
        int fd,
        int wake_read_fd,
        int wake_write_fd,
        const PosixOps& ops) = nullptr;
    int write_timeout_ms = 0;
};

[[nodiscard]] PosixOps default_posix_ops() noexcept;

[[nodiscard]] Status open_posix_serial_pipe_with_ops(
    const std::string& device_path,
    std::string_view permission_guidance,
    const PosixOps& ops,
    std::unique_ptr<BytePipe>& out_pipe);

} // namespace openport2::detail::posix_test

#if defined(__linux__)
namespace openport2::detail::linux_test {

struct DiscoveryOps {
    std::string sys_tty_dir = "/sys/class/tty";
    std::string dev_dir = "/dev";
    int (*access_fn)(const char* path, int mode) noexcept = nullptr;
};

[[nodiscard]] ProbeResult probe_with_ops(const DiscoveryOps& ops);

} // namespace openport2::detail::linux_test
#endif

namespace openport2::detail::macos_test {

using AccessFn = int (*)(const char* path, int mode) noexcept;
void set_access_fn(AccessFn fn) noexcept;

} // namespace openport2::detail::macos_test
