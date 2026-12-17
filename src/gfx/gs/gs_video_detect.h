// Recognises a video frame the game uploads as 16x16 CT32 blocks.
//
// MPEG decoding writes each macroblock-sized piece of the frame into local
// memory as a 16x16 CT32 host-to-local transfer. Nothing in the transfer says
// "this is video", so the detector watches the stream instead: a run of such
// blocks that fills a frame-sized rectangle at one destination is a video
// texture. Pure bookkeeping over GSTransferCommand, with no device involved.
#pragma once

#include "gfx/gs/gs_vram.h"
#include "runtime/gs/gs_types.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace dq8::gfx {

class GsVideoDetector {
public:
    // Destinations tracked at once. A block at a new (dbp, dbw) takes a free
    // slot, or evicts the one used longest ago.
    static constexpr size_t kSlotCount = 8;

    // Forgets every slot. The generation counter keeps counting, so a video
    // seen after a reset is always newer than one seen before it.
    void reset();

    // Feeds one transfer, in stream order.
    //  - A block (direction 0, CT32, 16x16, dsax and dsay multiples of 16) is
    //    counted in its destination's slot and takes the next generation. It
    //    also clears every other slot whose pages it touches.
    //  - Any other transfer that writes local memory (direction 0 or 2) clears
    //    the slots whose pages it touches.
    //  - Everything else is ignored.
    void noteTransfer(const GSTransferCommand &command);

    // Clears every slot whose pages overlap pages. For writes that do not
    // arrive as a GSTransferCommand.
    void invalidatePages(const GsPageSet &pages);

    // True when a slot matches a texture at (tbp0, tbw) in psm CT32: at least
    // 256 blocks, at least 256 pixels wide and 128 high. On success width and
    // height receive the slot's extent in pixels, and generation the generation
    // of its last accepted block. On failure all three are set to 0.
    bool match(uint32_t tbp0, uint32_t tbw, uint32_t psm,
               uint32_t &width, uint32_t &height, uint64_t &generation) const;

private:
    struct Slot {
        uint32_t dbp = 0;
        uint32_t dbw = 0;
        // Zero marks an empty slot.
        uint32_t tiles = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        // Pages covered by width x height at dbp and dbw, CT32.
        GsPageSet pages;
        uint64_t generation = 0;
        uint64_t lastUse = 0;
    };

    std::array<Slot, kSlotCount> m_slots{};
    uint64_t m_clock = 0;
    // Global and never reset, so generations are unique across resets.
    uint64_t m_generation = 0;
};

}  // namespace dq8::gfx
