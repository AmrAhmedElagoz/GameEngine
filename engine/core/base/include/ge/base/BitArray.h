#pragma once

// BitArray<Alloc> (F3.2, D6): a growable array of bits, packed in 64-bit words.
//
//   ge::BitArray<> visible(entity_count);         // all false; the heap, tag containers
//   visible.set(42);
//   if (visible[42]) { ... }
//   visible.for_each_set([&](ge::usize i) { draw(i); });          // in index order
//   for (ge::usize i = free.find_first_set(); i != free.kNotFound; i = free.find_first_set(i + 1)) { ... }
//   ge::FixedBitArray<128> signature(128);        // up to 128 bits inside the object
//   ge::FixedBitArray<128> common = signature.clone();
//   common &= required;                           // also |= and ^=
//   const bool matches = common == required;
//
// - Bits past size() in the last word are always zero, so count(), any(),
//   find_first_set() and the bitwise operators work a word at a time, with
//   POPCNT and TZCNT (Bits.h).
// - Move-only; clone() copies. Never allocates while empty. Grows like Array:
//   the word count doubles, try_grow_in_place first, the first heap block is a
//   cache line (512 bits), an inline policy's whole buffer at once. Trivially
//   relocatable unless its policy holds an inline buffer. (Its own storage, not
//   an Array<u64>: Array.h would put this header at the 50 ms budget, plan 2.2.)
// - Indices and equal sizes for the bitwise operators are checked in Debug and
//   Development (GE_CONTAINER_CHECK_, Span.h).

#include "ge/base/Allocator.h"
#include "ge/base/Bits.h"
#include "ge/base/Compiler.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Relocate.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"

namespace ge {

template <Allocator Alloc = HeapAlloc<MemoryTag::containers>>
class BitArray {
public:
    using Word = u64;
    static constexpr usize kWordBits = 64;
    static constexpr usize kNotFound = ~usize{0};
    static constexpr bool kTriviallyRelocatable = TriviallyRelocatable<Alloc>;

    BitArray() noexcept = default;
    explicit BitArray(Alloc alloc) noexcept : m_alloc(ge::move(alloc)) {}
    // size bits, each value. Allocates.
    explicit BitArray(usize size, bool value = false, Alloc alloc = Alloc()) noexcept : m_alloc(ge::move(alloc))
    {
        resize(size, value);
    }

    BitArray(const BitArray&) = delete;
    BitArray& operator=(const BitArray&) = delete;

    BitArray(BitArray&& other) noexcept : m_alloc(ge::move(other.m_alloc)) { take_words(other); }
    BitArray& operator=(BitArray&& other) noexcept
    {
        if (this != &other) {
            release();
            m_alloc = ge::move(other.m_alloc);
            take_words(other);
        }
        return *this;
    }

    ~BitArray() { release(); }

    // A copy of the bits and of the policy (an inline buffer starts empty). Allocates.
    [[nodiscard]] BitArray clone() const noexcept
    {
        Alloc alloc = m_alloc;
        BitArray copy(ge::move(alloc));
        copy.reserve(m_size);
        copy_words(copy.m_words, m_words, word_count());
        copy.m_size = m_size;
        return copy;
    }

    // --- Access -----------------------------------------------------------------------

    [[nodiscard]] usize size() const noexcept { return m_size; }
    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }
    // Bits it can hold before it grows.
    [[nodiscard]] usize capacity() const noexcept { return m_capacity * kWordBits; }

