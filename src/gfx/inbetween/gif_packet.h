// GIF packets, as far as a display list is looked into.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace dq8::gfx {

template <class T>
T load(const uint8_t *data) {
    T value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

// GS register numbers, as descriptors and as addresses.
inline constexpr uint32_t kRgbaq = 0x01u, kSt = 0x02u, kUv = 0x03u, kXyzf2 = 0x04u, kXyz2 = 0x05u;
inline constexpr uint32_t kXyzf3 = 0x0cu, kXyz3 = 0x0du, kAddressData = 0x0eu;
inline constexpr uint32_t kTex0 = 0x06u, kTex0Other = 0x07u, kClampOther = 0x09u;
inline constexpr uint32_t kTex1 = 0x14u, kTexflush = 0x3fu, kScissor1 = 0x40u, kScissor2 = 0x41u;
inline constexpr uint32_t kFrame = 0x4cu, kFrameOther = 0x4du;
inline constexpr uint32_t kBitbltbuf = 0x50u;  // here and above: transfers and signals
inline constexpr uint32_t kTrxdir = 0x53u, kWithinMemory = 2u;  // from GS memory to GS memory

constexpr bool isPosition(uint32_t reg) { return reg == kXyzf2 || reg == kXyz2 || reg == kXyzf3 || reg == kXyz3; }

struct GifTag {
    uint32_t loops, format, registers;
    uint64_t descriptors;
    uint32_t bytes;

    explicit GifTag(const uint8_t *data) {
        const uint64_t low = load<uint64_t>(data);
        loops = low & 0x7fffu;
        format = (low >> 58u) & 3u;
        registers = low >> 60u ? static_cast<uint32_t>(low >> 60u) : 16u;
        descriptors = load<uint64_t>(data + 8);
        bytes = format == 0u ? loops * registers * 16u
                             : (format == 1u ? (loops * registers + 1u) / 2u * 16u : loops * 16u);
    }
    bool image() const { return format >= 2u; }
    uint32_t descriptor(uint32_t index) const { return (descriptors >> (4u * index)) & 15u; }
};

// Calls `write` with each register that comes in packed form and where its
// value is, and `other` with each tag that has something else behind it.
template <class Write, class Other>
void readPackets(const uint8_t *data, uint32_t first, uint32_t size, Write &&write, Other &&other) {
    for (uint32_t at = first; at + 16u <= size;) {
        const GifTag tag(data + at);
        at += 16u;
        const uint32_t end = at + std::min(tag.bytes, size - at);
        if (tag.format != 0u)
            other(tag, end - at);
        else
            for (uint32_t k = 0u; at + 16u <= end; ++k, at += 16u) {
                const uint32_t reg = tag.descriptor(k % tag.registers);
                write(reg == kAddressData ? uint32_t{data[at + 8u]} : reg, at);
            }
        at = end;
    }
}

} // namespace dq8::gfx
