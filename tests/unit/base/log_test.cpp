// F1.4 logging: levels, formatting, the writer thread, order across threads, no
// lost lines, a full ring, flush, reports through the log, fatal messages.
//
// The writer runs on a std::thread here (os starts it on an os::Thread), with
// the default waits: about a millisecond of sleep, no wake-ups.

#include <doctest/doctest.h>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ge/base/Assert.h"
#include "ge/base/FiberContext.h"
#include "ge/base/Log.h"
#include "ge/base/LogWriter.h"
#include "ge/base/ThreadHooks.h"
#include "ge/test/DeathTest.h"

GE_DECLARE_LOG_CATEGORY(test_log);
GE_DEFINE_LOG_CATEGORY(test_log, info);

namespace {

struct Captured {
    ge::u64 sequence;
    ge::LogLevel level;
    std::string category;
    std::string file;
    int line_number;
    std::string thread;
    std::string text;
    std::string line;
};

// Records every message; the console is off while it lives.
class Capture {
public:
    explicit Capture(int sleep_every = 0) : m_sleep_every(sleep_every)
    {
        m_sink.write = &Capture::write;
        m_sink.user = this;
        REQUIRE(ge::add_log_sink(m_sink));
        ge::set_log_console_enabled(false);
    }
    ~Capture()
    {
        ge::remove_log_sink(m_sink);
        ge::set_log_console_enabled(true);
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    std::vector<Captured> records()
    {
        const std::scoped_lock lock(m_mutex);
        return m_records;
    }
    std::size_t count()
    {
        const std::scoped_lock lock(m_mutex);
        return m_records.size();
    }

private:
    static void write(void* user, const ge::LogRecord& record, const char* line, ge::usize length) noexcept
    {
        auto* self = static_cast<Capture*>(user);
        const std::scoped_lock lock(self->m_mutex);
        self->m_records.push_back({record.sequence, record.level, record.category, record.file, record.line,
                                   record.thread_name, std::string(record.text, record.text_length),
                                   std::string(line, length)});
        if (self->m_sleep_every != 0 && self->m_records.size() % static_cast<std::size_t>(self->m_sleep_every) == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));  // a slow sink: rings fill up
        }
    }

    std::mutex m_mutex;
    std::vector<Captured> m_records;
    ge::LogSink m_sink;
    int m_sleep_every;
};

// The writer thread, as os runs it.
std::thread writer_thread()
{
    return std::thread([] {
        ge::on_thread_start("log writer");
        ge::run_log_writer();
        ge::on_thread_exit();
    });
}

class Writer {
public:
    Writer() : m_thread(writer_thread())
    {
        while (!ge::log_writer_running()) {
            std::this_thread::yield();
        }
    }
    ~Writer()
    {
        ge::stop_log_writer();
        m_thread.join();
    }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

private:
    std::thread m_thread;
};

// An engine thread: start and exit hooks around the body.
template <class F>
std::thread engine_thread(std::string name, F body)
{
    return std::thread([name = std::move(name), body]() mutable {
        ge::on_thread_start(name.c_str());
        body();
        ge::on_thread_exit();
    });
}

bool ends_with(const std::string& text, const std::string& end)
{
    return text.ends_with(end);
}

}  // namespace

TEST_CASE("a category passes every level up to its own, and fatal always")
{
    CHECK(g_log_category_test_log.level() == ge::LogLevel::info);
    CHECK(g_log_category_test_log.enabled(ge::LogLevel::info));
    CHECK_FALSE(g_log_category_test_log.enabled(ge::LogLevel::debug));
    g_log_category_test_log.set_level(ge::LogLevel::trace);
    CHECK(g_log_category_test_log.enabled(ge::LogLevel::trace));
    g_log_category_test_log.set_level(ge::LogLevel::fatal);
    CHECK_FALSE(g_log_category_test_log.enabled(ge::LogLevel::error));
    CHECK(g_log_category_test_log.enabled(ge::LogLevel::fatal));
    g_log_category_test_log.set_level(ge::LogLevel::info);
    CHECK(std::strcmp(ge::log_level_name(ge::LogLevel::warning), "warning") == 0);
    CHECK(std::strcmp(g_log_category_test_log.name(), "test_log") == 0);
}

