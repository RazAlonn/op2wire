#include "byte_pipe.hpp"

namespace openport2::detail {

ProbeResult platform_probe() {
    return ProbeResult{};
}

Status platform_open_pipe(
    std::string_view /*endpoint_id*/,
    std::unique_ptr<BytePipe>& /*out_pipe*/,
    std::string& /*out_label*/) {
    return Status::failure(Err::NotFound, "No OpenPort 2.0 device found");
}

} // namespace openport2::detail
