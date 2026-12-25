// The failure path of the containers' index and range checks (F3; see
// GE_CONTAINER_CHECK_ in ge/base/Span.h): formats here, once, so the headers
// carry no {fmt} format checks.

#include <fmt/base.h>

#include "ge/base/Assert.h"
#include "ge/base/Span.h"

#if GE_ENABLE_ASSERTS  // Profile and Shipping have no container checks (Span.h)
namespace ge::detail {

void container_check_failed(const char* expression, const char* file, int line, const char* format, usize a, usize b,
                            usize c) noexcept
{
    const AssertSite site{"GE_ASSERT", expression, file, line};
    // Unused numbers are ignored: {fmt} accepts more arguments than the format uses.
    assert_failed_message(site, fmt::string_view(format), fmt::make_format_args(a, b, c));
}

}  // namespace ge::detail
#endif  // GE_ENABLE_ASSERTS
