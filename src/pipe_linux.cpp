#include "byte_pipe.hpp"
#include "posix_serial.hpp"
#include "posix_serial_internal.hpp"

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace openport2::detail {

namespace {

[[nodiscard]] std::string to_lower_trimmed(std::string_view input) {
    while (!input.empty() &&
           (input.front() == ' ' || input.front() == '\t' || input.front() == '\r' ||
            input.front() == '\n')) {
        input.remove_prefix(1U);
    }
    while (!input.empty() &&
           (input.back() == ' ' || input.back() == '\t' || input.back() == '\r' ||
            input.back() == '\n')) {
        input.remove_suffix(1U);
    }
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] std::optional<std::string> read_sysfs_line(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return std::nullopt;
    }
    std::string line;
    if (!std::getline(file, line)) {
        return std::nullopt;
    }
    return to_lower_trimmed(line);
}

int default_access(const char* path, int mode) noexcept {
    return ::access(path, mode);
}

[[nodiscard]] std::optional<std::string> matches_openport_sysfs(
    const std::filesystem::path& tty_entry) {
    std::error_code ec;
    std::filesystem::path cur = std::filesystem::canonical(tty_entry / "device", ec);
    if (ec) {
        return std::nullopt;
    }

    for (int depth = 0; depth < 4; ++depth) {
        const auto vid = read_sysfs_line(cur / "idVendor");
        const auto pid = read_sysfs_line(cur / "idProduct");
        if (vid.has_value() && pid.has_value()) {
            if (*vid == "0403" && (*pid == "cc4d" || *pid == "cc4c")) {
                return pid;
            }
            return std::nullopt;
        }
        const std::filesystem::path parent = cur.parent_path();
        if (parent.empty() || parent == cur) {
            break;
        }
        cur = parent;
    }

    return std::nullopt;
}

[[nodiscard]] std::string build_permission_guidance(
    const std::string& dev_path,
    std::string_view usb_pid = "cc4d") {
    const std::string_view pid = usb_pid.empty() ? std::string_view("cc4d") : usb_pid;
    return "Permission denied for " + dev_path +
           ". Add your user to the dialout group (sudo usermod -aG dialout $USER, then re-login) "
           "or add a udev rule for USB 0403:" +
           std::string(pid) + ".";
}

struct LinuxCandidate {
    std::string id;
    std::string label;
    std::string path;
    std::string usb_pid;
    EndpointHealth health = EndpointHealth::Ready;
    std::string guidance;
};

[[nodiscard]] std::vector<LinuxCandidate> enumerate_linux_candidates(
    const linux_test::DiscoveryOps& ops) {
    std::vector<LinuxCandidate> results;
    std::error_code ec;
    const std::filesystem::path sys_tty(ops.sys_tty_dir);
    if (!std::filesystem::exists(sys_tty, ec) || ec) {
        return results;
    }

    const auto access_fn = ops.access_fn != nullptr ? ops.access_fn : &default_access;
    const std::filesystem::path dev_root(ops.dev_dir);

    for (const auto& entry : std::filesystem::directory_iterator(sys_tty, ec)) {
        if (ec) {
            break;
        }
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("ttyACM")) {
            continue;
        }
        const auto matched_pid = matches_openport_sysfs(entry.path());
        if (!matched_pid.has_value()) {
            continue;
        }

        const std::string dev_path = (dev_root / name).lexically_normal().string();
        if (!std::filesystem::exists(dev_path, ec) || ec) {
            ec.clear();
            continue;
        }

        LinuxCandidate cand;
        cand.id = "linux-serial:" + dev_path;
        cand.label = "OpenPort 2.0 (" + name + ")";
        cand.path = dev_path;
        cand.usb_pid = *matched_pid;

        if (access_fn(dev_path.c_str(), R_OK | W_OK) != 0) {
            const int err = errno;
            if (err == EACCES || err == EPERM) {
                cand.health = EndpointHealth::PermissionDenied;
                cand.guidance = build_permission_guidance(dev_path, cand.usb_pid);
            } else {
                // Skip vanished (ENOENT/ENODEV/ENXIO) or unreadable (e.g. EIO) nodes
                // rather than misclassifying them as Ready.
                continue;
            }
        }

        results.push_back(std::move(cand));
    }

    std::sort(
        results.begin(),
        results.end(),
        [](const LinuxCandidate& lhs, const LinuxCandidate& rhs) { return lhs.id < rhs.id; });

    return results;
}

[[nodiscard]] ProbeResult build_probe_result(const std::vector<LinuxCandidate>& candidates) {
    ProbeResult result;
    result.endpoints.reserve(candidates.size());

    bool has_ready = false;
    std::string denied_guidance;
    for (const LinuxCandidate& cand : candidates) {
        Endpoint ep;
        ep.id = cand.id;
        ep.label = cand.label;
        ep.health = cand.health;
        ep.guidance = cand.guidance;
        if (cand.health == EndpointHealth::Ready) {
            has_ready = true;
        } else if (cand.health == EndpointHealth::PermissionDenied && denied_guidance.empty()) {
            denied_guidance = cand.guidance;
        }
        result.endpoints.push_back(std::move(ep));
    }

    if (has_ready) {
        result.summary = ProbeSummary::Ready;
    } else if (!denied_guidance.empty()) {
        result.summary = ProbeSummary::PermissionDenied;
        result.guidance = std::move(denied_guidance);
    } else {
        result.summary = ProbeSummary::NotFound;
        result.guidance = "Connect an OpenPort 2.0 cable over USB.";
    }

    return result;
}

} // namespace

namespace linux_test {

ProbeResult probe_with_ops(const DiscoveryOps& ops) {
    return build_probe_result(enumerate_linux_candidates(ops));
}

} // namespace linux_test

ProbeResult platform_probe() {
    const linux_test::DiscoveryOps ops;
    return build_probe_result(enumerate_linux_candidates(ops));
}

Status platform_open_pipe(
    std::string_view endpoint_id,
    std::unique_ptr<BytePipe>& out_pipe,
    std::string& out_label) {
    out_pipe.reset();
    out_label.clear();

    const linux_test::DiscoveryOps ops;
    const std::vector<LinuxCandidate> candidates = enumerate_linux_candidates(ops);
    if (candidates.empty()) {
        return Status::failure(
            Err::NotFound,
            "No OpenPort 2.0 device found",
            "Connect an OpenPort 2.0 cable over USB.");
    }

    const LinuxCandidate* chosen = nullptr;
    if (!endpoint_id.empty()) {
        for (const LinuxCandidate& cand : candidates) {
            if (cand.id == endpoint_id) {
                chosen = &cand;
                break;
            }
        }
        if (chosen == nullptr) {
            return Status::failure(
                Err::NotFound,
                "Requested OpenPort 2.0 endpoint was not found: " + std::string(endpoint_id));
        }
    } else {
        for (const LinuxCandidate& cand : candidates) {
            if (cand.health == EndpointHealth::Ready) {
                chosen = &cand;
                break;
            }
        }
        if (chosen == nullptr) {
            chosen = &candidates.front();
        }
    }

    const std::string perm_guidance =
        chosen->guidance.empty()
            ? build_permission_guidance(chosen->path, chosen->usb_pid)
            : chosen->guidance;

    const Status st = open_posix_serial_pipe(chosen->path, perm_guidance, out_pipe);
    if (st.ok()) {
        out_label = chosen->label;
    }
    return st;
}

} // namespace openport2::detail
