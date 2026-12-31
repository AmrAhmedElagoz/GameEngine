#pragma once

// Memory tags (F2.2; D11, D20, D21): every allocation is counted against one.
//
//   ge::Array<Job, ge::HeapAlloc<ge::MemoryTag::jobs>> queue;   // the tag is part of the type
//
//   void load_level()
//   {
//       GE_MEMORY_TAG_SCOPE(ge::MemoryTag::core);   // for code that allocates through operator new
//       ...
//   }
//
//   const ge::MemoryTagStats jobs = ge::memory_tag_stats(ge::MemoryTag::jobs);   // jobs.bytes, jobs.blocks
//
// The tag registry is the enum below, fixed at compile time; a new subsystem adds
// its tag before count, and a name in src/memory/MemoryTag.cpp.
//
// Which tag. HeapAlloc<Tag> knows its tag from its type. Code that allocates through
// operator new (F2.3) gets the innermost tag scope's tag, kept in the per-fiber
// context (F1.6), never in a thread-local, so it stays with a job that moves to
// another thread. With a null context (threads the engine did not create, code
// before main()) the tag is unknown and a scope does nothing.
//
// Counting. Counters (bytes, blocks) live in counter slots, one per context:
// on_thread_start() gives the thread's own context one, and the job system gives
// one to each fiber's context it creates (attach_memory_counters). A slot has one
// writer at a time, the thread running its context, so counting is a load and a
// store with no shared atomic. Without a slot (a null context, or all slots taken)
// an allocation counts into one shared atomic bucket: correct, slower. A slot's
// counts are added into the bucket when it is detached (thread exit). Reading adds
// the bucket and every slot. A block freed on another thread makes single slots
// wrong, even negative; only the totals these functions return are meaningful.
//
// Counted so far: HeapAlloc (and the containers on it). operator new is counted
// from F2.3, which adds its tag-and-size header. The totals stay on in every
// configuration, Shipping included (principle 7's one exception); per-allocation
// tracking (leak reports with call stacks) is in MemoryDebug.h (F2.8), Debug and
// Development only.
//
// The peak is sampled: sample_memory_peaks(), once per frame and at shutdown,
// compares the current totals with the highest seen. A peak between two samples is
// missed; reports call it "sampled peak". Summing per-thread peaks would not give
// the process's peak, so there are none.

#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Types.h"
#include "ge/base/api.h"

// D21: detailed memory tracking only in Debug and Development. There operator new
// stores a 16-byte header with the block's tag and size, so it is counted per tag
// (F2.3); Profile and Shipping store nothing and count it under MemoryTag::unknown.
// F2.8's debug features follow the same switch.
#if defined(GE_BUILD_DEBUG) || defined(GE_BUILD_DEVELOPMENT)
#    define GE_MEMORY_DETAIL 1
#else
#    define GE_MEMORY_DETAIL 0
#endif

// Debug only: memory an allocator takes back is overwritten (F2.8, MemoryDebug.h). ASan
// builds poison it instead.
#if defined(GE_BUILD_DEBUG) && !GE_ASAN
#    define GE_MEMORY_FILL 1
#else
#    define GE_MEMORY_FILL 0
#endif

