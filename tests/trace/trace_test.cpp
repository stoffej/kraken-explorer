#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "core/trace.h"

static std::vector<BusMessage> Numbered(uint64_t first, std::size_t count)
{
    std::vector<BusMessage> messages(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        messages[i].ts_ns = static_cast<int64_t>(first + i);
    }
    return messages;
}

TEST_CASE("append across chunk boundaries keeps global indices")
{
    Trace trace{.max_size = 1000000};
    const auto first_batch = Numbered(0, kTraceChunkSize - 3);
    const auto second_batch = Numbered(first_batch.size(), kTraceChunkSize + 10);
    TraceAppend(trace, first_batch);
    TraceAppend(trace, second_batch);
    CHECK(trace.chunks.size() == 3);
    CHECK(TraceSize(trace) == first_batch.size() + second_batch.size());
    for (uint64_t i : {uint64_t{0}, uint64_t{kTraceChunkSize - 1}, uint64_t{kTraceChunkSize}, trace.end - 1})
    {
        CAPTURE(i);
        CHECK(TraceAt(trace, i).ts_ns == static_cast<int64_t>(i));
    }
}

TEST_CASE("max_size drops whole chunks, indices stay stable")
{
    Trace trace{.max_size = 100};
    TraceAppend(trace, Numbered(0, 2 * kTraceChunkSize + 5));
    // Two full chunks dropped, the last partial one (5 < 100) is kept too: 65541 left.
    CHECK(trace.chunks.size() == 2);
    CHECK(trace.begin == kTraceChunkSize);
    CHECK(TraceSize(trace) >= trace.max_size);
    CHECK(TraceAt(trace, trace.begin).ts_ns == static_cast<int64_t>(kTraceChunkSize));
    CHECK(TraceAt(trace, trace.end - 1).ts_ns == static_cast<int64_t>(trace.end - 1));
    CHECK(trace.prune_warned);

    TraceClear(trace);
    CHECK(TraceSize(trace) == 0);
    TraceAppend(trace, Numbered(trace.end, 1));
    CHECK(TraceAt(trace, trace.begin).ts_ns == static_cast<int64_t>(trace.begin));
}

TEST_CASE("rx_deliver runs consumers, wakes and drains into the trace")
{
    static std::atomic<int> wakes = 0;
    int consumed = 0;
    const RxConsumer consumer{.fn = [](void* user, const BusMessage&) { ++*static_cast<int*>(user); },
                              .user = &consumed};
    Inbox inbox;
    Trace trace;
    std::vector<BusMessage> scratch;
    constexpr int kPerThread = 20000;
    std::thread rx([&]
    {
        for (int i = 0; i < kPerThread; i += 100)
        {
            RxDeliver(inbox, std::span(&consumer, 1), Numbered(i, 100), [] { ++wakes; });
        }
    });
    while (trace.end < kPerThread)
    {
        InboxTake(inbox, scratch);
        TraceAppendSorted(trace, scratch);
    }
    rx.join();
    InboxTake(inbox, scratch);
    TraceAppendSorted(trace, scratch);
    CHECK(trace.end == kPerThread);
    CHECK(consumed == kPerThread);
    CHECK(wakes == kPerThread / 100);
    CHECK(TraceAt(trace, kPerThread - 1).ts_ns == kPerThread - 1);
}

TEST_CASE("two interfaces with overlapping times drain into a time-ordered trace")
{
    Inbox a;
    Inbox inbox;
    const auto frame = [](uint16_t iface, int64_t timestamp_ns) { return BusMessage{.iface = iface, .ts_ns = timestamp_ns}; };
    a.msgs = {frame(0, 10), frame(0, 30), frame(0, 30), frame(0, 50)};
    inbox.msgs = {frame(1, 20), frame(1, 30), frame(1, 40)};
    Trace trace;
    std::vector<BusMessage> batch;
    InboxTake(a, batch);
    InboxTake(inbox, batch);
    TraceAppendSorted(trace, batch);

    CHECK(batch.empty());
    CHECK(a.msgs.empty());
    CHECK(inbox.msgs.empty());
    const std::vector<std::pair<int64_t, uint16_t>> expected = {
        {10, 0}, {20, 1}, {30, 0}, {30, 0}, {30, 1}, {40, 1}, {50, 0}}; // stable on ties
    REQUIRE(TraceSize(trace) == expected.size());
    for (uint64_t i = 0; i < expected.size(); ++i)
    {
        CAPTURE(i);
        CHECK(TraceAt(trace, i).ts_ns == expected[i].first);
        CHECK(TraceAt(trace, i).iface == expected[i].second);
    }
}

// T87b a1 F6: a frame of vcan1 lands one main-loop frame after a newer one of vcan0; the trace
// keeps arrival order, the copy that files and scripts get is in time order.
TEST_CASE("trace_copy is time-ordered across main-loop batches")
{
    const auto frame = [](uint16_t iface, int64_t timestamp_ns) { return BusMessage{.iface = iface, .ts_ns = timestamp_ns}; };
    Trace trace;
    std::vector<BusMessage> batch = {frame(0, 10), frame(0, 30)};
    TraceAppendSorted(trace, batch);
    batch = {frame(1, 20), frame(0, 40)};
    TraceAppendSorted(trace, batch);

    CHECK(TraceAt(trace, 2).ts_ns == 20); // arrival order in the trace
    const std::vector<BusMessage> copy = TraceCopy(trace);
    const std::vector<std::pair<int64_t, uint16_t>> expected = {{10, 0}, {20, 1}, {30, 0}, {40, 0}};
    REQUIRE(copy.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        CAPTURE(i);
        CHECK(copy[i].ts_ns == expected[i].first);
        CHECK(copy[i].iface == expected[i].second);
    }
}
