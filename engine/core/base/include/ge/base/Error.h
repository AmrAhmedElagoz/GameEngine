#pragma once

// Engine error codes (F1.3, D4): the error side of ge::Result.

#include "ge/base/Types.h"
#include "ge/base/api.h"

namespace ge {

enum class ErrorCode : u16 {
    unknown = 1,
    invalid_argument,
    out_of_range,
    not_found,
    already_exists,
    out_of_memory,
    permission_denied,
    io_error,
    timed_out,
    unsupported,
    corrupt_data,
    busy,
};

// An error: the engine code, plus the OS's own code when an OS call failed
// (errno or GetLastError, filled in by os; 0 otherwise). 8 bytes, trivially
// copyable, so a Result<T> stays small.
struct Error {
    ErrorCode code = ErrorCode::unknown;
    i32 os_code = 0;

    friend constexpr bool operator==(const Error&, const Error&) = default;
};

constexpr Error make_error(ErrorCode code, i32 os_code = 0) noexcept
{
    return Error{code, os_code};
}

// "not_found", ...; "invalid" for a value outside the enum.
GE_BASE_API const char* error_name(ErrorCode code) noexcept;

}  // namespace ge
