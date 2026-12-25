#pragma once

// Array<T, Alloc> (F3.1, D7): the engine's growable array. One implementation
// for dynamic, small (inline) and fixed arrays: the allocator policy
// (Allocator.h) decides where the elements live.
//
//   ge::Array<int> numbers;                     // the heap, tag containers; no allocation yet
//   numbers.push_back(1);
//   ge::SmallVector<Entity, 8> picked;          // 8 inline, then the heap
//   ge::FixedArray<Plane, 6> planes;            // 6 inline; a 7th is fatal
//   ge::Array<Hit, ge::FrameAlloc> hits;        // this frame's arena (F2.4)
//   ge::Array<u8, ge::HeapAlloc<ge::MemoryTag::platform>> buffer;  // its own tag
//   void cull(ge::Span<const Plane> planes);    // functions take spans
//
// - Move-only. Copying allocates, so it is spelled out: clone(), or
//   Array(Span<const T>) to copy from any contiguous source.
// - Never allocates while empty or on construction (except from items).
// - Growth doubles the capacity, and first asks the policy to grow the block in
//   place (try_grow_in_place). The first heap block holds at least 4 elements
//   and one cache line; with an inline policy (kInlineBytes) the first block is
//   the whole inline buffer, so the array never grows inside it.
// - Trivially relocatable elements (Relocate.h) move with memcpy / memmove
//   when the array grows, inserts or erases. Array itself is trivially
//   relocatable unless its policy holds an inline buffer, so arrays of arrays
//   grow with memcpy too.
// - Growth and shrink_to_fit invalidate every pointer into the array; insert
//   and erase those at and after the position.
// - Moving steals the block when the policy can free it from the new array
//   (the heap, FrameAlloc, AllocatorRef). Otherwise (an inline buffer) it moves
//   the elements: O(n), and pointers into the source become invalid. Move
//   construction, move assignment and swap take the source's policy.
// - Indices and preconditions are checked in Debug and Development, like
//   GE_ASSERT (GE_CONTAINER_CHECK_, Span.h). Running out of memory, exceeding
//   a FixedArray, or more elements than the address space can hold is fatal in
//   every configuration (D20).
// - sizeof(Array<T>) is three pointers with a stateless policy (D7).
// - T may be incomplete where the array is declared (struct Node { Array<Node>
//   children; }), as long as it is complete where the array is used.

#include <initializer_list>
#include <type_traits>

#include "ge/base/Allocator.h"
#include "ge/base/Assert.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Relocate.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"

namespace ge {

template <class T, Allocator Alloc = HeapAlloc<MemoryTag::containers>>
class Array {
public:
    static constexpr bool kTriviallyRelocatable = TriviallyRelocatable<Alloc>;

    Array() noexcept = default;
    explicit Array(Alloc alloc) noexcept : m_alloc(ge::move(alloc)) {}
    // Copies the items. Allocates.
    explicit Array(Span<const T> items, Alloc alloc = Alloc()) noexcept : m_alloc(ge::move(alloc)) { append(items); }
    Array(std::initializer_list<T> items, Alloc alloc = Alloc()) noexcept : m_alloc(ge::move(alloc))
    {
        append(Span<const T>(items.begin(), items.size()));
    }

    Array(const Array&) = delete;
    Array& operator=(const Array&) = delete;

    Array(Array&& other) noexcept : m_alloc(ge::move(other.m_alloc)) { take_elements(other); }
    Array& operator=(Array&& other) noexcept
    {
        if (this != &other) {
            release();
            m_alloc = ge::move(other.m_alloc);
            take_elements(other);
        }
        return *this;
    }

    ~Array()
    {
        static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T> && !std::is_array_v<T>,
                      "Array elements are plain object types");
        release();
    }

    // A copy of the elements and of the policy (an inline buffer starts empty).
    // Allocates.
    [[nodiscard]] Array clone() const noexcept
    {
        Alloc alloc = m_alloc;
        Array copy(ge::move(alloc));
        copy.append(Span<const T>(m_data, m_size));
        return copy;
    }

    // --- Access -----------------------------------------------------------------------

    [[nodiscard]] T* data() noexcept { return m_data; }
    [[nodiscard]] const T* data() const noexcept { return m_data; }
    [[nodiscard]] usize size() const noexcept { return m_size; }
    [[nodiscard]] usize capacity() const noexcept { return m_capacity; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }

