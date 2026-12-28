/*
  Copyright (c) 2026 Schildkroet

  This file is part of Kraken Explorer.

  Kraken Explorer is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 2 of the License, or
  (at your option) any later version.

  Kraken Explorer is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with Kraken Explorer.  If not, see <http://www.gnu.org/licenses/>.
*/

// One frame of a frame cache (ui/frame_cache.cpp) as stored on disk and mmap'ed: 32 bytes instead
// of BusMessage's 88, so an 8 GB candump makes a ~5 GB cache instead of 16 and the build writes
// a third of the bytes. Up to 8 data bytes (classic CAN, LIN: nearly every frame) are inline; a
// longer payload (CAN FD) lives in the cache's overflow area of 64-byte payloads and `data`
// holds its index. Decoded into a BusMessage on every read (one memcpy). In core because the
// Trace's file view (core/trace.h) reads these records in place.

#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

#include "core/bus_message.h"

struct FrameCacheRec
{
    int64_t ts_ns = 0;
    uint32_t id = 0;
    uint16_t flags = 0;
    uint16_t errors = 0;
    uint16_t iface = 0;
    uint8_t dlc = 0;
    uint8_t len = 0;                // > 8: data[0..4) is the uint32 index of the payload in the overflow area
    BusType type = BusType::kCan;
    uint8_t reserved[3] = {};
    uint8_t data[8] = {};
};
static_assert(sizeof(FrameCacheRec) == 32 && std::is_trivially_copyable_v<FrameCacheRec>);

using FrameCachePayload = std::array<uint8_t, kBusMaxDataBytes>;

// The caller stores message.data at overflow[overflow_index] when m.len > 8 (ignored otherwise).
[[nodiscard]] inline FrameCacheRec FrameCacheEncode(const BusMessage& message, uint32_t overflow_index) noexcept
{
    FrameCacheRec frame_cache_rec{.ts_ns = message.ts_ns, .id = message.id, .flags = message.flags, .errors = message.errors, .iface = message.iface,
                    .dlc = message.dlc, .len = message.len, .type = message.type};
    if (message.len > 8)
    {
        std::memcpy(frame_cache_rec.data, &overflow_index, sizeof overflow_index);
    }
    else
    {
        std::memcpy(frame_cache_rec.data, message.data.data(), sizeof frame_cache_rec.data);
    }
    return frame_cache_rec;
}

[[nodiscard]] inline BusMessage FrameCacheDecode(const FrameCacheRec& frame_cache_rec, std::span<const FrameCachePayload> overflow) noexcept
{
    BusMessage message{.id = frame_cache_rec.id, .flags = frame_cache_rec.flags, .errors = frame_cache_rec.errors, .iface = frame_cache_rec.iface, .dlc = frame_cache_rec.dlc, .len = frame_cache_rec.len,
                 .type = frame_cache_rec.type, .ts_ns = frame_cache_rec.ts_ns};
    if (frame_cache_rec.len > 8)
    {
        uint32_t index = 0;
        std::memcpy(&index, frame_cache_rec.data, sizeof index);
        message.data = overflow[index];
    }
    else
    {
        std::memcpy(message.data.data(), frame_cache_rec.data, sizeof frame_cache_rec.data);
    }
    return message;
}
