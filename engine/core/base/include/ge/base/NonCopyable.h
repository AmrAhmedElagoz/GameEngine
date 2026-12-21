#pragma once

// Base classes that delete copying (F1.1). Both are empty, so deriving from
// them adds no size.
//
//   class FileHandle : ge::NonCopyable { ... };   // movable, not copyable
//   class Mutex : ge::NonMovable { ... };         // neither (address is identity)

namespace ge {

class NonCopyable {
public:
    NonCopyable(const NonCopyable&) = delete;
    NonCopyable& operator=(const NonCopyable&) = delete;

protected:
    constexpr NonCopyable() noexcept = default;
    ~NonCopyable() = default;
    NonCopyable(NonCopyable&&) noexcept = default;
    NonCopyable& operator=(NonCopyable&&) noexcept = default;
};

class NonMovable {
public:
    NonMovable(const NonMovable&) = delete;
    NonMovable& operator=(const NonMovable&) = delete;
    NonMovable(NonMovable&&) = delete;
    NonMovable& operator=(NonMovable&&) = delete;

protected:
    constexpr NonMovable() noexcept = default;
    ~NonMovable() = default;
};

}  // namespace ge
