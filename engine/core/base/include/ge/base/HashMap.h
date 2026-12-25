#pragma once

// HashMap<K, V, Alloc> and HashSet<K, Alloc> (F3.3, D6): the engine's hash
// containers. The engine owns the API; ankerl::unordered_dense is the phase 1
// backend, a private member that appears in no signature, return type or public
// typedef, so a faster backend (D6: an own SIMD Swiss table, if it wins the
// benchmark) replaces it in this file alone.
//
//   ge::HashMap<EntityId, Transform> transforms;  // the heap, tag containers
//   transforms.insert(id, transform);            // false if id is already there
//   if (Transform* t = transforms.find(id)) { ... }
//   transforms[id].position = p;                 // adds a default Transform if missing
//   transforms.erase(id);
//   for (auto [key, value] : transforms) { ... }                  // unspecified order
//   transforms.erase_if([](const EntityId&, Transform& t) { return t.dead; });
//   transforms.for_each_sorted([&](const EntityId& id, const Transform& t) { ... });  // by key
//   ge::HashSet<AssetId> loaded;
//
// What the API promises, and what it does not, so that the next backend can
// keep it (D6):
// - Pointers and references to elements are NOT stable: an insert can move
//   every element, an erase moves one. Look an element up again after either.
// - Iteration order is unspecified, and may change between versions. Code whose
//   results must not depend on it (simulation, cooked data, D26) iterates with
//   for_each_sorted, which visits the keys in operator< order.
// - Erasing while iterating: erase_if. A plain erase inside a loop over the map
//   is not allowed.
// - Keys are hashed with ge::hash (Hash.h): integers, enums and pointers have it;
//   another key type provides `ge::u64 hash(const T&) noexcept` in its namespace,
//   found by argument-dependent lookup. The hash is marked avalanching, so the
//   backend uses it as is, with no mixing of its own.
// - Lookups by another type (find, contains, erase): a type that converts to the
//   key implicitly is converted (int on a u64 map); one that does not (a string
//   view on a string map, F3.6) is looked up as is, and must hash and compare
//   equal to the keys it matches.
// - Move-only; clone() copies. The allocator policy may be stateless (the heap,
//   FrameAlloc) or a reference (AllocatorRef, StackAlloc); a policy with an inline
//   buffer cannot be used. Every block goes through the policy, so tags count it.
// - Not thread-safe. Running out of memory is fatal (D20), and so is reaching the
//   backend's limit of elements.
//
// An opt-in heavy header (D19): it includes the backend and much of the standard
// library, so it is included only where a hash container is used, never from
// another public base header.

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <concepts>
#include <type_traits>
#include <utility>

#include "ge/base/Allocator.h"
#include "ge/base/Array.h"
#include "ge/base/Hash.h"
#include "ge/base/MemoryTag.h"
#include "ge/base/Types.h"
#include "ge/base/Utility.h"

namespace ge {
namespace detail {

// Whether two policies hand out and free the same memory.
template <class Alloc>
[[nodiscard]] bool same_policy(const Alloc& a, const Alloc& b) noexcept
{
    if constexpr (std::is_empty_v<Alloc>) {
        return true;
    } else if constexpr (requires { a.allocator(); }) {  // AllocatorRef
        return &a.allocator() == &b.allocator();
    } else if constexpr (requires { a.arena(); }) {  // StackAlloc
        return &a.arena() == &b.arena();
    } else {
        static_assert(!sizeof(Alloc*), "HashMap: a stateful policy needs allocator() or arena() to compare");
        return false;
    }
}

// A standard allocator over an engine policy, as the backend wants one.
template <class T, class Alloc>
class HashAllocator {
public:
    using value_type = T;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::bool_constant<std::is_empty_v<Alloc>>;

    HashAllocator() noexcept = default;
    explicit HashAllocator(Alloc alloc) noexcept : m_alloc(ge::move(alloc)) {}
    template <class U>
    HashAllocator(const HashAllocator<U, Alloc>& other) noexcept : m_alloc(other.policy())
    {
    }

    [[nodiscard]] T* allocate(usize count) noexcept
    {
        return static_cast<T*>(m_alloc.allocate(count * sizeof(T), alignof(T)));
    }
    void deallocate(T* ptr, usize count) noexcept { m_alloc.deallocate(ptr, count * sizeof(T)); }

    [[nodiscard]] const Alloc& policy() const noexcept { return m_alloc; }

