#pragma once

// RingBuffer<T, Alloc> (F3.2, D6): a double-ended queue in one block. Elements
// are added and removed at both ends in O(1); the allocator policy (Allocator.h)
// decides where the block lives, as for Array.
//
//   ge::RingBuffer<Job*> ready;                   // the heap, tag containers; no allocation yet
//   ready.push_back(job);
//   Job* next = ready.front();
//   ready.pop_front();
//   ge::FixedRingBuffer<f32, 64> frame_times;     // 64 inline; a 65th is fatal
//   if (frame_times.full()) {
//       frame_times.pop_front();                  // keep the latest 64
//   }
//   frame_times.push_back(dt);
//   const auto parts = bytes.parts();             // copy out in at most two pieces
//   write(parts.first);
//   write(parts.second);
//   bytes.pop_front(parts.first.size() + parts.second.size());
//
// - The capacity is a power of two, so an index wraps with one AND. Growth
//   doubles it, and first asks the policy to grow the block in place; then only
//   the shorter of the two wrapped halves moves. The first heap block holds at
//   least 4 elements and one cache line; with an inline policy (kInlineBytes)
//   it is the largest power of two of elements that fits the inline buffer.
// - Move-only; clone() copies. Never allocates while empty. Trivially
//   relocatable elements move with memcpy when it grows. The ring itself is
//   trivially relocatable unless its policy holds an inline buffer.
// - operator[] counts from the front. parts() gives the elements as at most two
//   contiguous spans, front first, for copying them in bulk.
// - Growth invalidates every pointer into the ring; removing an element only
//   pointers to that element. Not thread-safe: one owner, or a lock around it.
// - Indices and preconditions are checked in Debug and Development
//   (GE_CONTAINER_CHECK_, Span.h). Running out of memory, exceeding a
//   FixedRingBuffer, or more elements than the address space can hold is fatal
//   in every configuration (D20).

#include <type_traits>

#include "ge/base/Allocator.h"
#include "ge/base/Bits.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Relocate.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"

namespace ge {

template <class T, Allocator Alloc = HeapAlloc<MemoryTag::containers>>
class RingBuffer {
    template <bool Const>
    class Iterator;

public:
    static constexpr bool kTriviallyRelocatable = TriviallyRelocatable<Alloc>;

    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    // The elements as two contiguous runs: first from the front, then second.
    template <class E>
    struct Parts {
        Span<E> first;
        Span<E> second;
    };

    RingBuffer() noexcept = default;
    explicit RingBuffer(Alloc alloc) noexcept : m_alloc(ge::move(alloc)) {}

    RingBuffer(const RingBuffer&) = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    RingBuffer(RingBuffer&& other) noexcept : m_alloc(ge::move(other.m_alloc)) { take_elements(other); }
    RingBuffer& operator=(RingBuffer&& other) noexcept
    {
        if (this != &other) {
            release();
            m_alloc = ge::move(other.m_alloc);
            take_elements(other);
        }
        return *this;
    }

    ~RingBuffer()
    {
        static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T> && !std::is_array_v<T>,
                      "RingBuffer elements are plain object types");
        release();
    }

    // A copy of the elements and of the policy (an inline buffer starts empty).
    // Allocates.
    [[nodiscard]] RingBuffer clone() const noexcept
    {
        Alloc alloc = m_alloc;
        RingBuffer copy(ge::move(alloc));
        copy.reserve(m_size);
        for (usize i = 0; i < m_size; ++i) {
            copy.emplace_back(at(i));
        }
        return copy;
    }

    // --- Access -----------------------------------------------------------------------

    [[nodiscard]] usize size() const noexcept { return m_size; }
    [[nodiscard]] usize capacity() const noexcept { return m_capacity; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }
    // Holds capacity() elements, at least one: the next push grows the ring (or,
    // in a FixedRingBuffer, is fatal). False while nothing is allocated.
    [[nodiscard]] bool full() const noexcept { return m_size == m_capacity && m_size != 0; }

