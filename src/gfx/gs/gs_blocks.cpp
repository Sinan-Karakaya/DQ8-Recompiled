#include "gfx/gs/gs_blocks.h"

#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <cstring>

namespace dq8::gfx {

namespace {

template <size_t Rows, size_t Columns>
constexpr GsBlockLayout layoutFor(uint32_t width, uint32_t height, const uint8_t (&table)[Rows][Columns],
                                  uint8_t flip = 0u) {
    GsBlockLayout layout{width, height, Columns, Rows, {}};
    for (size_t row = 0u; row < Rows; ++row)
        for (size_t column = 0u; column < Columns; ++column)
            layout.place[row * Columns + column] = table[row][column] ^ flip;
    return layout;
}

constexpr GsBlockLayout kUnknown{};
constexpr GsBlockLayout kCt32 = layoutFor(8u, 8u, GSPSMCT32::blockTable32);
// The Z formats use the colour arrangement with the page's quarters swapped.
constexpr GsBlockLayout kZ32 = layoutFor(8u, 8u, GSPSMCT32::blockTable32, 24u);
constexpr GsBlockLayout kCt16 = layoutFor(16u, 8u, GSPSMCT16::blockTable16);
constexpr GsBlockLayout kCt16S = layoutFor(16u, 8u, GSPSMCT16::blockTable16S);
constexpr GsBlockLayout kZ16 = layoutFor(16u, 8u, GSPSMCT16::blockTableZ16);
constexpr GsBlockLayout kZ16S = layoutFor(16u, 8u, GSPSMCT16::blockTableZ16S);
constexpr GsBlockLayout kT8 = layoutFor(16u, 16u, GSPSMT8::blockTable8);
constexpr GsBlockLayout kT4 = layoutFor(32u, 16u, GSPSMT4::blockTable4);

// The halfword a CT16 pixel of a block sits in.
constexpr uint32_t halfwordAt(uint32_t x, uint32_t y) {
    return ((y >> 1u) & 3u) * 32u + GSPSMCT16::columnTable16[y & 1u][x & 15u];
}

template <uint32_t Psm>
inline void writeRow(uint8_t *block, uint32_t y, uint32_t x0, uint32_t x1, const uint8_t *in) {
    for (uint32_t x = x0; x < x1; ++x) {
        if constexpr (Psm == GS_PSM_T4) {
            const uint32_t value = (x & 1u) == 0u ? *in & 15u : *in++ >> 4u;
            const uint32_t nibble = GSPSMT4::columnTable4[y][x];
            uint8_t &byte = block[nibble >> 1u];
            byte = static_cast<uint8_t>((nibble & 1u) == 0u ? (byte & 0xf0u) | value
                                                           : (byte & 0x0fu) | (value << 4u));
        } else if constexpr (Psm == GS_PSM_T8) {
            block[GSPSMT8::columnTable8[y][x]] = *in++;
        } else if constexpr (Psm == GS_PSM_CT16) {
            std::memcpy(block + halfwordAt(x, y) * 2u, in, 2u);
            in += 2u;
        } else {
            constexpr uint32_t kBytes = Psm == GS_PSM_CT24 ? 3u : 4u;
            std::memcpy(block + GSPSMCT32::columnTable32[y][x] * 4u, in, kBytes);
            in += kBytes;
        }
    }
}

// With constant bounds the table lookups fold away.
template <uint32_t Psm, uint32_t Width, uint32_t Height>
void writeBlock(uint8_t *block, const uint8_t *in, uint32_t rowBytes) {
    for (uint32_t y = 0u; y < Height; ++y, in += rowBytes) {
        if constexpr (Psm == GS_PSM_CT32) {
            // Neighbours are neighbours in memory too, two by two.
            for (uint32_t x = 0u; x < Width; x += 2u)
                std::memcpy(block + GSPSMCT32::columnTable32[y][x] * 4u, in + x * 4u, 8u);
        } else {
            writeRow<Psm>(block, y, 0u, Width, in);
        }
    }
}

} // namespace

const GsBlockLayout &gsBlockLayout(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return kCt32;
    case GS_PSM_Z32:
    case GS_PSM_Z24:
        return kZ32;
    case GS_PSM_CT16:
        return kCt16;
    case GS_PSM_CT16S:
        return kCt16S;
    case GS_PSM_Z16:
        return kZ16;
    case GS_PSM_Z16S:
        return kZ16S;
    case GS_PSM_T8:
        return kT8;
    case GS_PSM_T4:
        return kT4;
    default:
        return kUnknown;
    }
}

