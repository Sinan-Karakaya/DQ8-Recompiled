// GS local memory by the block: 256 bytes, 32 to a page.
//
// Every pixel format fills whole blocks and only differs in how it arranges
// them, so a block is the finest unit two views of the same memory agree on.
// Caches that follow memory block by block can tell a palette upload from the
// texture beside it, where page-sized tracking sees both change.
#pragma once

#include "gfx/gs/gs_vram.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace dq8::gfx {

inline constexpr uint32_t kGsBlockBytes = 256u;
inline constexpr uint32_t kGsBlocksPerPage = kGsPageBytes / kGsBlockBytes;
inline constexpr uint32_t kGsBlockCount = kGsPageCount * kGsBlocksPerPage;

struct GsBlockLayout {
    uint32_t width = 0u, height = 0u;  // pixels in a block
    uint32_t columns = 0u, rows = 0u;  // blocks in a page
    // Row by row, each block's place in its page.
    std::array<uint8_t, 32> place{};

    bool valid() const { return width != 0u; }
    uint32_t pageWidth() const { return width * columns; }
    uint32_t pageHeight() const { return height * rows; }
    // Zero for a buffer narrower than a page, whose page rows then all land
    // on the same page.
    uint32_t pagesPerRow(uint32_t bufferWidth) const { return bufferWidth * 64u / pageWidth(); }
};

// Not valid() for a PSM the GS does not define.
const GsBlockLayout &gsBlockLayout(uint32_t psm);

// False for formats that leave some bits of every pixel's word alone (CT24
// and the ones stored in its upper byte): covering a block does not replace it.
bool gsFillsBlocks(uint32_t psm);

// Walks the page-sized cells of a buffer that a rectangle reaches, row by
// row: visit(first, touched, covered) gets the block a cell starts at and,
// counted from there, the blocks the rectangle touches and the ones among
// them that lie entirely inside it. `first` is not wrapped to local memory.
template <class Visit>
void gsForEachCell(uint32_t base, uint32_t bufferWidth, uint32_t psm, uint32_t x, uint32_t y,
                   uint32_t width, uint32_t height, Visit &&visit) {
    const GsBlockLayout &layout = gsBlockLayout(psm);
    if (width == 0u || height == 0u || !layout.valid())
        return;
    const uint32_t pageWidth = layout.pageWidth(), pageHeight = layout.pageHeight();
    const uint32_t pagesPerRow = layout.pagesPerRow(bufferWidth);
    const uint32_t x1 = x + width, y1 = y + height;
    for (uint32_t row = y / pageHeight; row * pageHeight < y1; ++row) {
        const uint32_t top = std::max(y, row * pageHeight) - row * pageHeight;
        const uint32_t bottom = std::min(y1, (row + 1u) * pageHeight) - row * pageHeight;
        for (uint32_t column = x / pageWidth; column * pageWidth < x1; ++column) {
            const uint32_t left = std::max(x, column * pageWidth) - column * pageWidth;
            const uint32_t right = std::min(x1, (column + 1u) * pageWidth) - column * pageWidth;
            uint32_t touched = 0u, covered = 0u;
            if (left == 0u && top == 0u && right == pageWidth && bottom == pageHeight) {
                touched = covered = ~0u;
            } else {
                for (uint32_t by = top / layout.height; by * layout.height < bottom; ++by) {
                    const bool wholeRow = by * layout.height >= top && (by + 1u) * layout.height <= bottom;
                    for (uint32_t bx = left / layout.width; bx * layout.width < right; ++bx) {
                        const uint32_t bit = 1u << layout.place[by * layout.columns + bx];
                        touched |= bit;
                        if (wholeRow && bx * layout.width >= left && (bx + 1u) * layout.width <= right)
                            covered |= bit;
                    }
                }
            }
            visit(base + (row * pagesPerRow + column) * kGsBlocksPerPage, touched, covered);
        }
    }
}

// The same by page of local memory: visit(page, touched, covered). A page can
// come up twice when the base lies within one.
template <class Visit>
void gsForEachPage(uint32_t base, uint32_t bufferWidth, uint32_t psm, uint32_t x, uint32_t y,
                   uint32_t width, uint32_t height, Visit &&visit) {
    gsForEachCell(base, bufferWidth, psm, x, y, width, height,
                  [&](uint32_t first, uint32_t touched, uint32_t covered) {
        // A base within a page pushes the last blocks into the next one.
        const uint64_t touchedBits = uint64_t(touched) << (first & 31u);
        const uint64_t coveredBits = uint64_t(covered) << (first & 31u);
        const uint32_t page = first >> 5u;
        if (uint32_t(touchedBits) != 0u)
            visit(page % kGsPageCount, uint32_t(touchedBits), uint32_t(coveredBits));
        if ((touchedBits >> 32u) != 0u)
            visit((page + 1u) % kGsPageCount, uint32_t(touchedBits >> 32u), uint32_t(coveredBits >> 32u));
    });
}

// One block's pixels, unswizzled into rows `stride` elements apart. Indexed
// formats give one index per element.
void gsReadBlock32(const uint8_t *block, uint32_t *out, uint32_t stride);
void gsReadBlock16(const uint8_t *block, uint16_t *out, uint32_t stride);
void gsReadBlock8(const uint8_t *block, uint8_t *out, uint32_t stride);
void gsReadBlock4(const uint8_t *block, uint8_t *out, uint32_t stride);

// The formats the two below take: all but the ones in a word's upper byte.
bool gsPacksBlocks(uint32_t psm);
// A block, or pixels x0 to x1 of one row of it, from data packed as transfers
// pack it. T4 wants an even x0.
void gsWriteBlock(uint32_t psm, uint8_t *block, const uint8_t *in, uint32_t rowBytes);
void gsWriteBlockRow(uint32_t psm, uint8_t *block, uint32_t y, uint32_t x0, uint32_t x1, const uint8_t *in);

// Where a block's pixel lives in it: the 32-bit word, and for narrower
// formats the bit its value starts at.
struct GsPixelPlace {
    uint8_t word = 0u;
    uint8_t shift = 0u;
};
GsPixelPlace gsPixelPlace(uint32_t psm, uint32_t x, uint32_t y);

} // namespace dq8::gfx