    [[nodiscard]] T& operator[](usize index) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "Array index {} out of range (size {})", index, m_size);
        return m_data[index];
    }
    [[nodiscard]] const T& operator[](usize index) const noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "Array index {} out of range (size {})", index, m_size);
        return m_data[index];
    }
    [[nodiscard]] T& front() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Array::front() on an empty array");
        return m_data[0];
    }
    [[nodiscard]] const T& front() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Array::front() on an empty array");
        return m_data[0];
    }
    [[nodiscard]] T& back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Array::back() on an empty array");
        return m_data[m_size - 1];
    }
    [[nodiscard]] const T& back() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Array::back() on an empty array");
        return m_data[m_size - 1];
    }

    [[nodiscard]] T* begin() noexcept { return m_data; }
    [[nodiscard]] T* end() noexcept { return m_data + m_size; }
    [[nodiscard]] const T* begin() const noexcept { return m_data; }
    [[nodiscard]] const T* end() const noexcept { return m_data + m_size; }

    [[nodiscard]] Alloc& allocator() noexcept { return m_alloc; }
    [[nodiscard]] const Alloc& allocator() const noexcept { return m_alloc; }

    // --- Adding -----------------------------------------------------------------------

    // The arguments may refer to elements of this array, also when it grows.
    template <class... Args>
    T& emplace_back(Args&&... args) noexcept
    {
        if (GE_UNLIKELY(m_size == m_capacity)) {
            const Growth growth = start_growth(m_alloc, m_data, m_size, m_capacity, 1);
            T* slot = ::new (detail::InPlace{}, static_cast<void*>(growth.data + m_size)) T(ge::forward<Args>(args)...);
            adopt(growth);
            ++m_size;
            return *slot;
        }
        T* slot = ::new (detail::InPlace{}, static_cast<void*>(m_data + m_size)) T(ge::forward<Args>(args)...);
        ++m_size;
        return *slot;
    }
    void push_back(const T& value) noexcept { emplace_back(value); }
    void push_back(T&& value) noexcept { emplace_back(ge::move(value)); }

    // Copies the items to the end. They may be elements of this array.
    void append(Span<const T> items) noexcept
    {
        const usize count = items.size();
        if (count > m_capacity - m_size) {
            grow_and_append(count, [&](T* slot) noexcept { detail::copy_construct(slot, items.data(), count); });
            return;
        }
        detail::copy_construct(m_data + m_size, items.data(), count);
        m_size += count;
    }

    // Inserts at index (0 to size()), moving the later elements up. Taken by
    // value, so the value may be an element of this array.
    T& insert(usize index, T value) noexcept
    {
        GE_CONTAINER_CHECK_(index <= m_size, "Array::insert at {} (size {})", index, m_size);
        if (m_size == m_capacity) {
            const usize capacity = next_capacity(m_capacity, m_size + 1);
            if (!try_grow_in_place(capacity)) {
                // One pass into the new block: no shift.
                const Block block = allocate_block(m_alloc, capacity);
                ::new (detail::InPlace{}, static_cast<void*>(block.data + index)) T(ge::move(value));
                detail::relocate(block.data, m_data, index);
                detail::relocate(block.data + index + 1, m_data + index, m_size - index);
                replace_block(block);
                ++m_size;
                return m_data[index];
            }
        }
        detail::relocate_overlapping(m_data + index + 1, m_data + index, m_size - index);
        T* slot = ::new (detail::InPlace{}, static_cast<void*>(m_data + index)) T(ge::move(value));
        ++m_size;
        return *slot;
    }

    // Replaces the elements with copies of the items, which must not be
    // elements of this array. Keeps the block when it is large enough.
    void assign(Span<const T> items) noexcept
    {
        GE_CONTAINER_CHECK_(items.empty() || items.data() + items.size() <= m_data
                                || items.data() >= m_data + m_capacity,
                            "Array::assign from its own elements");
        clear();
        append(items);
    }

    // --- Removing ---------------------------------------------------------------------

    void pop_back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "Array::pop_back() on an empty array");
        --m_size;
        detail::destroy(m_data + m_size, 1);
    }

    // Removes count elements from index, moving the later elements down (order kept).
    void erase(usize index, usize count = 1) noexcept
    {
        GE_CONTAINER_CHECK_(index <= m_size && count <= m_size - index, "Array::erase({}, {}) (size {})", index, count,
                            m_size);
        detail::destroy(m_data + index, count);
        detail::relocate_overlapping(m_data + index, m_data + index + count, m_size - index - count);
        m_size -= count;
    }

    // Removes the element at index by moving the last element into its place:
    // O(1), the order is not kept.
    void erase_unordered(usize index) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "Array::erase_unordered({}) (size {})", index, m_size);
        --m_size;
        detail::destroy(m_data + index, 1);
        if (index != m_size) {
            detail::relocate(m_data + index, m_data + m_size, 1);
        }
    }

    // Destroys the elements; keeps the block.
    void clear() noexcept
    {
        detail::destroy(m_data, m_size);
        m_size = 0;
    }

    // --- Capacity ---------------------------------------------------------------------

    // Makes room for capacity elements in total, without adding any.
    void reserve(usize capacity) noexcept
    {
        if (capacity > m_capacity) {
            reallocate(capacity);
        }
    }

    // Grows with value-initialized elements (zero for numbers), or shrinks.
    void resize(usize new_size) noexcept
    {
        resize_with(new_size, [](T* slot, usize count) noexcept {
            for (T* const last = slot + count; slot != last; ++slot) {
                ::new (detail::InPlace{}, static_cast<void*>(slot)) T();
            }
        });
    }
    // Grows with copies of value (which may be an element of this array), or shrinks.
    void resize(usize new_size, const T& value) noexcept
    {
        resize_with(new_size, [&](T* slot, usize count) noexcept {
            for (T* const last = slot + count; slot != last; ++slot) {
                ::new (detail::InPlace{}, static_cast<void*>(slot)) T(value);
            }
        });
    }
    // Grows with elements left uninitialized, for a buffer about to be
    // overwritten (a file read, a decoder's output), or shrinks.
    void resize_for_overwrite(usize new_size) noexcept
        requires std::is_trivially_default_constructible_v<T>
    {
        resize_with(new_size, [](T*, usize) noexcept {});
    }

    // Gives back unused capacity: frees the block when empty, otherwise moves
    // the elements to a block of exactly size() (or back into an inline
    // buffer). Does nothing for elements already inside the policy's buffer.
    void shrink_to_fit() noexcept
    {
        if (m_size == m_capacity) {
            return;
        }
        if (m_size == 0) {
            release();
            return;
        }
        if (!m_alloc.can_transfer(static_cast<const void*>(m_data))) {
            return;
        }
        const Block block = allocate_block(m_alloc, m_size);
        detail::relocate(block.data, m_data, m_size);
        replace_block(block);
    }

    void swap(Array& other) noexcept
    {
        Array tmp(ge::move(other));
        other = ge::move(*this);
        *this = ge::move(tmp);
    }