TEST_CASE("without a writer, a message goes straight to the sinks, on the calling thread")
{
    REQUIRE_FALSE(ge::log_writer_running());
    Capture capture;
    GE_LOG(test_log, debug, "filtered {}", 1);
    const int line = __LINE__ + 1;
    GE_LOG(test_log, warning, "value {} and {}", 42, "text");
    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == 1);
    CHECK(records[0].level == ge::LogLevel::warning);
    CHECK(records[0].category == "test_log");
    CHECK(records[0].text == "value 42 and text");
    CHECK(records[0].line_number == line);
    CHECK(records[0].file.find("log_test.cpp") != std::string::npos);
    CHECK(records[0].thread == "-");  // this thread never ran the start hook
    CHECK(records[0].line.front() == '[');
    CHECK(ends_with(records[0].line, "] [warning] [test_log] [-] value 42 and text\n"));
}

TEST_CASE("a message longer than 1 KiB is cut with a mark, never inside a UTF-8 sequence")
{
    Capture capture;
    const std::string ascii(2000, 'a');
    GE_LOG(test_log, info, "{}", ascii);
    std::string euros;
    for (int i = 0; i < 700; ++i) {
        euros += "\xE2\x82\xAC";  // U+20AC, 3 bytes
    }
    GE_LOG(test_log, info, "{}", euros);
    GE_LOG(test_log, info, "{}", std::string(1024, 'b'));  // exactly 1 KiB: not cut

    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == 3);
    CHECK(records[0].text.size() == 1024);
    CHECK(ends_with(records[0].text, "a [cut]"));
    const std::string& cut = records[1].text;
    CHECK(ends_with(cut, " [cut]"));
    CHECK(cut.size() <= 1024);
    CHECK((cut.size() - 6) % 3 == 0);  // whole characters only
    CHECK(records[2].text.size() == 1024);
    CHECK_FALSE(ends_with(records[2].text, "[cut]"));
}

TEST_CASE("a prefix scope applies to the messages in its scope, on a thread with a context")
{
    Capture capture;
    std::thread thread = engine_thread("prefixed", [] {
        {
            const ge::LogPrefixScope scope("level load");
            GE_LOG(test_log, info, "start");
        }
        GE_LOG(test_log, info, "after");
    });
    thread.join();
    {
        const ge::LogPrefixScope scope("ignored");  // this thread has no context
        GE_LOG(test_log, info, "no context");
    }
    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == 3);
    CHECK(records[0].text == "[level load] start");
    CHECK(records[0].thread == "prefixed");
    CHECK(records[1].text == "after");
    CHECK(records[2].text == "no context");
}

TEST_CASE("16 threads logging at once lose no lines, and each thread's lines stay in order and stamp order")
{
    constexpr int kThreads = 16;
    constexpr int kLines = 5000;
    constexpr int kSharedLines = 1000;  // from this thread, through the shared ring
    Capture capture;
    {
        const Writer writer;
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            threads.push_back(engine_thread("t" + std::to_string(t), [t] {
                for (int i = 0; i < kLines; ++i) {
                    GE_LOG(test_log, info, "{} {}", t, i);
                }
            }));
        }
        for (int i = 0; i < kSharedLines; ++i) {
            GE_LOG(test_log, info, "{} {}", kThreads, i);
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        ge::flush_log();
        CHECK(capture.count() == std::size_t{kThreads} * kLines + kSharedLines);
    }

    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == std::size_t{kThreads} * kLines + kSharedLines);
    std::vector<int> next(kThreads + 1, 0);
    std::vector<ge::u64> last_stamp(kThreads + 1, 0);
    bool in_order = true;
    bool stamps_rise = true;
    for (const Captured& record : records) {
        int t = -1;
        int i = -1;
        const char* end = record.text.data() + record.text.size();
        const auto first = std::from_chars(record.text.data(), end, t);
        REQUIRE(first.ec == std::errc{});
        REQUIRE(std::from_chars(first.ptr + 1, end, i).ec == std::errc{});
        REQUIRE(t >= 0);
        REQUIRE(t <= kThreads);
        const auto index = static_cast<std::size_t>(t);
        in_order = in_order && i == next[index];
        ++next[index];
        // An engine thread's stamps rise strictly (its context raises each above
        // the last); the shared ring's thread has no context, so they never fall.
        stamps_rise = stamps_rise
            && (t < kThreads ? record.sequence > last_stamp[index] : record.sequence >= last_stamp[index]);
        last_stamp[index] = record.sequence;
        if (t < kThreads) {
            CHECK(record.thread == "t" + std::to_string(t));
        }
    }
    CHECK(in_order);
    CHECK(stamps_rise);
}

