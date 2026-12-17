#include "gfx/gs/gs_video_detect.h"

#include "gfx/gs/gs_vram.h"

#include <algorithm>

namespace dq8::gfx {

namespace {

constexpr uint32_t kBlockSize = 16u;
constexpr uint32_t kMatchTiles = 256u;
constexpr uint32_t kMatchWidth = 256u;
constexpr uint32_t kMatchHeight = 128u;
// Transfer directions that write local memory: host to local, local to local.
constexpr uint32_t kDirectionHostToLocal = 0u;
constexpr uint32_t kDirectionLocalToLocal = 2u;

bool isBlock(const GSTransferCommand &command) {
    return command.direction == kDirectionHostToLocal &&
           (command.bitbltbuf.dpsm & 0x3fu) == GS_PSM_CT32 &&
           command.trxreg.rrw == kBlockSize && command.trxreg.rrh == kBlockSize &&
           command.trxpos.dsax % kBlockSize == 0u &&
           command.trxpos.dsay % kBlockSize == 0u;
}

}  // namespace

void GsVideoDetector::reset() {
    m_slots = {};
    m_clock = 0;
}

void GsVideoDetector::noteTransfer(const GSTransferCommand &command) {
    if (command.direction != kDirectionHostToLocal &&
        command.direction != kDirectionLocalToLocal)
        return;

    if (!isBlock(command)) {
        GsPageSet written;
        gsMarkPages(written, command.bitbltbuf.dbp, command.bitbltbuf.dbw,
                    command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        invalidatePages(written);
        return;
    }

    const uint32_t dbp = command.bitbltbuf.dbp;
    const uint32_t dbw = command.bitbltbuf.dbw;

    Slot *slot = nullptr;
    for (Slot &candidate : m_slots) {
        if (candidate.tiles != 0u && candidate.dbp == dbp && candidate.dbw == dbw) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        // A free slot if there is one, otherwise the least recently used.
        Slot *victim = nullptr;
        for (Slot &candidate : m_slots) {
            if (candidate.tiles == 0u) {
                victim = &candidate;
                break;
            }
            if (victim == nullptr || candidate.lastUse < victim->lastUse)
                victim = &candidate;
        }
        *victim = Slot{};
        victim->dbp = dbp;
        victim->dbw = dbw;
        slot = victim;
    }

    ++m_clock;
    ++slot->tiles;
    const uint32_t width = std::max(slot->width,
                                    static_cast<uint32_t>(command.trxpos.dsax) + kBlockSize);
    const uint32_t height = std::max(slot->height,
                                     static_cast<uint32_t>(command.trxpos.dsay) + kBlockSize);
    if (width != slot->width || height != slot->height) {
        slot->width = width;
        slot->height = height;
        slot->pages.reset();
        gsMarkPages(slot->pages, dbp, dbw, GS_PSM_CT32, width, height);
    }
    slot->generation = ++m_generation;
    slot->lastUse = m_clock;

    // The block overwrites its own pages, so any other slot sharing them is stale.
    GsPageSet blockPages;
    gsMarkPages(blockPages, dbp, dbw, GS_PSM_CT32, kBlockSize, kBlockSize,
                command.trxpos.dsax, command.trxpos.dsay);
    for (Slot &other : m_slots) {
        if (&other == slot || other.tiles == 0u)
            continue;
        if ((other.pages & blockPages).any())
            other = Slot{};
    }
}

void GsVideoDetector::invalidatePages(const GsPageSet &pages) {
    for (Slot &slot : m_slots) {
        if (slot.tiles != 0u && (slot.pages & pages).any())
            slot = Slot{};
    }
}

bool GsVideoDetector::match(uint32_t tbp0, uint32_t tbw, uint32_t psm,
                            uint32_t &width, uint32_t &height,
                            uint64_t &generation) const {
    width = 0u;
    height = 0u;
    generation = 0u;
    if ((psm & 0x3fu) != GS_PSM_CT32)
        return false;
    for (const Slot &slot : m_slots) {
        if (slot.tiles >= kMatchTiles && slot.dbp == tbp0 && slot.dbw == tbw &&
            slot.width >= kMatchWidth && slot.height >= kMatchHeight) {
            width = slot.width;
            height = slot.height;
            generation = slot.generation;
            return true;
        }
    }
    return false;
}

}  // namespace dq8::gfx