namespace ge {

enum class MemoryTag : u16 {
    unknown = 0,  // no tag scope, a thread the engine did not create, or before main()
    core,
    platform,
    jobs,
    containers,
    strings,
    log,
    count,  // number of tags; not a tag
};

inline constexpr usize kMemoryTagCount = static_cast<usize>(MemoryTag::count);

static_assert(static_cast<MemoryTagId>(MemoryTag::unknown) == kMemoryTagUnknown,
              "MemoryTag::unknown must be the per-fiber context's Unknown tag");

// "unknown", "core", ...: for reports, and the names of the Tracy memory pools.
// One pointer per tag for the whole process (Tracy tells pools apart by it).
[[nodiscard]] GE_BASE_API const char* memory_tag_name(MemoryTag tag) noexcept;

// --- Tag scopes -------------------------------------------------------------------

// Sets the context's tag until the end of the scope, then puts the previous one
// back. Keeps the context, not the thread: it may end on another thread after
// wait() (F1.6 allows keeping a FiberContext*). No effect without a context.
// Scopes end in reverse order of their start (asserted).
class MemoryTagScope {
public:
    GE_FORCEINLINE explicit MemoryTagScope(MemoryTag tag) noexcept : m_context(current_fiber_context())
    {
        if (m_context != nullptr) {
            m_previous = m_context->memory_tag;
            m_context->memory_tag = static_cast<MemoryTagId>(tag);
            m_tag = static_cast<MemoryTagId>(tag);  // for the assert; a dead store without asserts
            // operator new reads the tag (F2.3), but the compiler treats it as touching
            // no visible memory: without the barriers it could drop this store and the
            // restore around a lone new expression, or move the new outside the scope.
            GE_COMPILER_BARRIER();
        }
    }
    GE_FORCEINLINE ~MemoryTagScope()
    {
        if (m_context != nullptr) {
            GE_COMPILER_BARRIER();
            GE_ASSERT(m_context->memory_tag == m_tag, "memory tag scopes ended out of order");
            m_context->memory_tag = m_previous;
        }
    }
    MemoryTagScope(const MemoryTagScope&) = delete;
    MemoryTagScope& operator=(const MemoryTagScope&) = delete;

private:
    FiberContext* m_context;
    MemoryTagId m_previous = kMemoryTagUnknown;
    MemoryTagId m_tag = kMemoryTagUnknown;
};

#define GE_MEMORY_TAG_CONCAT_INNER_(a, b) a##b
#define GE_MEMORY_TAG_CONCAT_(a, b) GE_MEMORY_TAG_CONCAT_INNER_(a, b)

// GE_MEMORY_TAG_SCOPE(ge::MemoryTag::jobs): a MemoryTagScope until the end of the block.
#define GE_MEMORY_TAG_SCOPE(tag) const ::ge::MemoryTagScope GE_MEMORY_TAG_CONCAT_(ge_memory_tag_scope_, __LINE__)(tag)

// --- Counter slots (for the thread hooks and the job system) ------------------------

inline constexpr usize kMaxMemoryCounterSlots = 512;

// Gives context a counter slot. Call before the context runs any code; on_thread_start()
// does it for a thread's own context, the job system for each fiber's context it
// creates. Returns false when every slot is taken: the context then counts into the
// shared bucket. The context must not have a slot already.
GE_BASE_API bool attach_memory_counters(FiberContext& context) noexcept;

// Adds the slot's counts into the shared bucket and frees the slot. Call when no
// thread runs the context any more: on_thread_exit() for a thread's own context,
// the job system before it destroys a fiber's. No effect on a context without a slot.
GE_BASE_API void detach_memory_counters(FiberContext& context) noexcept;

// --- Reading the totals ---------------------------------------------------------------

struct MemoryTagStats {
    i64 bytes = 0;       // live bytes: allocated, minus freed, plus grown in place
    i64 blocks = 0;      // live blocks
    i64 peak_bytes = 0;  // the highest `bytes` sample_memory_peaks() saw: a sampled peak
};

struct MemoryStats {
    MemoryTagStats tags[kMemoryTagCount];  // indexed by MemoryTag
    MemoryTagStats all;                    // the sum; its peak is the sampled peak of the sum
};

// The totals of one tag, or of all. They take a lock and read every slot in use
// (about a microsecond): for tests, reports and once-per-frame use, not hot code.
// A thread that allocates while they read may or may not be included.
[[nodiscard]] GE_BASE_API MemoryTagStats memory_tag_stats(MemoryTag tag) noexcept;
[[nodiscard]] GE_BASE_API MemoryStats memory_stats() noexcept;

// Samples the peaks from the current totals and returns the stats with the updated
// peaks. Once per frame and at shutdown.
GE_BASE_API MemoryStats sample_memory_peaks() noexcept;

}  // namespace ge