    // index counts from the front.
    [[nodiscard]] T& operator[](usize index) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "RingBuffer index {} out of range (size {})", index, m_size);
        return at(index);
    }
    [[nodiscard]] const T& operator[](usize index) const noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "RingBuffer index {} out of range (size {})", index, m_size);
        return at(index);
    }
    [[nodiscard]] T& front() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "RingBuffer::front() on an empty ring");
        return m_data[m_head];
    }
    [[nodiscard]] const T& front() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "RingBuffer::front() on an empty ring");
        return m_data[m_head];
    }
    [[nodiscard]] T& back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "RingBuffer::back() on an empty ring");
        return at(m_size - 1);
    }
    [[nodiscard]] const T& back() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "RingBuffer::back() on an empty ring");
        return at(m_size - 1);
    }

    [[nodiscard]] Parts<T> parts() noexcept { return parts_of<T>(); }
    [[nodiscard]] Parts<const T> parts() const noexcept { return parts_of<const T>(); }

    [[nodiscard]] iterator begin() noexcept { return iterator(this, 0); }
    [[nodiscard]] iterator end() noexcept { return iterator(this, m_size); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(this, 0); }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(this, m_size); }

    [[nodiscard]] Alloc& allocator() noexcept { return m_alloc; }
    [[nodiscard]] const Alloc& allocator() const noexcept { return m_alloc; }

    // --- Adding -----------------------------------------------------------------------

    // The arguments may refer to elements of this ring, also when it grows.
    template <class... Args>
    T& emplace_back(Args&&... args) noexcept
    {
        if (GE_UNLIKELY(m_size == m_capacity)) {
            T value(ge::forward<Args>(args)...);  // before growing moves what args may refer to
            grow(next_capacity(m_capacity, m_size + 1));
            return construct_back(ge::move(value));
        }
        return construct_back(ge::forward<Args>(args)...);
    }
    void push_back(const T& value) noexcept { emplace_back(value); }
    void push_back(T&& value) noexcept { emplace_back(ge::move(value)); }

    template <class... Args>
    T& emplace_front(Args&&... args) noexcept
    {
        if (GE_UNLIKELY(m_size == m_capacity)) {
            T value(ge::forward<Args>(args)...);
            grow(next_capacity(m_capacity, m_size + 1));
            return construct_front(ge::move(value));
        }
        return construct_front(ge::forward<Args>(args)...);
    }
    void push_front(const T& value) noexcept { emplace_front(value); }
    void push_front(T&& value) noexcept { emplace_front(ge::move(value)); }

    // --- Removing ---------------------------------------------------------------------

    void pop_front() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "RingBuffer::pop_front() on an empty ring");
        detail::destroy(m_data + m_head, 1);
        m_head = (m_head + 1) & (m_capacity - 1);
        --m_size;
    }
    void pop_back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "RingBuffer::pop_back() on an empty ring");
        --m_size;
        detail::destroy(&at(m_size), 1);
    }

    // Removes the first count elements (a consumer that took a part).
    void pop_front(usize count) noexcept
    {
        GE_CONTAINER_CHECK_(count <= m_size, "RingBuffer::pop_front({}) (size {})", count, m_size);
        if (count == 0) {
            return;
        }
        destroy_range(0, count);
        m_head = (m_head + count) & (m_capacity - 1);
        m_size -= count;
    }

    // Destroys the elements; keeps the block.
    void clear() noexcept
    {
        destroy_range(0, m_size);
        m_head = 0;
        m_size = 0;
    }

    // --- Capacity ---------------------------------------------------------------------

    // Makes room for capacity elements in total: the smallest power of two that
    // holds them (with an inline policy, at least the inline buffer).
    void reserve(usize capacity) noexcept
    {
        if (capacity > m_capacity) {
            if (GE_UNLIKELY(capacity > max_capacity())) {
                capacity_overflow();
            }
            grow(bit_ceil(capacity));
        }
    }

    void swap(RingBuffer& other) noexcept
    {
        RingBuffer tmp(ge::move(other));
        other = ge::move(*this);
        *this = ge::move(tmp);
    }

