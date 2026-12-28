// A frame's VIF1 DMA chain, taken apart far enough to compare it with the
// chain before it: what data it carries, and where in guest memory each piece
// of that lives.
#pragma once

#include "runtime/ps2_graphics_tap.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace dq8::gfx {

inline constexpr uint32_t kVifNop = 0x00u;
inline constexpr uint32_t kVifStcycl = 0x01u;
inline constexpr uint32_t kVifOffset = 0x02u;
inline constexpr uint32_t kVifBase = 0x03u;
inline constexpr uint32_t kVifFlushe = 0x10u;
inline constexpr uint32_t kVifFlush = 0x11u;
inline constexpr uint32_t kVifFlusha = 0x13u;
inline constexpr uint32_t kVifMscal = 0x14u;
inline constexpr uint32_t kVifMscnt = 0x17u;
inline constexpr uint32_t kVifStmask = 0x20u;
inline constexpr uint32_t kVifStrow = 0x30u;
inline constexpr uint32_t kVifStcol = 0x31u;
inline constexpr uint32_t kVifMpg = 0x4au;
inline constexpr uint32_t kVifDirect = 0x50u;
inline constexpr uint32_t kVifDirectHl = 0x51u;
inline constexpr uint32_t kVifUnpack = 0x60u;  // and above, by format
inline constexpr uint32_t kVifUnpackV4_32 = 0x6cu;
inline constexpr uint32_t kVifFromTops = 0x8000u;  // in an UNPACK's immediate

class DisplayList {
public:
    // A VIF code and the data behind it. Codes without data are left out.
    struct Item {
        uint32_t code;     // without its interrupt bit
        uint32_t offset;   // of the data, in the chain
        uint32_t size;
        uint32_t source;   // guest address of the data
        uint32_t carried;  // so much of a DIRECT is pixels, of an image begun before

        uint32_t command() const { return code >> 24u; }
        uint32_t immediate() const { return code & 0xffffu; }
        uint32_t vectors() const {
            const uint32_t num = (code >> 16u) & 0xffu;
            return num != 0u ? num : 256u;
        }
        bool packet() const { return command() == kVifDirect || command() == kVifDirectHl; }
        // Vertices go to whichever buffer is free, inputs to an address.
        bool mesh() const { return command() >= kVifUnpack && (immediate() & kVifFromTops) != 0u; }
        // Whole vectors, one after the other.
        bool inputs() const {
            return command() == kVifUnpackV4_32 && (immediate() & kVifFromTops) == 0u && size == vectors() * 16u;
        }
    };

    // The items one DMA tag brought in, so they lie together in guest memory:
    // a mesh, a set of matrices, a GS packet.
    struct Run {
        uint32_t first;  // item
        uint32_t count;
        uint32_t shape;  // a hash of the codes
        uint32_t begin;  // of its bytes, which go on to where the next run's begin
        bool within;     // an image begun before goes on

        // Each item has its counterpart.
        bool alike(const Run &other) const { return shape == other.shape && count == other.count; }
    };

    explicit DisplayList(std::shared_ptr<const DmaChain> chain);

    const std::shared_ptr<const DmaChain> &chain() const { return m_chain; }
    const std::vector<uint8_t> &bytes() const { return m_chain->data; }
    const std::vector<Item> &items() const { return m_items; }
    const std::vector<Run> &runs() const { return m_runs; }
    const uint8_t *data(const Item &item) const { return m_chain->data.data() + item.offset; }
    uint32_t source(const Run &run) const { return m_items[run.first].source; }
    uint32_t end(uint32_t run) const { return run + 1u < m_runs.size() ? m_runs[run + 1u].begin : m_end; }

    // Every code of a run in order, and its item if it has data.
    template <class Visit>
    void visit(uint32_t run, Visit &&visit) const {
        const Item *item = m_items.data() + m_runs[run].first, *const last = item + m_runs[run].count;
        for (uint32_t at = m_runs[run].begin, stop = end(run); at + 4u <= stop; at += 4u) {
            if (item != last && item->offset == at + 4u) {
                visit(item->code, item);
                at += item->size;
                ++item;
            } else {
                uint32_t code;
                std::memcpy(&code, m_chain->data.data() + at, sizeof(code));
                visit(code & 0x7fffffffu, static_cast<const Item *>(nullptr));
            }
        }
    }

private:
    std::shared_ptr<const DmaChain> m_chain;
    std::vector<Item> m_items;
    std::vector<Run> m_runs;
    uint32_t m_end = 0u;  // where the last whole code ends
};

} // namespace dq8::gfx