TEST_CASE("a job's messages stay in order when it moves between threads")
{
    // The job hops between two threads after every message, as a job does after
    // wait(): its context moves with it (the scheduler sets the per-fiber pointer
    // on every switch, F1.6), and each thread writes into its own ring. The job
    // logs right after the hand-over, so consecutive messages are often stamped
    // within one tick of a coarse clock; the context's stamp keeps them in order.
    constexpr int kHops = 20000;
    Capture capture;
    {
        const Writer writer;
        std::atomic<int> turn{0};
        ge::FiberContext job;
        auto hop = [&turn, &job](int parity) {
            ge::FiberContext* const own = ge::current_fiber_context();
            for (int k = parity; k < kHops; k += 2) {
                while (turn.load(std::memory_order_acquire) != k) {
                    std::this_thread::yield();
                }
                ge::set_current_fiber_context(&job);
                GE_LOG(test_log, info, "job {}", k);
                ge::set_current_fiber_context(own);
                turn.store(k + 1, std::memory_order_release);
            }
        };
        std::thread a = engine_thread("a", [&hop] { hop(0); });
        std::thread b = engine_thread("b", [&hop] { hop(1); });
        a.join();
        b.join();
        ge::flush_log();
    }
    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == std::size_t{kHops});
    bool in_order = true;
    for (int k = 0; k < kHops; ++k) {
        in_order = in_order && records[static_cast<std::size_t>(k)].text == "job " + std::to_string(k);
    }
    CHECK(in_order);
}

TEST_CASE("a thread whose ring is full waits for the writer; nothing is dropped")
{
    constexpr int kLines = 20000;  // about 200 bytes each: the ring holds a few hundred
    Capture capture(/*sleep_every=*/50);
    {
        const Writer writer;
        std::thread thread = engine_thread("flood", [] {
            const std::string padding(160, 'x');
            for (int i = 0; i < kLines; ++i) {
                GE_LOG(test_log, info, "{} {}", i, padding);
            }
        });
        thread.join();
        ge::flush_log();
    }
    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == std::size_t{kLines});
    bool in_order = true;
    for (int i = 0; i < kLines; ++i) {
        in_order = in_order && records[static_cast<std::size_t>(i)].text.starts_with(std::to_string(i) + " ");
    }
    CHECK(in_order);
}

TEST_CASE("flush_log returns after earlier messages reached the sinks")
{
    Capture capture(/*sleep_every=*/10);
    const Writer writer;
    std::size_t seen_after_flush = 0;
    std::thread thread = engine_thread("flusher", [&seen_after_flush, &capture] {
        for (int i = 0; i < 300; ++i) {
            GE_LOG(test_log, info, "line {}", i);
        }
        ge::flush_log();
        seen_after_flush = capture.count();
    });
    thread.join();
    CHECK(seen_after_flush == 300);
}

TEST_CASE("the writer stops and starts again; rings of exited threads are freed")
{
    Capture capture;
    for (int round = 0; round < 3; ++round) {
        const Writer writer;
        std::thread thread = engine_thread("round", [round] {
            for (int i = 0; i < 100; ++i) {
                GE_LOG(test_log, info, "round {} line {}", round, i);
            }
        });
        thread.join();
    }  // stopping writes what is left
    CHECK(capture.count() == 300);
    CHECK_FALSE(ge::log_writer_running());
}

