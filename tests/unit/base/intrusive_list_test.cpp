// F3.2: IntrusiveList<T, Tag> and IntrusiveListNode (D6).
//
// The elements live in a local array; the lists only link them. The list never
// allocates, so there is no heap to count: what is checked is that every element
// is in the right place, in the right order, and unlinked when it leaves.

#include <doctest/doctest.h>

#include <initializer_list>

#include "ge/base/IntrusiveList.h"
#include "ge/base/Utility.h"
#include "ge/test/DeathTest.h"

using ge::IntrusiveList;
using ge::IntrusiveListNode;
using ge::usize;

namespace {

struct Job : IntrusiveListNode<> {
    int id = 0;
    explicit Job(int i = 0) noexcept : id(i) {}
};

struct Ready {};
struct Waiting {};
struct Task : IntrusiveListNode<Ready>, IntrusiveListNode<Waiting> {
    int id = 0;
};

template <class List>
bool holds(const List& list, std::initializer_list<int> ids)
{
    if (list.size() != ids.size()) {
        return false;
    }
    auto it = list.begin();
    for (const int id : ids) {
        if (it == list.end() || it->id != id) {
            return false;
        }
        ++it;
    }
    return it == list.end();
}

}  // namespace

TEST_CASE("IntrusiveList: push and pop at both ends; elements are linked in place")
{
    Job jobs[4] = {Job(0), Job(1), Job(2), Job(3)};
    IntrusiveList<Job> list;
    CHECK(list.empty());
    CHECK(list.begin() == list.end());
    list.push_back(jobs[1]);
    list.push_back(jobs[2]);
    list.push_front(jobs[0]);
    list.push_back(jobs[3]);
    CHECK(holds(list, {0, 1, 2, 3}));
    CHECK(&list.front() == &jobs[0]);
    CHECK(&list.back() == &jobs[3]);
    CHECK(jobs[2].linked());

    Job& first = list.pop_front();
    CHECK(&first == &jobs[0]);
    CHECK(!jobs[0].linked());
    Job& last = list.pop_back();
    CHECK(&last == &jobs[3]);
    CHECK(holds(list, {1, 2}));
    list.clear();  // unlinks, so the jobs can be destroyed or reused
    CHECK(!jobs[1].linked());
    CHECK(!jobs[2].linked());
}

TEST_CASE("IntrusiveList: remove from anywhere, erase while iterating, insert")
{
    Job jobs[6];
    IntrusiveList<Job> list;
    for (int i = 0; i < 6; ++i) {
        jobs[i].id = i;
        list.push_back(jobs[i]);
    }
    list.remove(jobs[3]);
    list.remove(jobs[0]);
    list.remove(jobs[5]);
    CHECK(holds(list, {1, 2, 4}));
    CHECK(!jobs[3].linked());

    for (auto it = list.begin(); it != list.end();) {
        it = it->id == 2 ? list.erase(it) : ++it;
    }
    CHECK(holds(list, {1, 4}));

    auto at = list.begin();
    ++at;
    const auto inserted = list.insert(at, jobs[3]);
    CHECK(&*inserted == &jobs[3]);
    list.insert(list.end(), jobs[5]);
    CHECK(holds(list, {1, 3, 4, 5}));
    auto back = list.end();
    --back;
    CHECK(back->id == 5);
}

TEST_CASE("IntrusiveList: one element in several lists, one per tag")
{
    Task tasks[3];
    IntrusiveList<Task, Ready> ready;
    IntrusiveList<Task, Waiting> waiting;
    for (int i = 0; i < 3; ++i) {
        tasks[i].id = i;
        ready.push_back(tasks[i]);
    }
    waiting.push_back(tasks[2]);
    waiting.push_back(tasks[0]);
    CHECK(holds(ready, {0, 1, 2}));
    CHECK(holds(waiting, {2, 0}));
    ready.remove(tasks[0]);
    CHECK(static_cast<const IntrusiveListNode<Waiting>&>(tasks[0]).linked());
    CHECK(!static_cast<const IntrusiveListNode<Ready>&>(tasks[0]).linked());
    CHECK(holds(waiting, {2, 0}));
}

TEST_CASE("IntrusiveList: moving a list moves its links; splice_back appends a whole list")
{
    Job jobs[5] = {Job(0), Job(1), Job(2), Job(3), Job(4)};
    IntrusiveList<Job> a;
    a.push_back(jobs[0]);
    a.push_back(jobs[1]);
    IntrusiveList<Job> b(ge::move(a));
    CHECK(a.empty());
    CHECK(holds(b, {0, 1}));
    b.push_back(jobs[2]);  // the moved list's ends point at b now
    CHECK(holds(b, {0, 1, 2}));

    IntrusiveList<Job> c;
    c.push_back(jobs[3]);
    c.push_back(jobs[4]);
    b.splice_back(c);
    CHECK(c.empty());
    CHECK(holds(b, {0, 1, 2, 3, 4}));
    b.splice_back(c);  // an empty list: nothing changes
    CHECK(b.size() == 5);

    IntrusiveList<Job> e;
    e.push_back(b.pop_front());  // an element moves from one list to another
    IntrusiveList<Job> d;
    d = ge::move(e);  // move assignment
    CHECK(holds(d, {0}));
    b = ge::move(d);  // unlinks b's old elements first
    CHECK(holds(b, {0}));
    CHECK(!jobs[1].linked());
    CHECK(!jobs[4].linked());
}

TEST_CASE("IntrusiveList: copying an element does not copy its place in a list")
{
    Job job(7);
    Job other(8);
    Job copy;
    IntrusiveList<Job> list;  // after the elements: destroyed (and unlinking them) first
    list.push_back(job);
    const Job fresh = job;
    CHECK(fresh.id == 7);
    CHECK(!fresh.linked());
    copy = job;  // assignment keeps the target's own links (none here)
    CHECK(copy.id == 7);
    CHECK(!copy.linked());
    list.push_back(copy);
    copy = other;  // copy is in the list: it stays there, with the new data
    CHECK(copy.linked());
    CHECK(holds(list, {7, 8}));
}

TEST_CASE("IntrusiveList: the destructor unlinks every element")
{
    Job jobs[3];
    {
        IntrusiveList<Job> list;
        for (Job& job : jobs) {
            list.push_back(job);
        }
    }
    for (const Job& job : jobs) {
        CHECK(!job.linked());
    }
}

#if GE_ENABLE_ASSERTS
TEST_CASE("IntrusiveList: misuse is checked")
{
    Job job;
    IntrusiveList<Job> list;
    list.push_back(job);
    IntrusiveList<Job> other;
    GE_EXPECT_DEATH(other.push_back(job), "IntrusiveList: adding an element that is already in a list");
    Job loose;
    GE_EXPECT_DEATH(list.remove(loose), "IntrusiveList::remove of an element that is in no list");
    GE_EXPECT_DEATH(other.pop_front(), "IntrusiveList::pop_front() on an empty list");
    GE_EXPECT_DEATH(other.pop_back(), "IntrusiveList::pop_back() on an empty list");
    GE_EXPECT_DEATH(static_cast<void>(other.front()), "IntrusiveList::front() on an empty list");
    GE_EXPECT_DEATH(static_cast<void>(list.erase(list.end())), "IntrusiveList::erase(end())");
    GE_EXPECT_DEATH(list.splice_back(list), "IntrusiveList::splice_back of a list into itself");
    GE_EXPECT_DEATH(
        {
            Job doomed;
            list.push_back(doomed);
        },
        "IntrusiveListNode destroyed while still in a list");
}
#endif
