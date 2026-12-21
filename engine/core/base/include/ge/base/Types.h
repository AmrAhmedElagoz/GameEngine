#pragma once

// Fixed-width aliases used across the engine (F1.1).

#include <cstddef>
#include <cstdint>

namespace ge {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;

using f32 = float;
using f64 = double;

using usize = std::size_t;     // sizes, counts, indices
using isize = std::ptrdiff_t;  // differences between indices or pointers

static_assert(sizeof(f32) == 4 && sizeof(f64) == 8, "IEEE-754 single and double precision expected");
static_assert(sizeof(usize) == 8 && sizeof(isize) == 8, "64-bit target expected (D10)");

}  // namespace ge
