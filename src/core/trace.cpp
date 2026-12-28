#include "core/trace.h"

#include <algorithm>
#include <format>

#include "core/log.h"

void TraceAppend(Trace& trace, std::span<const BusMessage> msgs)
{
    if (!trace.file.empty() && !msgs.empty())
    {
        TraceClear(trace); // live frames end the file view
    }
    while (!msgs.empty())
    {
        const std::size_t used = (trace.end - trace.begin) % kTraceChunkSize;
        if (used == 0 && TraceSize(trace) == trace.chunks.size() * kTraceChunkSize)
        {
            trace.chunks.push_back(std::make_unique_for_overwrite<BusMessage[]>(kTraceChunkSize));
        }
        const std::size_t count = std::min(msgs.size(), kTraceChunkSize - used);
        std::copy_n(msgs.begin(), count, trace.chunks.back().get() + used);
        trace.end += count;
        msgs = msgs.subspan(count);
    }

    // Drop the oldest whole chunk while at least max_size messages would remain: O(1) per chunk.
    bool pruned = false;
    while (trace.chunks.size() > 1 && TraceSize(trace) - kTraceChunkSize >= trace.max_size)
    {
        trace.chunks.pop_front();
        trace.begin += kTraceChunkSize;
        pruned = true;
    }
    if (pruned && !trace.prune_warned)
    {
        trace.prune_warned = true; // once per trace, keeps the log readable
        LogWarning(std::format("Trace reached its limit of {} messages, oldest messages are discarded", trace.max_size));
    }
}

void TraceClear(Trace& trace)
{
    trace.chunks.clear();
    trace.file = {};
    trace.file_overflow = {};
    trace.begin = trace.end; // indices keep counting, so stale indices never alias new messages
    trace.prune_warned = false;
    ++trace.clears;
}

void TraceOpenFile(Trace& trace, std::span<const FrameCacheRec> file, std::span<const FrameCachePayload> overflow)
{
    TraceClear(trace);
    trace.file = file;
    trace.file_overflow = overflow;
    trace.end = trace.begin + file.size();
}

void RxDeliver(Inbox& inbox, std::span<const RxConsumer> consumers, std::span<const BusMessage> msgs,
                void (*wake)())
{
    for (const auto& message : msgs)
    {
        for (const auto& rx_consumer : consumers)
        {
            rx_consumer.fn(rx_consumer.user, message);
        }
    }
    {
        std::scoped_lock lock(inbox.mutex);
        inbox.msgs.insert(inbox.msgs.end(), msgs.begin(), msgs.end());
    }
    if (wake)
    {
        wake();
    }
}

void InboxTake(Inbox& inbox, std::vector<BusMessage>& batch)
{
    std::scoped_lock lock(inbox.mutex);
    batch.insert(batch.end(), inbox.msgs.begin(), inbox.msgs.end());
    inbox.msgs.clear();
}

void TraceAppendSorted(Trace& trace, std::vector<BusMessage>& batch)
{
    // The batch is one already-sorted run per interface: merging the runs is O(n) where a full
    // stable sort of ~10k frames per frame cost the main thread ~20 % under a flood.
    // Stable merges give exactly the stable_sort result; many runs (jittery timestamps) fall back.
    const auto proj = &BusMessage::ts_ns;
    auto mid = std::ranges::is_sorted_until(batch, {}, proj);
    for (int runs = 0; mid != batch.end() && runs < 8; ++runs)
    {
        const auto last = std::ranges::is_sorted_until(mid, batch.end(), {}, proj);
        std::ranges::inplace_merge(batch.begin(), mid, last, {}, proj);
        mid = last;
    }
    if (mid != batch.end())
    {
        std::ranges::stable_sort(batch, {}, proj); // stable: each interface keeps its order
    }
    TraceAppend(trace, batch);
    batch.clear();
}
