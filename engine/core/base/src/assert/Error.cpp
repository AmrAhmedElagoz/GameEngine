// Error names (F1.3). See ge/base/Error.h.

#include "ge/base/Error.h"

namespace ge {

const char* error_name(ErrorCode code) noexcept
{
    switch (code) {
    case ErrorCode::unknown: return "unknown";
    case ErrorCode::invalid_argument: return "invalid_argument";
    case ErrorCode::out_of_range: return "out_of_range";
    case ErrorCode::not_found: return "not_found";
    case ErrorCode::already_exists: return "already_exists";
    case ErrorCode::out_of_memory: return "out_of_memory";
    case ErrorCode::permission_denied: return "permission_denied";
    case ErrorCode::io_error: return "io_error";
    case ErrorCode::timed_out: return "timed_out";
    case ErrorCode::unsupported: return "unsupported";
    case ErrorCode::corrupt_data: return "corrupt_data";
    case ErrorCode::busy: return "busy";
    }
    return "invalid";
}

}  // namespace ge