TEST_CASE("a stop that comes before the writer starts is kept; the stop after it is done is not")
{
    Capture capture;
    for (int i = 0; i < 100; ++i) {
        // Even rounds stop before the thread exists; odd rounds stop right after
        // creating it, anywhere from before the writer starts to while it runs.
        const bool stop_first = i % 2 == 0;
        if (stop_first) {
            ge::stop_log_writer();
        }
        std::thread thread = writer_thread();
        if (!stop_first) {
            ge::stop_log_writer();
        }
        thread.join();  // hangs if the stop was lost
        REQUIRE_FALSE(ge::log_writer_running());
    }
    GE_LOG(test_log, info, "no writer");  // straight to the sinks
    CHECK(capture.count() == 1);

    // The last writer took its stop with it: the next one keeps running.
    const Writer writer;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(ge::log_writer_running());
    GE_LOG(test_log, info, "with a writer");
    ge::flush_log();
    CHECK(capture.count() == 2);
}

namespace {

std::atomic<int> g_nested_calls{0};

void logging_sink(void*, const ge::LogRecord&, const char*, ge::usize) noexcept
{
    g_nested_calls.fetch_add(1);
    GE_LOG(test_log, info, "logged inside a sink");  // goes to stderr, not back into the sinks
}

}  // namespace

TEST_CASE("a message logged inside a sink does not come back into the sinks")
{
    Capture capture;
    ge::LogSink sink;
    sink.write = &logging_sink;
    REQUIRE(ge::add_log_sink(sink));
    g_nested_calls = 0;
    GE_LOG(test_log, info, "outer, no writer");
    {
        const Writer writer;
        GE_LOG(test_log, info, "outer, with a writer");
        ge::flush_log();
    }
    ge::remove_log_sink(sink);
    CHECK(g_nested_calls.load() == 2);
    CHECK(capture.count() == 2);
}

TEST_CASE("add_log_sink refuses a ninth sink; remove_log_sink frees a place")
{
    ge::LogSink sinks[9];
    int added = 0;
    for (ge::LogSink& sink : sinks) {
        sink.write = &logging_sink;
        sink.user = &sink;
        added += ge::add_log_sink(sink) ? 1 : 0;
    }
    CHECK(added == 8);
    ge::remove_log_sink(sinks[0]);
    CHECK(ge::add_log_sink(sinks[8]));
    for (ge::LogSink& sink : sinks) {
        ge::remove_log_sink(sink);
    }
}

#if GE_ENABLE_ASSERTS

TEST_CASE("a GE_ENSURE report goes through the log, after what was logged before it")
{
    Capture capture;
    const Writer writer;
    GE_LOG(test_log, info, "before the report");
    const bool ok = GE_ENSURE(1 + 1 == 3, "ensure {}", 7);
    CHECK_FALSE(ok);
    const std::vector<Captured> records = capture.records();
    REQUIRE(records.size() == 2);
    CHECK(records[0].text == "before the report");
    CHECK(records[1].level == ge::LogLevel::error);
    CHECK(records[1].category == "assert");
    CHECK(records[1].text.find("GE_ENSURE failed: 1 + 1 == 3") != std::string::npos);
    CHECK(records[1].text.find("ensure 7") != std::string::npos);
}

#endif

namespace {

// A sink that takes a millisecond per message: without the flush, the process
// would end long before the last line reached the console.
void slow_sink(void*, const ge::LogRecord&, const char*, ge::usize) noexcept
{
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

void lines_then_fatal()
{
    ge::LogSink sink;
    sink.write = &slow_sink;
    static_cast<void>(ge::add_log_sink(sink));
    static auto* writer = new Writer;  // still running when the process stops
    static_cast<void>(writer);
    std::atomic<bool> logged{false};
    std::thread thread = engine_thread("liner", [&logged] {
        for (int i = 0; i < 200; ++i) {
            GE_LOG(test_log, info, "line {}", i);
        }
        logged.store(true);
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));  // keeps its ring alive
        }
    });
    thread.detach();
    while (!logged.load()) {
        std::this_thread::yield();
    }
    GE_LOG(test_log, fatal, "fatal after {} lines", 200);
}

}  // namespace

TEST_CASE("a fatal message is written after everything logged before it, then the process stops")
{
    GE_EXPECT_DEATH(lines_then_fatal(), "[liner] line 199");
    GE_EXPECT_DEATH(lines_then_fatal(), "[fatal] [test_log] [-] fatal after 200 lines");
}