    template <class U>
    [[nodiscard]] bool operator==(const HashAllocator<U, Alloc>& other) const noexcept
    {
        return same_policy(m_alloc, other.policy());
    }

private:
    GE_NO_UNIQUE_ADDRESS Alloc m_alloc;
};

namespace hash_lookup {

// ge::hash, or the key type's own hash, found by argument-dependent lookup.
using ge::hash;

template <class K>
concept Hashable = requires(const K& key) {
    { hash(key) } -> std::same_as<u64>;
};

template <Hashable K>
[[nodiscard]] GE_FORCEINLINE u64 call(const K& key) noexcept
{
    return hash(key);
}

}  // namespace hash_lookup

// ge::hash for the backend: transparent (lookups by other types) and avalanching
// (used as is). Constrained, so that HashKey and HashLookup see a type without a
// hash as unhashable instead of failing inside the backend.
struct KeyHash {
    using is_transparent = void;
    using is_avalanching = void;

    template <hash_lookup::Hashable K>
    [[nodiscard]] GE_FORCEINLINE u64 operator()(const K& key) const noexcept
    {
        return hash_lookup::call(key);
    }
};

struct KeyEqual {
    using is_transparent = void;

    template <class A, class B>
    [[nodiscard]] bool operator()(const A& a, const B& b) const noexcept
    {
        return a == b;
    }
};

template <class Alloc>
concept HashPolicy = Allocator<Alloc> && !requires { Alloc::kInlineBytes; };

}  // namespace detail

// A key type: hashed by ge::hash (or its own hash, by ADL) and compared with ==.
template <class K>
concept HashKey = requires(const K& key) {
    { detail::KeyHash{}(key) } -> std::same_as<u64>;
    { key == key } -> std::convertible_to<bool>;
};

// A type to look up K by without converting: hashes and compares like K.
template <class Q, class K>
concept HashLookup = !std::is_convertible_v<const Q&, const K&> && requires(const Q& q, const K& key) {
    { detail::KeyHash{}(q) } -> std::same_as<u64>;
    { q == key } -> std::convertible_to<bool>;
};

// One element of a HashMap, as iteration gives it.
template <class K, class V>
struct HashMapEntry {
    const K& key;
    V& value;
};

template <HashKey K, class V, detail::HashPolicy Alloc = HeapAlloc<MemoryTag::containers>>
class HashMap {
    using Table = ankerl::unordered_dense::map<K, V, detail::KeyHash, detail::KeyEqual,
                                               detail::HashAllocator<std::pair<K, V>, Alloc>>;
    using Pair = std::pair<K, V>;

    template <bool Const>
    class Iterator;

public:
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    // What emplace returns: the element, and whether this call added it.
    struct Inserted {
        V& value;
        bool inserted;
    };

    HashMap() noexcept = default;
    explicit HashMap(Alloc alloc) noexcept : m_table(typename Table::allocator_type(ge::move(alloc))) {}

    HashMap(const HashMap&) = delete;
    HashMap& operator=(const HashMap&) = delete;
    HashMap(HashMap&&) noexcept = default;
    HashMap& operator=(HashMap&&) noexcept = default;
    ~HashMap() = default;

    // A copy of the elements and of the policy. Allocates.
    [[nodiscard]] HashMap clone() const noexcept { return HashMap(m_table); }

    // --- Size -------------------------------------------------------------------------

    [[nodiscard]] usize size() const noexcept { return m_table.size(); }
    [[nodiscard]] bool empty() const noexcept { return m_table.empty(); }
    // Makes room for count elements in total, so adding them does not rehash.
    void reserve(usize count) noexcept { m_table.reserve(count); }
    // Removes every element; keeps the memory.
    void clear() noexcept { m_table.clear(); }

    // --- Lookup -----------------------------------------------------------------------

    // The value of key, or null. Valid until the next insert or erase.
    [[nodiscard]] V* find(const K& key) noexcept { return value_of(m_table.find(key)); }
    [[nodiscard]] const V* find(const K& key) const noexcept { return value_of(m_table.find(key)); }
    template <HashLookup<K> Q>
    [[nodiscard]] V* find(const Q& key) noexcept
    {
        return value_of(m_table.find(key));
    }
    template <HashLookup<K> Q>
    [[nodiscard]] const V* find(const Q& key) const noexcept
    {
        return value_of(m_table.find(key));
    }

    [[nodiscard]] bool contains(const K& key) const noexcept { return m_table.contains(key); }
    template <HashLookup<K> Q>
    [[nodiscard]] bool contains(const Q& key) const noexcept
    {
        return m_table.contains(key);
    }

