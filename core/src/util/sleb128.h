// Signed LEB128 reader, for the debug info streams.
#pragma once

#include <cstdint>

namespace hbc {

// 7 bits per byte, bit 7 = continuation. Returns 0 if `limit` is hit. Bits past
// the 64th (only in a corrupt stream) are ignored.
inline int64_t readSLEB128(const uint8_t* data, uint32_t limit, uint32_t& pos) {
    uint64_t result = 0;
    uint32_t shift  = 0;
    uint8_t  byte   = 0;
    do {
        if (pos >= limit) return 0;
        byte = data[pos++];
        if (shift < 64) result |= static_cast<uint64_t>(byte & 0x7F) << shift;
        shift += 7;
    } while (byte & 0x80);
    if (shift < 64 && (byte & 0x40)) result |= ~uint64_t{0} << shift;
    return static_cast<int64_t>(result);
}

} // namespace hbc
