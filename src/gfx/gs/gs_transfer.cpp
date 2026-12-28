#include "gfx/gs/gs_transfer.h"

#include "gfx/gs/gs_blocks.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dq8::gfx {

namespace {

// TRXDIR values.
constexpr uint32_t kHostToLocal = 0u;
constexpr uint32_t kLocalToHost = 1u;
constexpr uint32_t kLocalToLocal = 2u;
constexpr uint32_t kTransferIdle = 3u;

} // namespace

GsTransferEngine::GsTransferEngine(GsVram &vram)
    : m_vram(vram) {
    m_state.direction = kTransferIdle;
}

void GsTransferEngine::reset() {
    m_command = {};
    m_state = {};
    m_state.direction = kTransferIdle;
    m_partialPixelBytes = 0u;
    m_localToHost.clear();
    m_localToHostReadPos = 0u;
}

GsRect GsTransferEngine::destinationOf(const GSTransferCommand &command) {
    return {command.bitbltbuf.dbp, std::max<uint32_t>(command.bitbltbuf.dbw, 1u), command.bitbltbuf.dpsm & 0x3fu,
            command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw, command.trxreg.rrh};
}

GsRect GsTransferEngine::sourceOf(const GSTransferCommand &command) {
    return {command.bitbltbuf.sbp, std::max<uint32_t>(command.bitbltbuf.sbw, 1u), command.bitbltbuf.spsm & 0x3fu,
            command.trxpos.ssax, command.trxpos.ssay, command.trxreg.rrw, command.trxreg.rrh};
}

// Pixels are counted in the order they arrive, along the rectangle's rows.
void GsTransferEngine::reportWritten(uint32_t firstPixel, uint32_t endPixel) const {
    if (!m_afterWrite || firstPixel >= endPixel)
        return;
    const GsRect whole = destinationOf(m_command);
    const auto report = [&](uint32_t column, uint32_t row, uint32_t width, uint32_t height) {
        m_afterWrite({whole.base, whole.bufferWidth, whole.psm, whole.x + column, whole.y + row, width, height});
    };
    if (const uint32_t column = firstPixel % whole.width; column != 0u) {
        const uint32_t count = std::min(endPixel - firstPixel, whole.width - column);
        report(column, firstPixel / whole.width, count, 1u);
        firstPixel += count;
    }
    if (const uint32_t rows = (endPixel - firstPixel) / whole.width; rows != 0u) {
        report(0u, firstPixel / whole.width, whole.width, rows);
        firstPixel += rows * whole.width;
    }
    if (firstPixel < endPixel)
        report(0u, firstPixel / whole.width, endPixel - firstPixel, 1u);
}

void GsTransferEngine::begin(const GSTransferCommand &command) {
    m_command = command;
    m_partialPixelBytes = 0u;
    m_state.x = command.trxpos.dsax;
    m_state.y = command.trxpos.dsay;
    m_state.totalPixels =
        static_cast<uint32_t>(command.trxreg.rrw) * command.trxreg.rrh;
    m_state.copiedPixels = 0u;
    m_state.direction = command.direction;
    m_state.localToHostPendingBytes = 0u;

    if (command.direction == kLocalToLocal)
        performLocalToLocal();
    else if (command.direction == kLocalToHost)
        performLocalToHost();
}

