#pragma once

// A page allocator for base's tests, which run without os (F2.7): frame and stack arenas
// need one. Real memory, reserved and committed as os does it, so a write to memory that
// was not committed faults. It counts its calls, and can refuse to commit.

#include "ge/base/Types.h"

namespace ge::test {

struct TestPageCalls {
    int reserve = 0;
    int commit = 0;
    int decommit = 0;
    int release = 0;
    int large = 0;
    usize commit_limit = ~usize{0};  // a commit of more bytes than this fails

    [[nodiscard]] int total() const { return reserve + commit + decommit + release + large; }
};

// Installed while it lives. Uninstalling asserts that every arena is gone.
class TestPages {
public:
    explicit TestPages(usize large_page_size = 0);
    ~TestPages();
    TestPages(const TestPages&) = delete;
    TestPages& operator=(const TestPages&) = delete;

    // Not atomic: for tests that use arenas on one thread at a time.
    [[nodiscard]] TestPageCalls& calls();
};

}  // namespace ge::test
