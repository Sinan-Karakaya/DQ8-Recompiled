// Render-target cache: GS colour and Z buffers held as GPU textures at the
// configured resolution scale, and who has the current contents of each page
// of local memory.
//
// Several render targets can show the same page, at different widths or in
// another format, and the CPU writes to local memory in between. Ownership is
// therefore kept per 8 KiB page rather than per target:
//
//   memory    local memory has the page
//   holders   these surfaces have it in the matching cell of their texture
//
// A draw leaves its surface the only holder. Another surface that needs the
// page copies the cell on the GPU, which costs no stall and keeps the detail
// of an upscaled target; only the CPU reading the page brings it back.
//
// The CPU can write into a page the GPU owns without reading it back first.
// Local memory is then current for exactly the bits it wrote, down to a mask
// where a write cuts through a 256-byte block, and those blocks are uploaded
// before the GPU uses the page again.
#pragma once

#include "gfx/gs/gs_blocks.h"
#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <SDL3/SDL_gpu.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace dq8::gfx {

class GsGpuStream;
class SdlGpuDevice;

// A half-open rectangle, in GS pixels.
struct GsRegion {
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t x1 = 0u;  // exclusive
    uint32_t y1 = 0u;  // exclusive

    bool empty() const { return x1 <= x0 || y1 <= y0; }
    uint32_t width() const { return empty() ? 0u : x1 - x0; }
    uint32_t height() const { return empty() ? 0u : y1 - y0; }

    void clear() { x0 = y0 = x1 = y1 = 0u; }

    void merge(const GsRegion &other) {
        if (other.empty())
            return;
        if (empty()) {
            *this = other;
            return;
        }
        x0 = std::min(x0, other.x0);
        y0 = std::min(y0, other.y0);
        x1 = std::max(x1, other.x1);
        y1 = std::max(y1, other.y1);
    }

    // merge(), but only where the result covers nothing neither one did.
    bool mergeExactly(const GsRegion &other) {
        if (contains(other))
            return true;
        const bool sideBySide = y0 == other.y0 && y1 == other.y1 && x0 <= other.x1 && other.x0 <= x1;
        const bool stacked = x0 == other.x0 && x1 == other.x1 && y0 <= other.y1 && other.y0 <= y1;
        if (!empty() && !other.contains(*this) && !sideBySide && !stacked)
            return false;
        merge(other);
        return true;
    }

    GsRegion intersection(const GsRegion &other) const {
        return {std::max(x0, other.x0), std::max(y0, other.y0), std::min(x1, other.x1), std::min(y1, other.y1)};
    }

    bool intersects(const GsRegion &other) const { return !intersection(other).empty(); }

    bool contains(const GsRegion &other) const {
        return other.empty() ||
               (!empty() && x0 <= other.x0 && y0 <= other.y0 && x1 >= other.x1 &&
                y1 >= other.y1);
    }
};

// Some of a surface's page cells: a mask of page columns for each page row.
struct GsCells {
    static constexpr uint32_t kRows = 64u;
    static constexpr uint32_t kColumns = 32u;

    std::array<uint32_t, kRows> rows{};
    // The rows that can have any.
    uint32_t first = kRows, end = 0u;

    bool empty() const { return first >= end; }
    void add(uint32_t row, uint32_t columns) {
        rows[row] |= columns;
        first = std::min(first, row);
        end = std::max(end, row + 1u);
    }
    void clear() {
        for (uint32_t row = first; row < end; ++row)
            rows[row] = 0u;
        first = kRows;
        end = 0u;
    }

    // Calls visit(row, column) for each cell.
    template <class Visit> void forEach(Visit &&visit) const {
        for (uint32_t row = first; row < end; ++row)
            for (uint32_t mask = rows[row]; mask != 0u; mask &= mask - 1u)
                visit(row, static_cast<uint32_t>(std::countr_zero(mask)));
    }
    // Calls visit(row, column, rows, columns) for rectangles that make them up.
    template <class Visit> void forEachRun(Visit &&visit) const {
        GsCells left = *this;
        for (uint32_t row = first; row < end; ++row) {
            while (left.rows[row] != 0u) {
                const auto column = static_cast<uint32_t>(std::countr_zero(left.rows[row]));
                const auto count = static_cast<uint32_t>(std::countr_one(left.rows[row] >> column));
                const auto run = static_cast<uint32_t>(((uint64_t(1u) << count) - 1u) << column);
                uint32_t last = row;
                for (; last < end && (left.rows[last] & run) == run; ++last)
                    left.rows[last] &= ~run;
                visit(row, column, last - row, count);
            }
        }
    }
};

struct GsSurface {
    // Identity, as the FRAME or ZBUF register names it. CT32 stands for CT24
    // too: the same buffer, whose upper byte CT24 draws leave alone.
    uint32_t base = 0u;         // 256-byte block address; always a whole page
    uint32_t bufferWidth = 1u;  // FBW, in units of 64 pixels: one page each
    uint32_t psm = 0u;
    bool depth = false;

