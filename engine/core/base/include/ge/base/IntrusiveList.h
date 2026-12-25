#pragma once

// IntrusiveList<T, Tag> (F3.2, D6): a doubly linked list whose links live inside
// the elements. It never allocates and never owns: adding, removing and moving a
// whole list are O(1) pointer updates, and an element can leave the list from
// anywhere in it.
//
//   struct Job : ge::IntrusiveListNode<> { ... };                // one list at a time
//   ge::IntrusiveList<Job> ready;
//   ready.push_back(job);                     // job is not copied; the list points at it
//   Job& next = ready.pop_front();
//
//   struct Ready {};                          // a tag per list an element can be in at once
//   struct Waiting {};
//   struct Task : ge::IntrusiveListNode<Ready>, ge::IntrusiveListNode<Waiting> { ... };
//   ge::IntrusiveList<Task, Ready> ready;
//   ge::IntrusiveList<Task, Waiting> waiting;
//
//   for (auto it = ready.begin(); it != ready.end();) {          // removing while iterating
//       it = it->done ? ready.erase(it) : ++it;
//   }
//
// - An element is in at most one list per tag. The caller keeps it alive while
//   it is in a list; the list's destructor and clear() unlink every element, so
//   elements may outlive their list.
// - A node is in no list after it is copied: copying an element copies its data,
//   not its place in a list. Elements with a node are not trivially relocatable
//   (Relocate.h): the list points at their addresses.
// - Moving a list keeps its elements in place and moves only the links to them;
//   the list object itself holds the ends' sentinel, so the list is movable but
//   not trivially relocatable.
// - Not thread-safe. Checked in Debug and Development (GE_CONTAINER_CHECK_,
//   Span.h): adding an element that is already in a list, removing one that is
//   in none, taking from an empty list, and destroying an element that is still
//   in a list.

#include <type_traits>

#include "ge/base/Compiler.h"
#include "ge/base/Span.h"
#include "ge/base/Types.h"

namespace ge {

namespace detail {

struct ListLink {
    ListLink* prev = nullptr;
    ListLink* next = nullptr;  // null: in no list
};

}  // namespace detail

template <class T, class Tag>
class IntrusiveList;

// The links an element needs for an IntrusiveList<T, Tag>: derive from it.
template <class Tag = void>
class IntrusiveListNode {
public:
    IntrusiveListNode() noexcept = default;
    IntrusiveListNode(const IntrusiveListNode&) noexcept {}                            // a copy is in no list
    IntrusiveListNode& operator=(const IntrusiveListNode&) noexcept { return *this; }  // keeps its own place
#if GE_ENABLE_ASSERTS
    ~IntrusiveListNode()
    {
        GE_CONTAINER_CHECK_(m_link.next == nullptr, "IntrusiveListNode destroyed while still in a list");
    }
#endif

    // Whether the element is in a list (with this tag).
    [[nodiscard]] bool linked() const noexcept { return m_link.next != nullptr; }

private:
    template <class, class>
    friend class IntrusiveList;

    detail::ListLink m_link;
};

template <class T, class Tag = void>
class IntrusiveList {
    using Node = IntrusiveListNode<Tag>;
    using Link = detail::ListLink;

    template <bool Const>
    class Iterator;

public:
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;

    IntrusiveList() noexcept { reset(); }

    IntrusiveList(const IntrusiveList&) = delete;
    IntrusiveList& operator=(const IntrusiveList&) = delete;

    IntrusiveList(IntrusiveList&& other) noexcept { take(other); }
    // Unlinks this list's elements first.
    IntrusiveList& operator=(IntrusiveList&& other) noexcept
    {
        if (this != &other) {
            clear();
            take(other);
        }
        return *this;
    }

    ~IntrusiveList()
    {
        static_assert(std::is_base_of_v<Node, T>, "IntrusiveList<T, Tag>: T derives from IntrusiveListNode<Tag>");
        clear();
    }

    // --- Access -----------------------------------------------------------------------

    [[nodiscard]] bool empty() const noexcept { return m_size == 0; }
    [[nodiscard]] usize size() const noexcept { return m_size; }