void GsTransferEngine::performLocalToLocal() {
    const uint32_t rrw = m_command.trxreg.rrw;
    const uint32_t rrh = m_command.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u || !m_vram.attached()) {
        m_state.direction = kTransferIdle;
        return;
    }

    if (m_beforeRead)
        m_beforeRead(sourceOf(m_command));

    const uint32_t sbw = std::max<uint32_t>(m_command.bitbltbuf.sbw, 1u);
    const uint32_t dbw = std::max<uint32_t>(m_command.bitbltbuf.dbw, 1u);
    for (uint32_t pixel = 0u; pixel < total; ++pixel) {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        // TRXPOS.DIR selects the scan order, which matters when source and
        // destination rectangles overlap.
        if ((m_command.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_command.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value =
            m_vram.read(m_command.bitbltbuf.spsm, m_command.bitbltbuf.sbp, sbw,
                        x + m_command.trxpos.ssax, y + m_command.trxpos.ssay);
        m_vram.write(m_command.bitbltbuf.dpsm, m_command.bitbltbuf.dbp, dbw,
                     x + m_command.trxpos.dsax, y + m_command.trxpos.dsay, value);
    }

    m_state.copiedPixels = total;
    m_state.direction = kTransferIdle;
    reportWritten(0u, total);
}

void GsTransferEngine::performLocalToHost() {
    m_localToHost.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram.attached())
        return;

    if (m_beforeRead)
        m_beforeRead(sourceOf(m_command));

    const uint32_t rrw = m_command.trxreg.rrw;
    const uint32_t rrh = m_command.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_command.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_command.bitbltbuf.spsm;
    const uint32_t bpp = gsBitsPerPixel(spsm);
    const uint32_t total = rrw * rrh;
    m_localToHost.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel) {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = m_vram.read(spsm, m_command.bitbltbuf.sbp, sbw,
                                           x + m_command.trxpos.ssax,
                                           y + m_command.trxpos.ssay);
        switch (bpp) {
        case 32:
            m_localToHost.push_back(static_cast<uint8_t>(value));
            m_localToHost.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHost.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHost.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHost.push_back(static_cast<uint8_t>(value));
            m_localToHost.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHost.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHost.push_back(static_cast<uint8_t>(value));
            m_localToHost.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHost.push_back(static_cast<uint8_t>(value));
            break;
        case 4: {
            // Two indices per byte, low nibble first.
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total) {
                const uint32_t nextPixel = pixel + 1u;
                next = m_vram.read(spsm, m_command.bitbltbuf.sbp, sbw,
                                   (nextPixel % rrw) + m_command.trxpos.ssax,
                                   (nextPixel / rrw) + m_command.trxpos.ssay);
            }
            m_localToHost.push_back(
                static_cast<uint8_t>((value & 0x0fu) | ((next & 0x0fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_state.copiedPixels = total;
    m_state.localToHostPendingBytes = m_localToHost.size();
}

// Writes as much of a payload as whole pixels allow: by the block where it has
// all rows of one, which is how most textures come, else by the row. Returns
// the pixels written; upload() does what is left.
uint32_t GsTransferEngine::uploadRows(const uint8_t *data, uint32_t sizeBytes) {
    const GsRect whole = destinationOf(m_command);
    const uint32_t bits = gsBitsPerPixel(whole.psm);
    // Two T4 pixels share a byte, so their runs have to start on even ones.
    if (!gsPacksBlocks(whole.psm) ||
        (bits == 4u && ((whole.width | whole.x | m_state.copiedPixels) & 1u) != 0u))
        return 0u;
    const GsBlockLayout &layout = gsBlockLayout(whole.psm);
    const uint32_t pagesPerRow = layout.pagesPerRow(whole.bufferWidth);
    const uint32_t rowBytes = whole.width * bits / 8u;
    const uint32_t count = std::min(static_cast<uint32_t>(uint64_t(sizeBytes) * 8u / bits),
                                    m_state.totalPixels - m_state.copiedPixels);
    uint32_t column = m_state.copiedPixels % whole.width, row = m_state.copiedPixels / whole.width;
    for (uint32_t left = count; left != 0u;) {
        const uint32_t y = whole.y + row;
        const bool blocks =
            column == 0u && y % layout.height == 0u && left >= whole.width * layout.height;
        const uint32_t rows = blocks ? layout.height : 1u;
        const uint32_t end = blocks ? whole.width : std::min(whole.width, column + left);
        const uint32_t pixels = (end - column) * rows;
        for (const uint8_t *in = data; column < end;) {
            const uint32_t x = whole.x + column, inBlock = x % layout.width;
            const uint32_t run = std::min(layout.width - inBlock, end - column);
            const uint32_t cell = (y / layout.pageHeight()) * pagesPerRow + x / layout.pageWidth();
            const uint32_t place =
                layout.place[(y / layout.height % layout.rows) * layout.columns + x / layout.width % layout.columns];
            uint8_t *block = m_vram.data() +
                             size_t((whole.base + cell * kGsBlocksPerPage + place) % kGsBlockCount) * kGsBlockBytes;
            if (blocks && run == layout.width)
                gsWriteBlock(whole.psm, block, in, rowBytes);
            else
                for (uint32_t line = 0u; line < rows; ++line)
                    gsWriteBlockRow(whole.psm, block, y % layout.height + line, inBlock, inBlock + run,
                                    in + line * rowBytes);
            in += run * bits / 8u;
            column += run;
        }
        data += pixels * bits / 8u;
        left -= pixels;
        if (column == whole.width) {
            column = 0u;
            row += rows;
        }
    }
    return count;
}

void GsTransferEngine::upload(const uint8_t *data, uint32_t sizeBytes) {
    if (!data || sizeBytes == 0u || !m_vram.attached() ||
        m_state.direction != kHostToLocal)
        return;
    if (m_command.trxreg.rrw == 0u || m_command.trxreg.rrh == 0u ||
        m_state.totalPixels == 0u)
        return;

    const uint32_t dbp = m_command.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_command.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_command.bitbltbuf.dpsm;
    const uint32_t rrw = m_command.trxreg.rrw;
    const uint32_t dsax = m_command.trxpos.dsax;
    const uint32_t dsay = m_command.trxpos.dsay;
    const uint32_t firstPixel = m_state.copiedPixels;
    uint32_t offset = 0u;

    // Completes one packed pixel from the carry plus the incoming payload,
    // returning false when this payload ends mid-pixel.
    auto gatherPixel = [&](uint32_t requiredBytes) {
        while (m_partialPixelBytes < requiredBytes && offset < sizeBytes)
            m_partialPixel[m_partialPixelBytes++] = data[offset++];
        return m_partialPixelBytes == requiredBytes;
    };

    auto advance = [&](uint32_t count) {
        const uint32_t totalPixels = m_state.totalPixels;
        m_state.copiedPixels = std::min<uint32_t>(totalPixels, m_state.copiedPixels + count);
        if (m_state.copiedPixels >= totalPixels) {
            m_state.direction = kTransferIdle;
            m_state.totalPixels = 0u;
            return;
        }
        m_state.x = dsax + (m_state.copiedPixels % rrw);
        m_state.y = dsay + (m_state.copiedPixels / rrw);
    };

    // Writes the next pixel, or two that share a byte. False when the PSM is
    // unsupported or this payload ends mid-pixel; the carry keeps the bytes
    // and the destination position does not move.
    const auto writeNext = [&] {
        switch (dpsm) {
        case GS_PSM_CT32:
        case GS_PSM_Z32: {
            if (!gatherPixel(4u))
                return false;
            uint32_t value = 0u;
            std::memcpy(&value, m_partialPixel.data(), sizeof(value));
            m_partialPixelBytes = 0u;
            m_vram.write(dpsm, dbp, dbw, m_state.x, m_state.y, value);
            advance(1u);
            return true;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24: {
            if (!gatherPixel(3u))
                return false;
            const uint32_t value = static_cast<uint32_t>(m_partialPixel[0]) |
                                   (static_cast<uint32_t>(m_partialPixel[1]) << 8u) |
                                   (static_cast<uint32_t>(m_partialPixel[2]) << 16u);
            m_partialPixelBytes = 0u;
            m_vram.write(dpsm, dbp, dbw, m_state.x, m_state.y, value);
            advance(1u);
            return true;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S: {
            if (!gatherPixel(2u))
                return false;
            uint16_t value = 0u;
            std::memcpy(&value, m_partialPixel.data(), sizeof(value));
            m_partialPixelBytes = 0u;
            m_vram.write(dpsm, dbp, dbw, m_state.x, m_state.y, value);
            advance(1u);
            return true;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            m_vram.write(dpsm, dbp, dbw, m_state.x, m_state.y, data[offset++]);
            advance(1u);
            return true;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH: {
            const uint8_t packed = data[offset++];
            const uint32_t pixel = m_state.copiedPixels;
            m_vram.write(dpsm, dbp, dbw, dsax + (pixel % rrw), dsay + (pixel / rrw), packed & 0x0fu);
            if (pixel + 1u < m_state.totalPixels)
                m_vram.write(dpsm, dbp, dbw, dsax + ((pixel + 1u) % rrw), dsay + ((pixel + 1u) / rrw),
                             (packed >> 4u) & 0x0fu);
            advance(std::min<uint32_t>(2u, m_state.totalPixels - pixel));
            return true;
        }
        default:
            return false;
        }
    };

    // A pixel the last payload ended within. Either whole ones follow it or
    // nothing does.
    if (m_partialPixelBytes != 0u)
        writeNext();

    // Bulk path. writeNext() costs a byte-at-a-time gather, an out-of-line
    // switch on the PSM and two integer divisions per pixel, and DQ8 sends
    // whole pictures: each movie frame, and every frame of a frozen scene.
    if (m_state.direction == kHostToLocal) {
        const uint32_t written = uploadRows(data + offset, sizeBytes - offset);
        offset += (written * gsBitsPerPixel(dpsm) + 7u) / 8u;
        if (written != 0u)
            advance(written);
    }

    while (offset < sizeBytes && m_state.direction == kHostToLocal && writeNext()) {
    }

    reportWritten(firstPixel, m_state.copiedPixels);

    // DQ8_GS_UPLOAD_TRACE=N reports how upload() is actually being fed: the
    // per-call payload decides whether the cost is the pixel writes or the
    // per-call bookkeeping around them.
    static const uint64_t traceEvery = [] {
        const char *value = std::getenv("DQ8_GS_UPLOAD_TRACE");
        const long long parsed = value ? std::atoll(value) : 0;
        return parsed > 0 ? static_cast<uint64_t>(parsed) : 0ull;
    }();
    if (traceEvery != 0u) {
        static uint64_t calls = 0u;
        static uint64_t bytes = 0u;
        ++calls;
        bytes += sizeBytes;
        if ((calls % traceEvery) == 0u)
            std::fprintf(stderr, "[gs] upload calls=%llu avg-bytes=%llu\n",
                         static_cast<unsigned long long>(calls),
                         static_cast<unsigned long long>(bytes / calls));
    }
}

uint32_t GsTransferEngine::consumeLocalToHost(uint8_t *dst, uint32_t maxBytes) {
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHost.size())
        return 0u;
    const size_t count =
        std::min<size_t>(maxBytes, m_localToHost.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHost.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_state.localToHostPendingBytes = m_localToHost.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

} // namespace dq8::gfx