    // Extent in GS pixels, whole pages; the texture is this times `scale`.
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t cellHeight = 32u;  // GS pixels a page is high; 64 wide
    uint32_t scale = 1u;

    SDL_GPUTexture *texture = nullptr;
    // One pixel per GS pixel, for reading an upscaled surface back.
    SDL_GPUTexture *native = nullptr;

    // Depth only: nothing drawn since it was created or discarded, so the
    // next pass has to start it at the far plane.
    bool undefined = true;

    uint32_t slot = 0u;  // bit in GsPage::holders; colour only
    uint64_t lastUsed = 0u;
    // Everything that may differ from local memory in the pages held.
    GsRegion dirty;
    // Cells a draw can go straight into: this surface alone has them, and
    // nothing has looked at them since the last draw.
    std::array<uint32_t, GsCells::kRows> ready{};

    uint32_t rows() const { return height / cellHeight; }
    uint32_t columns() const { return width / 64u; }
    uint32_t pageAt(uint32_t row, uint32_t column) const {
        return ((base >> 5u) + row * bufferWidth + column) % kGsPageCount;
    }
    bool cellOf(uint32_t page, uint32_t &row, uint32_t &column) const {
        const uint32_t index = (page + kGsPageCount - (base >> 5u)) % kGsPageCount;
        row = index / bufferWidth;
        column = index % bufferWidth;
        return row < rows() && column < columns();
    }
    GsRegion cellRegion(uint32_t row, uint32_t column, uint32_t rowCount = 1u, uint32_t columnCount = 1u) const {
        return {column * 64u, row * cellHeight, (column + columnCount) * 64u, (row + rowCount) * cellHeight};
    }
    GsRegion wholeRegion() const { return {0u, 0u, width, height}; }
    // The cells a region reaches; it is clipped to the surface.
    void addCells(const GsRegion &region, GsCells &cells) const {
        const GsRegion clipped = region.intersection(wholeRegion());
        if (clipped.empty())
            return;
        const uint32_t first = clipped.x0 / 64u, last = (clipped.x1 - 1u) / 64u;
        const auto mask = static_cast<uint32_t>(((uint64_t(1u) << (last - first + 1u)) - 1u) << first);
        for (uint32_t row = clipped.y0 / cellHeight; row <= (clipped.y1 - 1u) / cellHeight; ++row)
            cells.add(row, mask);
    }
};

struct GsPage {
    // Surfaces whose cell has the page, by slot; all lack `pending` alike.
    uint64_t holders = 0u;
    // Local memory has all of it. If not, it has what the CPU wrote since the
    // last draw: all of the `whole` blocks, and the masked bits of `partial`.
    bool memory = true;
    int8_t readySlot = -1;
    uint32_t whole = 0u, partial = 0u;
    // Blocks the CPU wrote that the holders do not have yet.
    uint32_t pending = 0u;
    // When the contents last changed, and last by a draw: GsTargetCache::clock().
    uint64_t changed = 0u, drawn = 0u;
};

struct GsTargetCacheStats {
    uint64_t surfacesCreated = 0u;
    uint64_t colorResolves = 0u;
    uint64_t colorRefreshes = 0u;
    uint64_t depthDiscards = 0u;
    uint64_t resolvedPixels = 0u;
    uint64_t refreshedPixels = 0u;
    uint64_t pageCopies = 0u;
    uint64_t pageReinterprets = 0u;
    // Pages read back because the CPU had written parts of channels.
    uint64_t fragmentResolves = 0u;
};

class GsTargetCache {
public:
    GsTargetCache(SdlGpuDevice &device, GsGpuStream &stream, GsVram &vram);
    ~GsTargetCache();

    GsTargetCache(const GsTargetCache &) = delete;
    GsTargetCache &operator=(const GsTargetCache &) = delete;

    // Drops every surface; resolveAll() first to keep what they hold.
    void setScale(uint32_t scale);
    uint32_t scale() const { return m_scale; }
    void reset();

    // Finds or creates the surface a FRAME or ZBUF register names, at least
    // `minHeight` high. Its contents are whatever makeCurrent() and draw()
    // put there. Null only on a device failure.
    GsSurface *acquire(uint32_t base, uint32_t bufferWidth, uint32_t psm, bool depth, uint32_t minHeight,
                       std::string &error);
    GsSurface *find(uint32_t base, uint32_t bufferWidth, uint32_t psm) const;