    // --- Adding -----------------------------------------------------------------------

    // Adds key with a value built from args, unless key is there; then nothing is
    // built, and the existing value is returned with inserted false.
    template <class... Args>
    Inserted emplace(const K& key, Args&&... args) noexcept
    {
        auto [it, added] = m_table.try_emplace(key, ge::forward<Args>(args)...);
        return {it->second, added};
    }
    template <class... Args>
    Inserted emplace(K&& key, Args&&... args) noexcept
    {
        auto [it, added] = m_table.try_emplace(ge::move(key), ge::forward<Args>(args)...);
        return {it->second, added};
    }
    // Adds key with value; false (and no change) if key is there.
    bool insert(const K& key, const V& value) noexcept { return emplace(key, value).inserted; }
    bool insert(K&& key, V&& value) noexcept { return emplace(ge::move(key), ge::move(value)).inserted; }
    // Adds key with value, or replaces the value key has.
    V& insert_or_assign(const K& key, V value) noexcept
    {
        return m_table.insert_or_assign(key, ge::move(value)).first->second;
    }
    V& insert_or_assign(K&& key, V value) noexcept
    {
        return m_table.insert_or_assign(ge::move(key), ge::move(value)).first->second;
    }
    // The value of key; a value-initialized one is added if key is missing.
    V& operator[](const K& key) noexcept
        requires std::is_default_constructible_v<V>
    {
        return m_table[key];
    }

    // --- Removing ---------------------------------------------------------------------

    // Removes key; false if it was not there. (An empty map returns at once: GCC
    // otherwise sees the backend's erase on a map it knows is empty and warns,
    // falsely, about its dead branch, -Warray-bounds; CI turns that into an error.)
    bool erase(const K& key) noexcept { return !m_table.empty() && m_table.erase(key) != 0; }
    template <HashLookup<K> Q>
    bool erase(const Q& key) noexcept
    {
        return !m_table.empty() && m_table.erase(key) != 0;
    }
    // Removes every element for which pred(key, value) is true; returns how many.
    template <class Pred>
    usize erase_if(Pred&& pred) noexcept
    {
        return std::erase_if(m_table, [&](Pair& pair) { return pred(std::as_const(pair.first), pair.second); });
    }

    // --- Iteration --------------------------------------------------------------------

    [[nodiscard]] iterator begin() noexcept { return iterator(m_table.begin()); }
    [[nodiscard]] iterator end() noexcept { return iterator(m_table.end()); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(m_table.begin()); }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(m_table.end()); }

    // Calls fn(key, value) for every element in operator< order of the keys: for
    // code whose results must not depend on the unspecified iteration order.
    // Allocates a temporary array of size() pointers (tag containers).
    template <class Fn>
    void for_each_sorted(Fn&& fn) noexcept
    {
        for (Pair* pair : sorted(m_table)) {
            fn(std::as_const(pair->first), pair->second);
        }
    }
    template <class Fn>
    void for_each_sorted(Fn&& fn) const noexcept
    {
        for (const Pair* pair : sorted(m_table)) {
            fn(pair->first, pair->second);
        }
    }

    // A copy of the policy.
    [[nodiscard]] Alloc allocator() const noexcept { return m_table.get_allocator().policy(); }

private:
    template <bool Const>
    class Iterator {
        friend class HashMap;
        friend class Iterator<!Const>;
        using Base = std::conditional_t<Const, typename Table::const_iterator, typename Table::iterator>;
        using Entry = HashMapEntry<K, std::conditional_t<Const, const V, V>>;

    public:
        Iterator() noexcept = default;
        operator Iterator<true>() const noexcept
            requires(!Const)
        {
            return Iterator<true>(m_it);
        }

        [[nodiscard]] Entry operator*() const noexcept { return {m_it->first, m_it->second}; }
        Iterator& operator++() noexcept
        {
            ++m_it;
            return *this;
        }
        Iterator operator++(int) noexcept
        {
            Iterator old = *this;
            ++m_it;
            return old;
        }
        [[nodiscard]] bool operator==(const Iterator& other) const noexcept { return m_it == other.m_it; }

    private:
        explicit Iterator(Base it) noexcept : m_it(it) {}
        Base m_it{};
    };

    explicit HashMap(Table table) noexcept : m_table(ge::move(table)) {}