    [[nodiscard]] bool test(usize index) const noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "BitArray index {} out of range (size {})", index, m_size);
        return ((m_words[index / kWordBits] >> (index % kWordBits)) & 1) != 0;
    }
    [[nodiscard]] bool operator[](usize index) const noexcept { return test(index); }

    // The words, low bit first; the bits past size() are zero.
    [[nodiscard]] Span<const Word> words() const noexcept { return Span<const Word>(m_words, word_count()); }

    [[nodiscard]] Alloc& allocator() noexcept { return m_alloc; }
    [[nodiscard]] const Alloc& allocator() const noexcept { return m_alloc; }

    // --- Changing bits ----------------------------------------------------------------

    void set(usize index) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "BitArray index {} out of range (size {})", index, m_size);
        m_words[index / kWordBits] |= bit(index);
    }
    void set(usize index, bool value) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "BitArray index {} out of range (size {})", index, m_size);
        Word& word = m_words[index / kWordBits];
        word = (word & ~bit(index)) | (Word{value} << (index % kWordBits));
    }
    void reset(usize index) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "BitArray index {} out of range (size {})", index, m_size);
        m_words[index / kWordBits] &= ~bit(index);
    }
    void flip(usize index) noexcept
    {
        GE_CONTAINER_CHECK_(index < m_size, "BitArray index {} out of range (size {})", index, m_size);
        m_words[index / kWordBits] ^= bit(index);
    }

    void set_all() noexcept
    {
        fill_words(0, word_count(), ~Word{0});
        clear_tail();
    }
    void reset_all() noexcept { fill_words(0, word_count(), 0); }

    // Combines with other bit by bit; the sizes must be equal.
    BitArray& operator&=(const BitArray& other) noexcept
    {
        GE_CONTAINER_CHECK_(m_size == other.m_size, "BitArray &= of {} and {} bits", m_size, other.m_size);
        for (usize i = 0, n = word_count(); i < n; ++i) {
            m_words[i] &= other.m_words[i];
        }
        return *this;
    }
    BitArray& operator|=(const BitArray& other) noexcept
    {
        GE_CONTAINER_CHECK_(m_size == other.m_size, "BitArray |= of {} and {} bits", m_size, other.m_size);
        for (usize i = 0, n = word_count(); i < n; ++i) {
            m_words[i] |= other.m_words[i];
        }
        return *this;
    }
    BitArray& operator^=(const BitArray& other) noexcept
    {
        GE_CONTAINER_CHECK_(m_size == other.m_size, "BitArray ^= of {} and {} bits", m_size, other.m_size);
        for (usize i = 0, n = word_count(); i < n; ++i) {
            m_words[i] ^= other.m_words[i];
        }
        return *this;
    }

    // --- Size -------------------------------------------------------------------------

    void push_back(bool value) noexcept
    {
        if (m_size % kWordBits == 0) {
            if (GE_UNLIKELY(m_size / kWordBits == m_capacity)) {
                grow(m_size / kWordBits + 1);
            }
            m_words[m_size / kWordBits] = 0;
        }
        m_words[m_size / kWordBits] |= Word{value} << (m_size % kWordBits);
        ++m_size;
    }
    void pop_back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "BitArray::pop_back() on an empty bit array");
        --m_size;
        m_words[m_size / kWordBits] &= ~bit(m_size);
    }

    // Grows with value, or shrinks.
    void resize(usize size, bool value = false) noexcept
    {
        const usize old_words = word_count();
        const usize words = words_for(size);
        if (size > m_size) {
            if (words > m_capacity) {
                grow(words);
            }
            if (value && m_size % kWordBits != 0) {
                m_words[old_words - 1] |= ~Word{0} << (m_size % kWordBits);  // the rest of the last word
            }
            fill_words(old_words, words, value ? ~Word{0} : Word{0});
        }
        m_size = size;
        clear_tail();
    }
    // Makes room for bits in total.
    void reserve(usize bits) noexcept
    {
        if (words_for(bits) > m_capacity) {
            grow(words_for(bits));
        }
    }
    // Size 0; keeps the block.
    void clear() noexcept { m_size = 0; }

    // --- Queries ----------------------------------------------------------------------

    // The number of set bits.
    [[nodiscard]] usize count() const noexcept
    {
        usize total = 0;
        for (usize i = 0, n = word_count(); i < n; ++i) {
            total += static_cast<usize>(popcount(m_words[i]));
        }
        return total;
    }
    [[nodiscard]] bool any() const noexcept
    {
        for (usize i = 0, n = word_count(); i < n; ++i) {
            if (m_words[i] != 0) {
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] bool none() const noexcept { return !any(); }
    // True for an empty bit array.
    [[nodiscard]] bool all() const noexcept
    {
        const usize full = m_size / kWordBits;
        for (usize i = 0; i < full; ++i) {
            if (m_words[i] != ~Word{0}) {
                return false;
            }
        }
        return m_size % kWordBits == 0 || m_words[full] == tail_mask();
    }

    // The first set bit at or after from, or kNotFound.
    [[nodiscard]] usize find_first_set(usize from = 0) const noexcept
    {
        if (from >= m_size) {
            return kNotFound;
        }
        const usize words = word_count();
        usize w = from / kWordBits;
        Word word = m_words[w] & (~Word{0} << (from % kWordBits));
        for (;;) {
            if (word != 0) {
                return w * kWordBits + static_cast<usize>(countr_zero(word));
            }
            if (++w == words) {
                return kNotFound;
            }
            word = m_words[w];
        }
    }
    // The first clear bit at or after from, or kNotFound.
    [[nodiscard]] usize find_first_clear(usize from = 0) const noexcept
    {
        if (from >= m_size) {
            return kNotFound;
        }
        const usize words = word_count();
        usize w = from / kWordBits;
        Word word = ~m_words[w] & (~Word{0} << (from % kWordBits));
        for (;;) {
            if (word != 0) {
                const usize index = w * kWordBits + static_cast<usize>(countr_zero(word));
                return index < m_size ? index : kNotFound;  // the zero tail reads as clear
            }
            if (++w == words) {
                return kNotFound;
            }
            word = ~m_words[w];
        }
    }

    // Calls fn(index) for every set bit, in increasing order. fn must not change
    // the bit array.
    template <class Fn>
    void for_each_set(Fn&& fn) const noexcept
    {
        for (usize w = 0, n = word_count(); w < n; ++w) {
            for (Word word = m_words[w]; word != 0; word &= word - 1) {
                fn(w * kWordBits + static_cast<usize>(countr_zero(word)));
            }
        }
    }

    // Equal sizes and equal bits.
    [[nodiscard]] bool operator==(const BitArray& other) const noexcept
    {
        if (m_size != other.m_size) {
            return false;
        }
        for (usize i = 0, n = word_count(); i < n; ++i) {
            if (m_words[i] != other.m_words[i]) {
                return false;
            }
        }
        return true;
    }

private:
    [[nodiscard]] static constexpr usize words_for(usize bits) noexcept
    {
        return bits / kWordBits + (bits % kWordBits != 0);
    }
    [[nodiscard]] static constexpr Word bit(usize index) noexcept { return Word{1} << (index % kWordBits); }
    static constexpr usize max_words() noexcept { return (~usize{0} >> 1) / sizeof(Word); }
    static constexpr usize first_capacity() noexcept
    {
        if constexpr (requires { Alloc::kInlineBytes; }) {
            return Alloc::kInlineBytes / sizeof(Word);
        } else {
            return GE_CACHE_LINE / sizeof(Word);
        }
    }

    [[nodiscard]] usize word_count() const noexcept { return words_for(m_size); }
    // The used bits of the last word (all of them when it is full).
    [[nodiscard]] Word tail_mask() const noexcept
    {
        return m_size % kWordBits == 0 ? ~Word{0} : (Word{1} << (m_size % kWordBits)) - 1;
    }
    void clear_tail() noexcept
    {
        if (m_size % kWordBits != 0) {
            m_words[m_size / kWordBits] &= tail_mask();
        }
    }
    void fill_words(usize first, usize last, Word value) noexcept
    {
        for (usize i = first; i < last; ++i) {
            m_words[i] = value;
        }
    }
    static void copy_words(Word* to, const Word* from, usize count) noexcept
    {
        for (usize i = 0; i < count; ++i) {
            to[i] = from[i];
        }
    }

    // Grows to hold at least words words, like Array: double, in place if the
    // policy can, else a new block. Not inlined: the callers' fast paths stay small.
    GE_NOINLINE void grow(usize words) noexcept
    {
        // No overflow check: even ~usize{0} bits is 2^58 words, under max_words(),
        // and a block that large fails as an allocation (fatal, D20).
        usize capacity = m_capacity == 0    ? first_capacity()
            : m_capacity <= max_words() / 2 ? m_capacity * 2
                                            : max_words();
        capacity = capacity > words ? capacity : words;
        if (m_words != nullptr
            && m_alloc.try_grow_in_place(m_words, m_capacity * sizeof(Word), capacity * sizeof(Word))) {
            m_capacity = capacity;
            return;
        }
        if constexpr (requires { Alloc::kInlineBytes; }) {
            capacity = capacity > first_capacity() ? capacity : first_capacity();
        }
        Word* block = static_cast<Word*>(m_alloc.allocate(capacity * sizeof(Word), alignof(Word)));
        copy_words(block, m_words, word_count());
        if (m_words != nullptr) {
            m_alloc.deallocate(m_words, m_capacity * sizeof(Word));
        }
        m_words = block;
        m_capacity = capacity;
    }

    // Takes other's words; this bit array is empty and already has other's policy.
    void take_words(BitArray& other) noexcept
    {
        if (other.m_words == nullptr) {
            return;
        }
        if (other.m_alloc.can_transfer(other.m_words)) {
            m_words = other.m_words;
            m_capacity = other.m_capacity;
            m_size = other.m_size;
        } else {
            if (other.m_size != 0) {
                grow(other.word_count());
                copy_words(m_words, other.m_words, other.word_count());
                m_size = other.m_size;
            }
            other.m_alloc.deallocate(other.m_words, other.m_capacity * sizeof(Word));
        }
        other.m_words = nullptr;
        other.m_capacity = 0;
        other.m_size = 0;
    }

    void release() noexcept
    {
        if (m_words != nullptr) {
            m_alloc.deallocate(m_words, m_capacity * sizeof(Word));
        }
        m_words = nullptr;
        m_capacity = 0;
        m_size = 0;
    }

    Word* m_words = nullptr;
    usize m_size = 0;      // in bits
    usize m_capacity = 0;  // in words
    GE_NO_UNIQUE_ADDRESS Alloc m_alloc;
};

// Up to N bits inside the object; more is fatal. Starts empty: BitArray(N) for N bits.
template <usize N>
using FixedBitArray = BitArray<FixedAlloc<(N + 63) / 64 * sizeof(u64), alignof(u64)>>;

}  // namespace ge