    [[nodiscard]] T& front() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "IntrusiveList::front() on an empty list");
        return item(m_sentinel.next);
    }
    [[nodiscard]] const T& front() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "IntrusiveList::front() on an empty list");
        return item(m_sentinel.next);
    }
    [[nodiscard]] T& back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "IntrusiveList::back() on an empty list");
        return item(m_sentinel.prev);
    }
    [[nodiscard]] const T& back() const noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "IntrusiveList::back() on an empty list");
        return item(m_sentinel.prev);
    }

    [[nodiscard]] iterator begin() noexcept { return iterator(m_sentinel.next); }
    [[nodiscard]] iterator end() noexcept { return iterator(&m_sentinel); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(m_sentinel.next); }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(&m_sentinel); }

    // --- Adding -----------------------------------------------------------------------

    void push_back(T& element) noexcept { insert(end(), element); }
    void push_front(T& element) noexcept { insert(begin(), element); }

    // Adds element before position; returns its iterator.
    iterator insert(iterator position, T& element) noexcept
    {
        Link* link = &link_of(element);
        GE_CONTAINER_CHECK_(link->next == nullptr, "IntrusiveList: adding an element that is already in a list");
        Link* next = position.m_link;
        link->prev = next->prev;
        link->next = next;
        next->prev->next = link;
        next->prev = link;
        ++m_size;
        return iterator(link);
    }

    // Moves every element of other to the end of this list, in order; other is
    // empty after. O(1).
    void splice_back(IntrusiveList& other) noexcept
    {
        GE_CONTAINER_CHECK_(&other != this, "IntrusiveList::splice_back of a list into itself");
        if (other.m_size == 0) {
            return;
        }
        Link* first = other.m_sentinel.next;
        Link* last = other.m_sentinel.prev;
        first->prev = m_sentinel.prev;
        m_sentinel.prev->next = first;
        last->next = &m_sentinel;
        m_sentinel.prev = last;
        m_size += other.m_size;
        other.reset();
    }

    // --- Removing ---------------------------------------------------------------------

    // Removes and returns the first element.
    T& pop_front() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "IntrusiveList::pop_front() on an empty list");
        Link* link = m_sentinel.next;
        unlink(link);
        return item(link);
    }
    // Removes and returns the last element.
    T& pop_back() noexcept
    {
        GE_CONTAINER_CHECK_(m_size != 0, "IntrusiveList::pop_back() on an empty list");
        Link* link = m_sentinel.prev;
        unlink(link);
        return item(link);
    }

    // Removes element, which must be in this list. O(1).
    void remove(T& element) noexcept
    {
        Link* link = &link_of(element);
        GE_CONTAINER_CHECK_(link->next != nullptr, "IntrusiveList::remove of an element that is in no list");
        unlink(link);
    }
    // Removes the element at position; returns the iterator after it.
    iterator erase(iterator position) noexcept
    {
        GE_CONTAINER_CHECK_(position.m_link != &m_sentinel, "IntrusiveList::erase(end())");
        Link* next = position.m_link->next;
        unlink(position.m_link);
        return iterator(next);
    }

    // Unlinks every element (O(n)); they stay where they are.
    void clear() noexcept
    {
        for (Link* link = m_sentinel.next; link != &m_sentinel;) {
            Link* next = link->next;
            link->prev = nullptr;
            link->next = nullptr;
            link = next;
        }
        reset();
    }

private:
    template <bool Const>
    class Iterator {
        friend class IntrusiveList;
        using Element = std::conditional_t<Const, const T, T>;
        using LinkPtr = std::conditional_t<Const, const Link*, Link*>;

    public:
        Iterator() noexcept = default;
        explicit Iterator(LinkPtr link) noexcept : m_link(link) {}
        operator Iterator<true>() const noexcept
            requires(!Const)
        {
            return Iterator<true>(m_link);
        }

        [[nodiscard]] Element& operator*() const noexcept { return item(m_link); }
        [[nodiscard]] Element* operator->() const noexcept { return &item(m_link); }
        Iterator& operator++() noexcept
        {
            m_link = m_link->next;
            return *this;
        }
        Iterator operator++(int) noexcept
        {
            Iterator old = *this;
            m_link = m_link->next;
            return old;
        }
        Iterator& operator--() noexcept
        {
            m_link = m_link->prev;
            return *this;
        }
        [[nodiscard]] bool operator==(const Iterator& other) const noexcept { return m_link == other.m_link; }

    private:
        LinkPtr m_link = nullptr;
    };

    // A node's link is its only member, so a node and its link share an address
    // (standard layout): the casts back from a link are well defined.
    static_assert(std::is_standard_layout_v<Node>);

    [[nodiscard]] static Link& link_of(T& element) noexcept { return static_cast<Node&>(element).m_link; }
    [[nodiscard]] static T& item(Link* link) noexcept { return static_cast<T&>(*reinterpret_cast<Node*>(link)); }
    [[nodiscard]] static const T& item(const Link* link) noexcept
    {
        return static_cast<const T&>(*reinterpret_cast<const Node*>(link));
    }

    void unlink(Link* link) noexcept
    {
        link->prev->next = link->next;
        link->next->prev = link->prev;
        link->prev = nullptr;
        link->next = nullptr;
        --m_size;
    }

    // Empty: the sentinel points at itself both ways.
    void reset() noexcept
    {
        m_sentinel.prev = &m_sentinel;
        m_sentinel.next = &m_sentinel;
        m_size = 0;
    }

    // Takes other's elements; this list holds none.
    void take(IntrusiveList& other) noexcept
    {
        if (other.m_size == 0) {
            reset();
            return;
        }
        m_sentinel.next = other.m_sentinel.next;
        m_sentinel.prev = other.m_sentinel.prev;
        m_sentinel.next->prev = &m_sentinel;
        m_sentinel.prev->next = &m_sentinel;
        m_size = other.m_size;
        other.reset();
    }

    Link m_sentinel;  // before the first element and after the last
    usize m_size = 0;
};

}  // namespace ge
