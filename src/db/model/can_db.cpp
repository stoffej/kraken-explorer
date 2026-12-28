/*

  Copyright (c) 2015, 2016 Hubert Denkmair <hubert@denkmair.de>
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

#include "can_db.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <format>

CanDbMessage* CanDbFindMessage(CanDb& db, uint32_t raw_id)
{
    const auto it = db.messages.find(raw_id);
    return (it != db.messages.end()) ? &it->second : nullptr;
}

CanDbSignal* CanDbFindSignal(CanDbMessage& msg, std::string_view name)
{
    const auto it = std::ranges::find(msg.signals, name, &CanDbSignal::name);
    return it != msg.signals.end() ? &*it : nullptr;
}

const CanDbSignal* CanDbMuxer(const CanDbMessage& msg)
{
    if (msg.muxer < 0 || static_cast<size_t>(msg.muxer) >= msg.signals.size())
    {
        return nullptr;
    }
    return &msg.signals[static_cast<size_t>(msg.muxer)];
}

void CanDbUpdateFrom(CanDb& db, const CanDb& other)
{
    for (const auto& [raw_id, other_msg] : other.messages)
    {
        CanDbMessage& my_msg = db.messages[raw_id];
        my_msg.raw_id = raw_id;
        my_msg.name = other_msg.name;
        my_msg.dlc = other_msg.dlc;
        my_msg.comment = other_msg.comment;

        // The muxer is what CanSignalPresent() consults to decide whether a muxed
        // signal is decoded at all; copying the per-signal is_muxer flag does not
        // establish it. Rebuilt from `other`, cleared first so a message that lost its
        // multiplexer does not keep pointing at a stale signal.
        my_msg.muxer = -1;

        for (const auto& other_sig : other_msg.signals)
        {
            const auto idx = static_cast<size_t>(
                std::ranges::find(my_msg.signals, other_sig.name, &CanDbSignal::name) - my_msg.signals.begin());
            if (idx == my_msg.signals.size())
            {
                my_msg.signals.push_back(CanDbSignal{.name = other_sig.name});
            }
            CanDbSignal& my_sig = my_msg.signals[idx];
            // Everything but the value table, as before the port.
            auto value_table = std::move(my_sig.value_table);
            my_sig = other_sig;
            my_sig.value_table = std::move(value_table);

            if (other_sig.is_muxer)
            {
                my_msg.muxer = static_cast<int>(idx);
            }
        }
    }
}

uint64_t CanSignalExtractRaw(const CanDbSignal& sig, const BusMessage& message) noexcept
{
    return ExtractRawSignal(message, sig.start_bit, sig.length, sig.big_endian);
}

double CanSignalRawToPhysical(const CanDbSignal& sig, uint64_t raw) noexcept
{
    if (sig.value_type == SignalValueType::kFloat32 && sig.length == 32)
    {
        return static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(raw))) * sig.factor + sig.offset;
    }
    if (sig.value_type == SignalValueType::kFloat64 && sig.length == 64)
    {
        return std::bit_cast<double>(raw) * sig.factor + sig.offset;
    }
    // A length outside 1..64 bits cannot be sign-extended: the shift width would be
    // 64 (or negative), which is undefined behaviour. DBC files are not validated on
    // that field, so fall back to the unsigned reading.
    if (sig.is_unsigned || sig.length == 0 || sig.length > 64)
    {
        return static_cast<double>(raw) * sig.factor + sig.offset;
    }
    int64_t signed_raw = static_cast<int64_t>(raw << (64 - sig.length));
    signed_raw >>= (64 - sig.length);
    return static_cast<double>(signed_raw) * sig.factor + sig.offset;
}

double CanSignalExtractPhysical(const CanDbSignal& sig, const BusMessage& message) noexcept
{
    return CanSignalRawToPhysical(sig, CanSignalExtractRaw(sig, message));
}

void CanSignalInjectRaw(const CanDbSignal& sig, BusMessage& message, uint64_t raw) noexcept
{
    InjectRawSignal(message, sig.start_bit, sig.length, sig.big_endian, raw);
}

void CanSignalInjectPhysical(const CanDbSignal& sig, BusMessage& message, double physical) noexcept
{
    const double raw_double = (physical - sig.offset) / sig.factor;
    uint64_t raw;
    if (sig.value_type == SignalValueType::kFloat32 && sig.length == 32)
    {
        raw = std::bit_cast<uint32_t>(static_cast<float>(raw_double));
    }
    else if (sig.value_type == SignalValueType::kFloat64 && sig.length == 64)
    {
        raw = std::bit_cast<uint64_t>(raw_double);
    }
    else if (sig.is_unsigned)
    {
        raw = static_cast<uint64_t>(std::round(raw_double < 0.0 ? 0.0 : raw_double));
    }
    else
    {
        raw = static_cast<uint64_t>(static_cast<int64_t>(std::round(raw_double)));
    }
    CanSignalInjectRaw(sig, message, raw);
}

std::string_view CanSignalValueName(const CanDbSignal& sig, uint64_t value)
{
    const auto it = sig.value_table.find(value);
    return (it != sig.value_table.end()) ? std::string_view(it->second) : std::string_view();
}

bool CanSignalPresent(const CanDbMessage& msg, const CanDbSignal& sig, const BusMessage& message) noexcept
{
    if (message.id != (msg.raw_id & kCanIdMaskExtended))
    {
        return false;
    }
    if (sig.start_bit + sig.length > 8 * message.len)
    {
        return false;
    }
    if (!sig.is_muxed)
    {
        return true;
    }
    const CanDbSignal* muxer = CanDbMuxer(msg);
    return muxer && sig.mux_value == CanSignalExtractRaw(*muxer, message);
}

namespace
{

// Decimal places of x, up to 9 (0.0057 -> 4, 1e-07 -> 7, 2 -> 0).
int DecimalsOf(double x)
{
    double scale = 1.0;
    for (int d = 0; d < 9; ++d, scale *= 10.0)
    {
        const double rounded = std::round(x * scale);
        if ((rounded != 0.0 || x == 0.0) && std::abs(x * scale - rounded) < 1e-6)
        {
            return d;
        }
    }
    return 9;
}

} // namespace

std::string CanSignalPrintf(const CanDbSignal& sig)
{
    switch (sig.value_type)
    {
    case SignalValueType::kFloat32:
        return "%.7g";
    case SignalValueType::kFloat64:
        return "%.15g";
    case SignalValueType::kInteger:
        break;
    }
    return std::format("%.{}f", std::max(DecimalsOf(sig.factor), DecimalsOf(sig.offset)));
}

std::string CanSignalFormat(const CanDbSignal& sig, double value)
{
    std::array<char, 64> buf{};
    std::snprintf(buf.data(), buf.size(), CanSignalPrintf(sig).c_str(), value);
    std::string out = buf.data();
    if (out.starts_with('-') && out.find_first_not_of("-0.") == std::string::npos)
    {
        out.erase(0, 1);
    }
    return out;
}