    // Brings these cells up to date: from another surface by GPU copy where
    // one has the page, else from local memory.
    bool makeCurrent(GsSurface &surface, const GsCells &cells, std::string &error);
    bool holds(const GsSurface &surface, const GsCells &cells) const;
    // Before a draw into `touched`, bounded by `written`. The draw replaces
    // every pixel of `replaced`, so cells within it need no old contents.
    bool prepareDraw(GsSurface &surface, const GsCells &touched, const GsRegion &written,
                     const GsRegion &replaced, std::string &error);
    // A CT32 surface with these pages current: one that already has them if
    // possible, else one shaped like the buffer the caller reads.
    GsSurface *gather(const GsPageSet &pages, uint32_t base, uint32_t bufferWidth, std::string &error);

    // Makes local memory current for these pages, or for every page.
    bool resolve(const GsPageSet &pages, std::string &error);
    bool resolveAll(std::string &error);
    // Adds the pages a rectangle needs resolve() for before the CPU reads it.
    void addStalePages(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region,
                       GsPageSet &pages) const;

    // Records that the CPU wrote these pixels to local memory.
    void hostWrite(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region);

    // Local memory has these blocks of a page.
    bool memoryHas(uint32_t page, uint32_t blocks) const {
        const GsPage &state = m_pages[page];
        return state.memory || (blocks & ~state.whole) == 0u;
    }
    // Local memory has this pixel, be it in a block the CPU wrote part of.
    bool memoryHasPixel(uint32_t base, uint32_t bufferWidth, uint32_t psm, uint32_t x, uint32_t y) const;
    const GsPage &page(uint32_t index) const { return m_pages[index]; }

    // A count of changes to local memory, by draws and by the CPU.
    uint64_t clock() const { return m_clock; }
    // When any of these blocks last changed.
    uint64_t changed(uint32_t page, uint32_t blocks) const;
    // The caller remembers what a page holds: count the next draw into it as
    // a change even if the last one was a draw too.
    void observe(uint32_t page) { clearReady(page); }

    // Reads a surface back at its full resolution, as RGBA8 rows.
    bool download(GsSurface &surface, std::vector<uint8_t> &out, std::string &error);

    // Once per presented frame: lets go of surfaces nothing uses any more.
    void endFrame();

    const GsTargetCacheStats &stats() const { return m_stats; }
    void resetStats() { m_stats = {}; }

private:
    // A rectangle of cells to bring over from another surface.
    struct CellCopy {
        GsSurface *from;
        uint32_t sourceRow, sourceColumn;
        uint32_t row, column, rows, columns;
    };

    bool createTexture(GsSurface &surface, std::string &error);
    bool createNative(GsSurface &surface, std::string &error);
    void releaseTextures(GsSurface &surface);
    bool evict(GsSurface &surface, std::string &error);
    void clearReady(uint32_t page);
    static void settle(GsPage &page);
    GsSurface *holderOf(const GsPage &page, uint32_t preferredPsm) const;
    bool cutsChannels(const GsSurface &surface, uint32_t page);
    bool flushPending(GsSurface &surface, const GsCells &cells, std::string &error);
    bool uploadRegion(GsSurface &surface, const GsRegion &region, std::string &error);
    bool uploadPixels(const GsSurface &surface, const GsRegion &region, SDL_GPUTexture *texture, std::string &error);
    bool spreadPixels(GsSurface &surface, const GsRegion &region, uint32_t channels, std::string &error);
    void addCopy(std::vector<CellCopy> &copies, const CellCopy &cell);
    bool recordCopies(GsSurface &surface, std::vector<CellCopy> &copies, bool reinterpret, std::string &error);
    void writeBack(const GsSurface &surface, uint32_t row, uint32_t column, const GsRegion &region,
                   const uint8_t *pixels, uint32_t rowBytes);
    void maskPixels(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region);
    uint32_t *maskWords(uint32_t page, uint32_t block);

    SdlGpuDevice &m_device;
    GsGpuStream &m_stream;
    GsVram &m_vram;
    uint32_t m_scale = 1u;
    std::vector<std::unique_ptr<GsSurface>> m_surfaces;
    std::array<GsSurface *, 64> m_slots{};
    std::array<GsPage, kGsPageCount> m_pages{};
    std::array<uint64_t, kGsBlockCount> m_blockChanged{};
    uint64_t m_clock = 1u;
    uint64_t m_frame = 0u;
    // Counts uses of surfaces; `m_idleMark` is where it stood when idle ones
    // were last looked for.
    uint64_t m_uses = 0u, m_idleMark = 0u;
    // Pages under a Z buffer; a host write there discards it.
    GsPageSet m_depthPages;
    // Local memory's layout, with ones where the CPU wrote part of a block.
    // Only meaningful for blocks in GsPage::partial.
    std::vector<uint32_t> m_maskWords;
    std::vector<uint32_t> m_rowScratch;
    std::vector<GsRegion> m_regions;
    std::array<std::vector<GsRegion>, 16> m_written;  // by the CPU: these channels, a bit each
    std::vector<std::pair<GsSurface *, GsCells>> m_patched;
    std::vector<CellCopy> m_copies, m_reinterprets;
    GsTargetCacheStats m_stats{};
};

} // namespace dq8::gfx