bool gsFillsBlocks(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
    case GS_PSM_T8:
    case GS_PSM_T4:
        return true;
    default:
        return false;
    }
}

void gsReadBlock32(const uint8_t *block, uint32_t *out, uint32_t stride) {
    for (uint32_t y = 0u; y < 8u; ++y, out += stride)
        for (uint32_t x = 0u; x < 8u; ++x)
            std::memcpy(out + x, block + GSPSMCT32::columnTable32[y][x] * 4u, 4u);
}

void gsReadBlock16(const uint8_t *block, uint16_t *out, uint32_t stride) {
    for (uint32_t y = 0u; y < 8u; ++y, out += stride)
        for (uint32_t x = 0u; x < 16u; ++x)
            std::memcpy(out + x, block + halfwordAt(x, y) * 2u, 2u);
}

void gsReadBlock8(const uint8_t *block, uint8_t *out, uint32_t stride) {
    for (uint32_t y = 0u; y < 16u; ++y, out += stride)
        for (uint32_t x = 0u; x < 16u; ++x)
            out[x] = block[GSPSMT8::columnTable8[y][x]];
}

void gsReadBlock4(const uint8_t *block, uint8_t *out, uint32_t stride) {
    for (uint32_t y = 0u; y < 16u; ++y, out += stride) {
        for (uint32_t x = 0u; x < 32u; ++x) {
            const uint32_t nibble = GSPSMT4::columnTable4[y][x];
            out[x] = (block[nibble >> 1u] >> ((nibble & 1u) * 4u)) & 15u;
        }
    }
}

bool gsPacksBlocks(uint32_t psm) {
    return gsFillsBlocks(psm) || (psm & 0x3fu) == GS_PSM_CT24 || (psm & 0x3fu) == GS_PSM_Z24;
}

void gsWriteBlock(uint32_t psm, uint8_t *block, const uint8_t *in, uint32_t rowBytes) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
        return writeBlock<GS_PSM_CT32, 8u, 8u>(block, in, rowBytes);
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        return writeBlock<GS_PSM_CT24, 8u, 8u>(block, in, rowBytes);
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return writeBlock<GS_PSM_CT16, 16u, 8u>(block, in, rowBytes);
    case GS_PSM_T8:
        return writeBlock<GS_PSM_T8, 16u, 16u>(block, in, rowBytes);
    case GS_PSM_T4:
        return writeBlock<GS_PSM_T4, 32u, 16u>(block, in, rowBytes);
    default:
        return;
    }
}

void gsWriteBlockRow(uint32_t psm, uint8_t *block, uint32_t y, uint32_t x0, uint32_t x1, const uint8_t *in) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
        return writeRow<GS_PSM_CT32>(block, y, x0, x1, in);
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        return writeRow<GS_PSM_CT24>(block, y, x0, x1, in);
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return writeRow<GS_PSM_CT16>(block, y, x0, x1, in);
    case GS_PSM_T8:
        return writeRow<GS_PSM_T8>(block, y, x0, x1, in);
    case GS_PSM_T4:
        return writeRow<GS_PSM_T4>(block, y, x0, x1, in);
    default:
        return;
    }
}

GsPixelPlace gsPixelPlace(uint32_t psm, uint32_t x, uint32_t y) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S: {
        const uint32_t halfword = halfwordAt(x, y & 7u);
        return {uint8_t(halfword >> 1u), uint8_t((halfword & 1u) * 16u)};
    }
    case GS_PSM_T8: {
        const uint32_t byte = GSPSMT8::columnTable8[y & 15u][x & 15u];
        return {uint8_t(byte >> 2u), uint8_t((byte & 3u) * 8u)};
    }
    case GS_PSM_T4: {
        const uint32_t nibble = GSPSMT4::columnTable4[y & 15u][x & 31u];
        return {uint8_t(nibble >> 3u), uint8_t((nibble & 7u) * 4u)};
    }
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
        return {GSPSMCT32::columnTable32[y & 7u][x & 7u], 24u};
    case GS_PSM_T4HH:
        return {GSPSMCT32::columnTable32[y & 7u][x & 7u], 28u};
    default:
        return {GSPSMCT32::columnTable32[y & 7u][x & 7u], 0u};
    }
}

} // namespace dq8::gfx
