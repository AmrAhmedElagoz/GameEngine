// F3.2: BitArray<Alloc> and FixedBitArray (D6).
//
// Every operation is compared with a plain array of bools; the counting heap
// (container_probes.h) checks that every byte comes back. The bits past size()
// must stay zero after every operation: the word-wise queries rely on it.

#include <doctest/doctest.h>

#include <vector>

#include "container_probes.h"
#include "ge/base/BitArray.h"
#include "ge/test/DeathTest.h"

using ge::BitArray;
using ge::usize;
using namespace ge_test;

namespace {

// The bits past size() in the last word are zero.
template <class B>
bool tail_is_clear(const B& bits)
{
    const auto words = bits.words();
    if (bits.size() % 64 == 0) {
        return true;
    }
    return (words.back() >> (bits.size() % 64)) == 0;
}

template <class B>
bool same_as(const B& bits, const std::vector<bool>& expected)
{
    if (bits.size() != expected.size()) {
        return false;
    }
    for (usize i = 0; i < expected.size(); ++i) {
        if (bits[i] != expected[i]) {
            return false;
        }
    }
    return tail_is_clear(bits);
}

static_assert(ge::TriviallyRelocatable<BitArray<>>);
static_assert(!ge::TriviallyRelocatable<ge::FixedBitArray<128>>);

}  // namespace

TEST_CASE("BitArray: an empty bit array never allocates")
{
    HeapScope heap;
    BitArray<CountingHeap> bits;
    CHECK(bits.empty());
    CHECK(bits.none());
    CHECK(bits.all());
    CHECK(bits.count() == 0);
    CHECK(bits.find_first_set() == bits.kNotFound);
    CHECK(bits.find_first_clear() == bits.kNotFound);
    CHECK(heap.table.empty());
}

TEST_CASE("BitArray: set, reset, flip and test, across word boundaries")
{
    HeapScope heap;
    BitArray<CountingHeap> bits(130);
    std::vector<bool> expected(130);
    CHECK(bits.capacity() == 512);  // one cache line of words
    for (const usize i : {usize{0}, usize{1}, usize{63}, usize{64}, usize{127}, usize{128}, usize{129}}) {
        bits.set(i);
        expected[i] = true;
    }
    CHECK(same_as(bits, expected));
    bits.reset(64);
    expected[64] = false;
    bits.flip(2);
    expected[2] = true;
    bits.flip(129);
    expected[129] = false;
    bits.set(100, true);
    expected[100] = true;
    bits.set(0, false);
    expected[0] = false;
    CHECK(same_as(bits, expected));
    CHECK(bits.count() == 6);
}

TEST_CASE("BitArray: resize keeps the bits past size() clear")
{
    HeapScope heap;
    BitArray<CountingHeap> bits(70, true);
    CHECK(bits.count() == 70);
    CHECK(bits.all());
    CHECK(tail_is_clear(bits));

    bits.resize(65);  // shrink inside the second word
    CHECK(bits.count() == 65);
    CHECK(tail_is_clear(bits));
    bits.resize(100);  // grow with false: the bits 65..99 were cleared on shrink
    CHECK(bits.count() == 65);
    CHECK(!bits.test(65));
    bits.resize(200, true);  // grow with true, through the rest of a word and new ones
    CHECK(bits.count() == 165);
    CHECK(!bits.test(99));
    CHECK(bits.test(100));
    CHECK(bits.test(199));
    CHECK(tail_is_clear(bits));

    bits.set_all();
    CHECK(bits.count() == 200);
    CHECK(tail_is_clear(bits));
    bits.reset_all();
    CHECK(bits.none());
    bits.clear();
    CHECK(bits.empty());
    CHECK(bits.capacity() >= 200);
}

TEST_CASE("BitArray: push_back and pop_back")
{
    HeapScope heap;
    BitArray<CountingHeap> bits;
    std::vector<bool> expected;
    for (int i = 0; i < 300; ++i) {
        const bool value = i % 3 == 0;
        bits.push_back(value);
        expected.push_back(value);
    }
    CHECK(same_as(bits, expected));
    for (int i = 0; i < 130; ++i) {
        bits.pop_back();
        expected.pop_back();
    }
    CHECK(same_as(bits, expected));
    bits.push_back(true);  // into a word whose old bits pop_back cleared
    expected.push_back(true);
    CHECK(same_as(bits, expected));
}

