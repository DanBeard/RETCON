#pragma once

// These helpers operate byte-by-byte so they work on any pointer
// regardless of source alignment. They do not assume or require
// naturally-aligned addresses.

#include <cstddef>
#include <cstdint>

namespace crns::be {

// Read N bytes big-endian into a uintN_t. Caller guarantees range is large enough.

constexpr uint16_t read_u16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

// 3-byte (u24) and 5-byte (u40) big-endian fields: Resource part/segment
// counts, LXST/RNode frame lengths and the 40-bit announce timestamp
// (RNS/Resource.py, RNS/Identity.py announce emit). Same contract as above.
constexpr uint32_t read_u24(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

constexpr uint64_t read_u40(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(p[0]) << 32) | (static_cast<uint64_t>(p[1]) << 24) |
           (static_cast<uint64_t>(p[2]) << 16) | (static_cast<uint64_t>(p[3]) << 8) |
           static_cast<uint64_t>(p[4]);
}

constexpr uint32_t read_u32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

constexpr uint64_t read_u64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(p[0]) << 56) | (static_cast<uint64_t>(p[1]) << 48) |
           (static_cast<uint64_t>(p[2]) << 40) | (static_cast<uint64_t>(p[3]) << 32) |
           (static_cast<uint64_t>(p[4]) << 24) | (static_cast<uint64_t>(p[5]) << 16) |
           (static_cast<uint64_t>(p[6]) << 8) | static_cast<uint64_t>(p[7]);
}

// Write big-endian. Returns number of bytes written (always sizeof value).

constexpr size_t write_u16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
    return sizeof(v);
}

// v is truncated to its low 24 / 40 bits (callers range-check first).
constexpr size_t write_u24(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>(v & 0xFF);
    return 3;
}

constexpr size_t write_u40(uint8_t* p, uint64_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 32) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[4] = static_cast<uint8_t>(v & 0xFF);
    return 5;
}

constexpr size_t write_u32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
    return sizeof(v);
}

constexpr size_t write_u64(uint8_t* p, uint64_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 56) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 48) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 40) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 32) & 0xFF);
    p[4] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[5] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[6] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[7] = static_cast<uint8_t>(v & 0xFF);
    return sizeof(v);
}

}  // namespace crns::be