    template <class It>
    [[nodiscard]] V* value_of(It it) noexcept
    {
        return it == m_table.end() ? nullptr : &it->second;
    }
    template <class It>
    [[nodiscard]] const V* value_of(It it) const noexcept
    {
        return it == m_table.end() ? nullptr : &it->second;
    }

    template <class T>
    [[nodiscard]] static auto sorted(T& table) noexcept
    {
        using Ptr = std::conditional_t<std::is_const_v<T>, const Pair*, Pair*>;
        Array<Ptr> order;
        order.reserve(table.size());
        for (auto& pair : table) {
            order.push_back(&pair);
        }
        std::sort(order.begin(), order.end(), [](Ptr a, Ptr b) { return a->first < b->first; });
        return order;
    }

    Table m_table;
};

template <HashKey K, detail::HashPolicy Alloc = HeapAlloc<MemoryTag::containers>>
class HashSet {
    using Table = ankerl::unordered_dense::set<K, detail::KeyHash, detail::KeyEqual, detail::HashAllocator<K, Alloc>>;

public:
    class const_iterator;
    using iterator = const_iterator;

    HashSet() noexcept = default;
    explicit HashSet(Alloc alloc) noexcept : m_table(typename Table::allocator_type(ge::move(alloc))) {}

    HashSet(const HashSet&) = delete;
    HashSet& operator=(const HashSet&) = delete;
    HashSet(HashSet&&) noexcept = default;
    HashSet& operator=(HashSet&&) noexcept = default;
    ~HashSet() = default;

    // A copy of the keys and of the policy. Allocates.
    [[nodiscard]] HashSet clone() const noexcept { return HashSet(m_table); }

    [[nodiscard]] usize size() const noexcept { return m_table.size(); }
    [[nodiscard]] bool empty() const noexcept { return m_table.empty(); }
    void reserve(usize count) noexcept { m_table.reserve(count); }
    void clear() noexcept { m_table.clear(); }

    [[nodiscard]] bool contains(const K& key) const noexcept { return m_table.contains(key); }
    template <HashLookup<K> Q>
    [[nodiscard]] bool contains(const Q& key) const noexcept
    {
        return m_table.contains(key);
    }

    // Adds key; false (and no change) if it is there.
    bool insert(const K& key) noexcept { return m_table.insert(key).second; }
    bool insert(K&& key) noexcept { return m_table.insert(ge::move(key)).second; }

    // Removes key; false if it was not there. (An empty map returns at once: GCC
    // otherwise sees the backend's erase on a map it knows is empty and warns,
    // falsely, about its dead branch, -Warray-bounds; CI turns that into an error.)
    bool erase(const K& key) noexcept { return !m_table.empty() && m_table.erase(key) != 0; }
    template <HashLookup<K> Q>
    bool erase(const Q& key) noexcept
    {
        return !m_table.empty() && m_table.erase(key) != 0;
    }
    // Removes every key for which pred(key) is true; returns how many.
    template <class Pred>
    usize erase_if(Pred&& pred) noexcept
    {
        return std::erase_if(m_table, [&](const K& key) { return pred(key); });
    }

    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(m_table.begin()); }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(m_table.end()); }

    // Calls fn(key) for every key in operator< order. Allocates a temporary
    // array of size() pointers (tag containers).
    template <class Fn>
    void for_each_sorted(Fn&& fn) const noexcept
    {
        Array<const K*> order;
        order.reserve(m_table.size());
        for (const K& key : m_table) {
            order.push_back(&key);
        }
        std::sort(order.begin(), order.end(), [](const K* a, const K* b) { return *a < *b; });
        for (const K* key : order) {
            fn(*key);
        }
    }

    [[nodiscard]] Alloc allocator() const noexcept { return m_table.get_allocator().policy(); }

    class const_iterator {
        friend class HashSet;

    public:
        const_iterator() noexcept = default;
        [[nodiscard]] const K& operator*() const noexcept { return *m_it; }
        [[nodiscard]] const K* operator->() const noexcept { return &*m_it; }
        const_iterator& operator++() noexcept
        {
            ++m_it;
            return *this;
        }
        const_iterator operator++(int) noexcept
        {
            const_iterator old = *this;
            ++m_it;
            return old;
        }
        [[nodiscard]] bool operator==(const const_iterator& other) const noexcept { return m_it == other.m_it; }

    private:
        explicit const_iterator(typename Table::const_iterator it) noexcept : m_it(it) {}
        typename Table::const_iterator m_it{};
    };

private:
    explicit HashSet(Table table) noexcept : m_table(ge::move(table)) {}

    Table m_table;
};

}  // namespace ge