TEST_CASE("BitArray: find_first_set and find_first_clear, from any position")
{
    BitArray<> bits(200);
    CHECK(bits.find_first_set() == bits.kNotFound);
    CHECK(bits.find_first_clear() == 0);
    bits.set(5);
    bits.set(70);
    bits.set(199);
    CHECK(bits.find_first_set() == 5);
    CHECK(bits.find_first_set(5) == 5);
    CHECK(bits.find_first_set(6) == 70);
    CHECK(bits.find_first_set(71) == 199);
    CHECK(bits.find_first_set(200) == bits.kNotFound);

    bits.set_all();
    CHECK(bits.find_first_clear() == bits.kNotFound);  // the zero tail is not a clear bit
    bits.reset(130);
    CHECK(bits.find_first_clear() == 130);
    CHECK(bits.find_first_clear(131) == bits.kNotFound);

    // The loop from the header comment.
    BitArray<> sparse(1000);
    for (usize i = 7; i < 1000; i += 97) {
        sparse.set(i);
    }
    usize visits = 0;
    for (usize i = sparse.find_first_set(); i != sparse.kNotFound; i = sparse.find_first_set(i + 1)) {
        CHECK(i % 97 == 7);
        ++visits;
    }
    CHECK(visits == sparse.count());
}

TEST_CASE("BitArray: for_each_set visits the set bits in order")
{
    BitArray<> bits(300);
    const usize set[] = {0, 3, 63, 64, 65, 191, 192, 299};
    for (const usize i : set) {
        bits.set(i);
    }
    std::vector<usize> seen;
    bits.for_each_set([&](usize i) { seen.push_back(i); });
    CHECK(seen == std::vector<usize>(std::begin(set), std::end(set)));
}

TEST_CASE("BitArray: &=, |=, ^= and ==")
{
    BitArray<> a(100);
    BitArray<> b(100);
    a.set(1);
    a.set(70);
    b.set(70);
    b.set(99);
    BitArray<> both = a.clone();
    both &= b;
    CHECK(both.count() == 1);
    CHECK(both.test(70));
    BitArray<> either = a.clone();
    either |= b;
    CHECK(either.count() == 3);
    BitArray<> one = a.clone();
    one ^= b;
    CHECK(one.count() == 2);
    CHECK(!one.test(70));
    CHECK(a == a.clone());
    CHECK(!(a == b));
    CHECK(!(BitArray<>(100) == BitArray<>(101)));
}

TEST_CASE("BitArray: clone, move; every byte comes back")
{
    HeapScope heap;
    BitArray<CountingHeap> a(1000);
    a.set(999);
    BitArray<CountingHeap> b = a.clone();
    CHECK(b.test(999));
    BitArray<CountingHeap> c(ge::move(a));
    CHECK(a.empty());
    CHECK(c.test(999));
    for (int i = 0; i < 5000; ++i) {
        c.push_back(true);
    }
    a = ge::move(b);
    CHECK(a.count() == 1);
    CHECK(heap.table.size() == 2);
}

TEST_CASE("FixedBitArray: up to N bits inside the object; moving copies them")
{
    ge::FixedBitArray<128> signature(128);
    CHECK(signature.capacity() == 128);
    const auto* object = reinterpret_cast<const unsigned char*>(&signature);
    const auto* words = reinterpret_cast<const unsigned char*>(signature.words().data());
    CHECK((words >= object && words < object + sizeof(signature)));
    signature.set(127);
    ge::FixedBitArray<128> required(128);
    required.set(127);
    ge::FixedBitArray<128> common = signature.clone();
    common &= required;
    CHECK(common == required);
    ge::FixedBitArray<128> moved(ge::move(signature));
    CHECK(moved.test(127));
    CHECK(signature.empty());
}

#if GE_ENABLE_ASSERTS
TEST_CASE("BitArray: indices and sizes are checked; too many bits is fatal")
{
    BitArray<> bits(10);
    GE_EXPECT_DEATH(static_cast<void>(bits.test(10)), "BitArray index 10 out of range (size 10)");
    GE_EXPECT_DEATH(bits.set(10), "BitArray index 10 out of range (size 10)");
    GE_EXPECT_DEATH(BitArray<>().pop_back(), "BitArray::pop_back() on an empty bit array");
    BitArray<> other(11);
    GE_EXPECT_DEATH(bits &= other, "BitArray &= of 10 and 11 bits");
#    if !defined(GE_TEST_SANITIZED)
    // 2^61 bytes: the heap's fatal path. Under ASan and TSan the system allocator
    // they replace stops the program first, with its own report.
    GE_EXPECT_DEATH(bits.reserve(~usize{0}), "HeapAlloc: cannot allocate");
#    endif
    ge::FixedBitArray<64> fixed(64);
    GE_EXPECT_DEATH(fixed.push_back(true), "FixedAlloc: cannot allocate");
}
#endif