private:
    template <bool Const>
    class Iterator {
        using Ring = std::conditional_t<Const, const RingBuffer, RingBuffer>;
        using Element = std::conditional_t<Const, const T, T>;

    public:
        Iterator() noexcept = default;
        Iterator(Ring* ring, usize index) noexcept : m_ring(ring), m_index(index) {}
        operator Iterator<true>() const noexcept
            requires(!Const)
        {
            return {m_ring, m_index};
        }

        [[nodiscard]] Element& operator*() const noexcept { return m_ring->at(m_index); }
        [[nodiscard]] Element* operator->() const noexcept { return &m_ring->at(m_index); }
        Iterator& operator++() noexcept
        {
            ++m_index;
            return *this;
        }
        Iterator operator++(int) noexcept
        {
            Iterator old = *this;
            ++m_index;
            return old;
        }
        [[nodiscard]] bool operator==(const Iterator& other) const noexcept { return m_index == other.m_index; }

    private:
        Ring* m_ring = nullptr;
        usize m_index = 0;
    };

    struct Block {
        T* data;
        usize capacity;
    };

    // Functions, not constants: they use sizeof(T).
    static constexpr usize max_capacity() noexcept { return bit_floor((~usize{0} >> 1) / sizeof(T)); }
    static constexpr usize inline_capacity() noexcept
    {
        if constexpr (requires { Alloc::kInlineBytes; }) {
            static_assert(Alloc::kInlineBytes >= sizeof(T), "the inline buffer holds no element");
            return bit_floor(Alloc::kInlineBytes / sizeof(T));
        } else {
            return 0;
        }
    }
    static constexpr usize first_capacity() noexcept
    {
        if constexpr (inline_capacity() != 0) {
            return inline_capacity();
        } else {
            return bit_ceil(GE_CACHE_LINE / sizeof(T) > 4 ? GE_CACHE_LINE / sizeof(T) : usize{4});
        }
    }

    [[noreturn]] GE_COLD GE_NOINLINE static void capacity_overflow() noexcept
    {
        detail::fatal_error("Fatal: RingBuffer: more elements than the address space can hold");
    }

    // The capacity to grow to from capacity, for at least required elements.
    [[nodiscard]] static usize next_capacity(usize capacity, usize required) noexcept
    {
        if (GE_UNLIKELY(required > max_capacity())) {
            capacity_overflow();
        }
        const usize grown = capacity == 0 ? first_capacity() : capacity * 2;
        return grown >= required ? grown : bit_ceil(required);
    }

    // The element index places from the front (index < capacity, no check).
    [[nodiscard]] T& at(usize index) noexcept { return m_data[(m_head + index) & (m_capacity - 1)]; }
    [[nodiscard]] const T& at(usize index) const noexcept { return m_data[(m_head + index) & (m_capacity - 1)]; }

    template <class... Args>
    GE_FORCEINLINE T& construct_back(Args&&... args) noexcept
    {
        T* slot = m_data + ((m_head + m_size) & (m_capacity - 1));
        ::new (detail::InPlace{}, static_cast<void*>(slot)) T(ge::forward<Args>(args)...);
        ++m_size;
        return *slot;
    }
    template <class... Args>
    GE_FORCEINLINE T& construct_front(Args&&... args) noexcept
    {
        const usize head = (m_head - 1) & (m_capacity - 1);
        T* slot = ::new (detail::InPlace{}, static_cast<void*>(m_data + head)) T(ge::forward<Args>(args)...);
        m_head = head;
        ++m_size;
        return *slot;
    }

    template <class E>
    [[nodiscard]] Parts<E> parts_of() const noexcept
    {
        if (m_size == 0) {
            return {};
        }
        const usize first = m_capacity - m_head < m_size ? m_capacity - m_head : m_size;
        return {Span<E>(m_data + m_head, first), Span<E>(m_data, m_size - first)};
    }

    // Destroys count elements from the index-th, in at most two runs.
    void destroy_range(usize index, usize count) noexcept
    {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (usize i = 0; i < count; ++i) {
                at(index + i).~T();
            }
        }
    }

    // Moves size elements of a ring at data (front at head, capacity slots) to
    // the start of to, front first, unwrapped.
    static void relocate_unwrapped(T* to, T* data, usize head, usize size, usize capacity) noexcept
    {
        const usize first = capacity - head < size ? capacity - head : size;
        detail::relocate(to, data + head, first);
        detail::relocate(to + first, data, size - first);
    }

    // The policy as the static helpers take it: a copy when it is stateless (an
    // empty object, so passing it hands out no address), a reference otherwise.
    using PolicyArg = std::conditional_t<std::is_empty_v<Alloc> && std::is_trivially_copyable_v<Alloc>, Alloc, Alloc&>;

    [[nodiscard]] static Block allocate_block(PolicyArg alloc, usize capacity) noexcept
    {
        if constexpr (inline_capacity() != 0) {
            capacity = capacity > inline_capacity() ? capacity : inline_capacity();
        }
        return {static_cast<T*>(alloc.allocate(capacity * sizeof(T), alignof(T))), capacity};
    }

    struct Layout {
        T* data;
        usize head;
        usize capacity;
    };

    // Grows a ring to capacity (a power of two above the current one) and returns
    // where its elements are now. Static and not inlined: it never sees `this`, so
    // in a loop of push_back calls the ring's fields stay in registers instead of
    // being stored and reloaded on every call (as for Array, F3.1).
    GE_NOINLINE static Layout grow_storage(PolicyArg alloc, T* data, usize head, usize size, usize old_capacity,
                                           usize capacity) noexcept
    {
        if (data != nullptr
            && alloc.try_grow_in_place(static_cast<void*>(data), old_capacity * sizeof(T), capacity * sizeof(T))) {
            // The block is larger; a wrapped ring moves its shorter half so that
            // the elements are where the new capacity's index arithmetic expects them.
            const usize first = old_capacity - head;  // from the front to the old end
            if (size > first) {
                const usize wrapped = size - first;  // at the start of the block
                if (wrapped <= first) {
                    detail::relocate(data + old_capacity, data, wrapped);
                } else {
                    detail::relocate(data + capacity - first, data + head, first);
                    head = capacity - first;
                }
            }
            return {data, head, capacity};
        }
        const Block block = allocate_block(alloc, capacity);
        relocate_unwrapped(block.data, data, head, size, old_capacity);
        if (data != nullptr) {
            alloc.deallocate(static_cast<void*>(data), old_capacity * sizeof(T));
        }
        return {block.data, 0, block.capacity};
    }

    void grow(usize capacity) noexcept
    {
        const Layout layout = grow_storage(m_alloc, m_data, m_head, m_size, m_capacity, capacity);
        m_data = layout.data;
        m_head = layout.head;
        m_capacity = layout.capacity;
    }

    // Takes other's elements; this ring is empty and already has other's policy.
    void take_elements(RingBuffer& other) noexcept
    {
        if (other.m_data == nullptr) {
            return;
        }
        if (other.m_alloc.can_transfer(static_cast<const void*>(other.m_data))) {
            m_data = other.m_data;
            m_head = other.m_head;
            m_size = other.m_size;
            m_capacity = other.m_capacity;
        } else {
            if (other.m_size != 0) {
                const Block block = allocate_block(m_alloc, bit_ceil(other.m_size));
                relocate_unwrapped(block.data, other.m_data, other.m_head, other.m_size, other.m_capacity);
                m_data = block.data;
                m_size = other.m_size;
                m_capacity = block.capacity;
            }
            other.m_alloc.deallocate(static_cast<void*>(other.m_data), other.m_capacity * sizeof(T));
        }
        other.m_data = nullptr;
        other.m_head = 0;
        other.m_size = 0;
        other.m_capacity = 0;
    }

    // Destroys the elements and frees the block; the ring is empty after.
    void release() noexcept
    {
        destroy_range(0, m_size);
        if (m_data != nullptr) {
            m_alloc.deallocate(static_cast<void*>(m_data), m_capacity * sizeof(T));
        }
        m_data = nullptr;
        m_head = 0;
        m_size = 0;
        m_capacity = 0;
    }

    T* m_data = nullptr;
    usize m_head = 0;  // the front's slot
    usize m_size = 0;
    usize m_capacity = 0;  // 0 or a power of two
    GE_NO_UNIQUE_ADDRESS Alloc m_alloc;
};

// At most N elements (a power of two), inside the ring object; one more is fatal.
template <class T, usize N>
    requires(N > 0 && (N & (N - 1)) == 0)
using FixedRingBuffer = RingBuffer<T, FixedAlloc<N * sizeof(T), alignof(T)>>;

}  // namespace ge
