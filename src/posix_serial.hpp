#pragma once

#include "byte_pipe.hpp"

#include <memory>
#include <string>
#include <string_view>

namespace op2wire::detail {

[[nodiscard]] Status open_posix_serial_pipe(
    const std::string& device_path,
    std::string_view permission_guidance,
    std::unique_ptr<BytePipe>& out_pipe);

} // namespace op2wire::detail