private:
    struct Block {
        T* data;
        usize capacity;
    };

    // Functions, not constants: they use sizeof(T), and T may still be
    // incomplete where the class is instantiated.
    static constexpr usize max_capacity() noexcept { return (~usize{0} >> 1) / sizeof(T); }
    static constexpr usize inline_capacity() noexcept
    {
        if constexpr (requires { Alloc::kInlineBytes; }) {
            return Alloc::kInlineBytes / sizeof(T);
        } else {
            return 0;
        }
    }
    static constexpr usize first_capacity() noexcept
    {
        if constexpr (inline_capacity() != 0) {
            return inline_capacity();
        } else {
            return GE_CACHE_LINE / sizeof(T) > 4 ? GE_CACHE_LINE / sizeof(T) : 4;
        }
    }

    [[noreturn]] GE_COLD GE_NOINLINE static void capacity_overflow() noexcept
    {
        detail::fatal_error("Fatal: Array: more elements than the address space can hold");
    }

    // The capacity to grow to from capacity, for at least required elements.
    [[nodiscard]] static usize next_capacity(usize capacity, usize required) noexcept
    {
        if (GE_UNLIKELY(required > max_capacity())) {
            capacity_overflow();
        }
        const usize grown = capacity == 0    ? first_capacity()
            : capacity <= max_capacity() / 2 ? capacity * 2
                                             : max_capacity();
        return grown > required ? grown : required;
    }

    // The policy as the static helpers take it: a copy when it is stateless (an
    // empty object, so passing it hands out no address), a reference otherwise.
    using PolicyArg = std::conditional_t<std::is_empty_v<Alloc> && std::is_trivially_copyable_v<Alloc>, Alloc, Alloc&>;

    // A new block for at least capacity elements; with an inline policy, at
    // least the whole inline buffer.
    [[nodiscard]] static Block allocate_block(PolicyArg alloc, usize capacity) noexcept
    {
        if (GE_UNLIKELY(capacity > max_capacity())) {
            capacity_overflow();
        }
        if constexpr (inline_capacity() != 0) {
            capacity = capacity > inline_capacity() ? capacity : inline_capacity();
        }
        return {static_cast<T*>(alloc.allocate(capacity * sizeof(T), alignof(T))), capacity};
    }

    // The slow path of adding count elements to a full array, in two halves
    // around building the new elements (which may refer to the current ones,
    // so those must not have moved yet). Static and not inlined: they never see
    // `this`, so in a loop of push_back calls the array's fields stay in
    // registers instead of being stored and reloaded on every call.
    struct Growth {
        T* data;
        usize capacity;
        bool moved;  // a new block: the current elements still have to move there
    };
    GE_NOINLINE static Growth start_growth(PolicyArg alloc, T* data, usize size, usize capacity, usize count) noexcept
    {
        if (GE_UNLIKELY(count > max_capacity() - size)) {
            capacity_overflow();
        }
        const usize target = next_capacity(capacity, size + count);
        if (data != nullptr
            && alloc.try_grow_in_place(static_cast<void*>(data), capacity * sizeof(T), target * sizeof(T))) {
            return {data, target, false};
        }
        const Block block = allocate_block(alloc, target);
        return {block.data, block.capacity, true};
    }
    GE_NOINLINE static void finish_growth(PolicyArg alloc, T* to, T* from, usize size, usize capacity) noexcept
    {
        detail::relocate(to, from, size);
        if (from != nullptr) {
            alloc.deallocate(static_cast<void*>(from), capacity * sizeof(T));
        }
    }
    // Takes the grown block, moving the elements first if it is a new one.
    void adopt(const Growth& growth) noexcept
    {
        if (growth.moved) {
            finish_growth(m_alloc, growth.data, m_data, m_size, m_capacity);
        }
        m_data = growth.data;
        m_capacity = growth.capacity;
    }

    [[nodiscard]] bool try_grow_in_place(usize capacity) noexcept
    {
        if (m_data != nullptr
            && m_alloc.try_grow_in_place(static_cast<void*>(m_data), m_capacity * sizeof(T), capacity * sizeof(T))) {
            m_capacity = capacity;
            return true;
        }
        return false;
    }

    // Frees the current block (its elements already moved out) and takes block.
    void replace_block(const Block& block) noexcept
    {
        if (m_data != nullptr) {
            m_alloc.deallocate(static_cast<void*>(m_data), m_capacity * sizeof(T));
        }
        m_data = block.data;
        m_capacity = block.capacity;
    }

    GE_NOINLINE void reallocate(usize capacity) noexcept
    {
        if (GE_UNLIKELY(capacity > max_capacity())) {
            capacity_overflow();
        }
        if (try_grow_in_place(capacity)) {
            return;
        }
        const Block block = allocate_block(m_alloc, capacity);
        detail::relocate(block.data, m_data, m_size);
        replace_block(block);
    }

    // Adds count elements at the end when they don't fit: construct(slot)
    // builds them at slot, before the current elements move.
    template <class Construct>
    void grow_and_append(usize count, const Construct& construct) noexcept
    {
        const Growth growth = start_growth(m_alloc, m_data, m_size, m_capacity, count);
        construct(growth.data + m_size);
        adopt(growth);
        m_size += count;
    }

    template <class Construct>
    void resize_with(usize new_size, const Construct& construct) noexcept
    {
        if (new_size <= m_size) {
            detail::destroy(m_data + new_size, m_size - new_size);
            m_size = new_size;
            return;
        }
        const usize count = new_size - m_size;
        if (new_size > m_capacity) {
            grow_and_append(count, [&](T* slot) noexcept { construct(slot, count); });
            return;
        }
        construct(m_data + m_size, count);
        m_size = new_size;
    }

    // Takes other's elements; this array is empty and already has other's
    // policy. can_transfer is asked of other's policy: the block is its.
    void take_elements(Array& other) noexcept
    {
        if (other.m_data == nullptr) {
            return;
        }
        if (other.m_alloc.can_transfer(static_cast<const void*>(other.m_data))) {
            m_data = other.m_data;
            m_size = other.m_size;
            m_capacity = other.m_capacity;
        } else {
            if (other.m_size != 0) {
                const Block block = allocate_block(m_alloc, other.m_size);
                detail::relocate(block.data, other.m_data, other.m_size);
                m_data = block.data;
                m_size = other.m_size;
                m_capacity = block.capacity;
            }
            other.m_alloc.deallocate(static_cast<void*>(other.m_data), other.m_capacity * sizeof(T));
        }
        other.m_data = nullptr;
        other.m_size = 0;
        other.m_capacity = 0;
    }

    // Destroys the elements and frees the block; the array is empty after.
    void release() noexcept
    {
        detail::destroy(m_data, m_size);
        if (m_data != nullptr) {
            m_alloc.deallocate(static_cast<void*>(m_data), m_capacity * sizeof(T));
        }
        m_data = nullptr;
        m_size = 0;
        m_capacity = 0;
    }

    T* m_data = nullptr;
    usize m_size = 0;
    usize m_capacity = 0;
    GE_NO_UNIQUE_ADDRESS Alloc m_alloc;
};

// N elements inside the array object, then Fallback (the heap, tag containers).
template <class T, usize N, class Fallback = HeapAlloc<MemoryTag::containers>>
using SmallVector = Array<T, InlineAlloc<N * sizeof(T), alignof(T), Fallback>>;

// At most N elements, inside the array object; one more is fatal.
template <class T, usize N>
using FixedArray = Array<T, FixedAlloc<N * sizeof(T), alignof(T)>>;

}  // namespace ge
