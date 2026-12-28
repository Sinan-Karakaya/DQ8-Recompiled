#include "gfx/backends/sdlgpu/sdlgpu_targets.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_stream.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dq8::gfx {

namespace {

// A GS buffer has no height register, so surfaces grow to fit what is drawn
// into them. The caps are generous next to the 1024 lines the CRTC can scan
// and keep a nonsense scissor from asking for a huge allocation.
constexpr uint32_t kMaxSurfaceHeight = 2048u;
constexpr uint32_t kMaxSurfaceColumns = GsCells::kColumns;

// How often endFrame() looks for surfaces unused since it last did.
constexpr uint32_t kIdleFrames = 120u;

constexpr uint64_t slotBit(const GsSurface &surface) {
    return uint64_t(1u) << surface.slot;
}

uint32_t load32(const uint8_t *bytes) {
    uint32_t value;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

// RGBA5551. The GS treats alpha at or above 0x80 as the set bit.
uint16_t packColor16(const uint8_t *rgba) {
    return static_cast<uint16_t>((rgba[0] >> 3u) | ((rgba[1] >> 3u) << 5u) | ((rgba[2] >> 3u) << 10u) |
                                 (rgba[3] >= 0x80u ? 0x8000u : 0u));
}

uint32_t unpackColor16(uint16_t value) {
    const uint32_t r = value & 31u, g = (value >> 5u) & 31u, b = (value >> 10u) & 31u;
    return ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) | (((b << 3u) | (b >> 2u)) << 16u) |
           ((value & 0x8000u) != 0u ? 0x80000000u : 0u);
}

// The bits of a 32-bit word that one pixel of this format occupies, before
// GsPixelPlace::shift moves them.
uint32_t pixelBits(uint32_t psm) {
    const uint32_t bits = gsBitsPerPixel(psm);
    return bits >= 32u ? ~0u : (1u << bits) - 1u;
}

constexpr uint32_t kAllChannels = 15u;

// The channels of a surface's texel that these bits of its pixel are, or none
// if they are only part of one.
uint32_t channelsOf(uint32_t bits, uint32_t psm) {
    if (bits == pixelBits(psm))
        return kAllChannels;
    uint32_t channels = 0u;
    for (uint32_t channel = 0u; channel < 4u; ++channel) {
        const uint32_t byte = (bits >> (channel * 8u)) & 0xffu;
        if (psm != GS_PSM_CT32 || (byte != 0u && byte != 0xffu))
            return 0u;
        channels |= (byte & 1u) << channel;
    }
    return channels;
}

// Texture copies cannot cross these two, but a shader can.
bool reinterprets(uint32_t from, uint32_t to) {
    return (from == GS_PSM_CT32 && to == GS_PSM_CT16) || (from == GS_PSM_CT16 && to == GS_PSM_CT32);
}

// Ownership moves between local memory and the GPU on every transfer, draw
// and present, and getting that wrong shows up as a buffer that is correct
// but blank. DQ8_GFX_TRACE_TARGETS prints the moves.
bool traceEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_TRACE_TARGETS");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

void traceSurface(const char *what, const GsSurface &surface, const GsRegion &region = {}) {
    if (!traceEnabled())
        return;
    std::fprintf(stderr,
                 "[target] %-11s %s base=%05x fbw=%u psm=%02x %ux%u scale=%u dirty=%u,%u %ux%u "
                 "region=%u,%u %ux%u\n",
                 what, surface.depth ? "Z" : "C", surface.base, surface.bufferWidth, surface.psm,
                 surface.width, surface.height, surface.scale, surface.dirty.x0, surface.dirty.y0,
                 surface.dirty.width(), surface.dirty.height(), region.x0, region.y0, region.width(),
                 region.height());
}

// Adds a rectangle to a list, joining it to a recent one where they meet.
void addRegion(std::vector<GsRegion> &regions, GsRegion region) {
    for (size_t back = 0u; back < std::min<size_t>(regions.size(), 4u); ++back) {
        const size_t index = regions.size() - 1u - back;
        if (!regions[index].mergeExactly(region))
            continue;
        // The grown one may now meet the one before it.
        region = regions[index];
        regions.erase(regions.begin() + static_cast<ptrdiff_t>(index));
        addRegion(regions, region);
        return;
    }
    regions.push_back(region);
}

} // namespace

GsTargetCache::GsTargetCache(SdlGpuDevice &device, GsGpuStream &stream, GsVram &vram)
    : m_device(device), m_stream(stream), m_vram(vram) {}

GsTargetCache::~GsTargetCache() {
    reset();
}

void GsTargetCache::setScale(uint32_t scale) {
    const uint32_t clamped = std::clamp<uint32_t>(scale, 1u, 8u);
    if (clamped == m_scale)
        return;
    // Every texture is sized in scaled pixels, so none of them survive.
    reset();
    m_scale = clamped;
}

void GsTargetCache::reset() {
    for (auto &surface : m_surfaces)
        releaseTextures(*surface);
    m_surfaces.clear();
    m_slots.fill(nullptr);
    m_depthPages.reset();
    ++m_clock;
    for (GsPage &page : m_pages) {
        // What only a surface had is gone; local memory is what is left.
        const bool lost = !page.memory;
        const uint64_t changed = lost ? m_clock : page.changed;
        const uint64_t drawn = lost ? m_clock : page.drawn;
        page = {};
        page.changed = changed;
        page.drawn = drawn;
    }
}

void GsTargetCache::releaseTextures(GsSurface &surface) {
    m_stream.retire(surface.texture);
    m_stream.retire(surface.native);
    surface.texture = surface.native = nullptr;
}

bool GsTargetCache::createTexture(GsSurface &surface, std::string &error) {
    if (!m_device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }
    // SAMPLER so a target can be sampled as a texture, which is how
    // render-to-texture is handled without a round trip through memory.
    surface.texture = m_device.createTexture(
        surface.width * surface.scale, surface.height * surface.scale,
        surface.depth ? m_device.depthFormat() : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        surface.depth ? SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET
                      : SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        error);
    return surface.texture != nullptr;
}

GsSurface *GsTargetCache::find(uint32_t base, uint32_t bufferWidth, uint32_t psm) const {
    for (const auto &surface : m_surfaces)
        if (surface->base == base && surface->bufferWidth == bufferWidth && surface->psm == psm)
            return surface.get();
    return nullptr;
}

GsSurface *GsTargetCache::acquire(uint32_t base, uint32_t bufferWidth, uint32_t psm, bool depth,
                                  uint32_t minHeight, std::string &error) {
    bufferWidth = std::max(bufferWidth, 1u);
    if (psm == GS_PSM_CT24)
        psm = GS_PSM_CT32;
    const uint32_t cellHeight = gsBlockLayout(psm).pageHeight();
    // Every page at most once, or it would have two cells to keep in step.
    const uint32_t maxRows = std::max(std::min(kMaxSurfaceHeight / cellHeight, kGsPageCount / bufferWidth), 1u);
    const uint32_t rows = std::clamp((minHeight + cellHeight - 1u) / cellHeight, 1u, maxRows);

    GsSurface *surface = find(base, bufferWidth, psm);
    if (surface && surface->rows() >= rows) {
        surface->lastUsed = ++m_uses;
        return surface;
    }
    if (surface) {
        SDL_GPUTexture *previous = surface->texture;
        const uint32_t height = surface->height;
        surface->height = rows * cellHeight;
        if (!createTexture(*surface, error)) {
            surface->texture = previous;
            surface->height = height;
            return nullptr;
        }
        if (depth) {
            surface->undefined = true;
        } else {
            m_stream.clear(surface->texture, {0.0f, 0.0f, 0.0f, 0.0f});
            m_stream.copy({previous, surface->texture, 0u, 0u, 0u, 0u, surface->width * surface->scale,
                           height * surface->scale});
        }
        m_stream.retire(previous);
        m_stream.retire(surface->native);
        surface->native = nullptr;
        traceSurface("grow", *surface);
    } else {
        auto created = std::make_unique<GsSurface>();
        created->base = base;
        created->bufferWidth = bufferWidth;
        created->psm = psm;
        created->depth = depth;
        created->width = std::min(bufferWidth, kMaxSurfaceColumns) * 64u;
        created->height = rows * cellHeight;
        created->cellHeight = cellHeight;
        created->scale = m_scale;
        if (!depth) {
            auto slot = std::find(m_slots.begin(), m_slots.end(), nullptr);
            if (slot == m_slots.end()) {
                GsSurface *oldest = nullptr;
                for (GsSurface *candidate : m_slots)
                    if (!oldest || candidate->lastUsed < oldest->lastUsed)
                        oldest = candidate;
                slot = m_slots.begin() + oldest->slot;
                if (!evict(*oldest, error))
                    return nullptr;
            }
            created->slot = static_cast<uint32_t>(slot - m_slots.begin());
        }
        if (!createTexture(*created, error))
            return nullptr;
        surface = created.get();
        if (!depth) {
            m_slots[surface->slot] = surface;
            m_stream.clear(surface->texture, {0.0f, 0.0f, 0.0f, 0.0f});
        }
        m_surfaces.push_back(std::move(created));
        ++m_stats.surfacesCreated;
        traceSurface("create", *surface);
    }
    if (depth)
        for (uint32_t row = 0u; row < surface->rows(); ++row)
            for (uint32_t column = 0u; column < surface->columns(); ++column)
                m_depthPages.set(surface->pageAt(row, column));
    surface->lastUsed = ++m_uses;
    return surface;
}

bool GsTargetCache::evict(GsSurface &surface, std::string &error) {
    const uint64_t bit = slotBit(surface);
    GsPageSet only;
    for (uint32_t index = 0u; index < kGsPageCount; ++index)
        if (!m_pages[index].memory && m_pages[index].holders == bit)
            only.set(index);
    if (only.any() && !resolve(only, error))
        return false;
    traceSurface("evict", surface);
    for (uint32_t index = 0u; index < kGsPageCount; ++index) {
        GsPage &page = m_pages[index];
        if ((page.holders & bit) == 0u)
            continue;
        if (page.readySlot == static_cast<int8_t>(surface.slot))
            page.readySlot = -1;
        page.holders &= ~bit;
        if (page.holders == 0u)
            page.pending = 0u;
    }
    m_slots[surface.slot] = nullptr;
    releaseTextures(surface);
    std::erase_if(m_surfaces, [&](const auto &candidate) { return candidate.get() == &surface; });
    return true;
}

void GsTargetCache::clearReady(uint32_t index) {
    GsPage &page = m_pages[index];
    if (page.readySlot < 0)
        return;
    GsSurface &surface = *m_slots[static_cast<size_t>(page.readySlot)];
    uint32_t row = 0u, column = 0u;
    if (surface.cellOf(index, row, column))
        surface.ready[row] &= ~(1u << column);
    page.readySlot = -1;
}

GsSurface *GsTargetCache::holderOf(const GsPage &page, uint32_t preferredPsm) const {
    GsSurface *any = nullptr;
    for (uint64_t mask = page.holders; mask != 0u; mask &= mask - 1u) {
        GsSurface *surface = m_slots[static_cast<size_t>(std::countr_zero(mask))];
        if (surface->psm == preferredPsm)
            return surface;
        if (!any)
            any = surface;
    }
    return any;
}

uint64_t GsTargetCache::changed(uint32_t index, uint32_t blocks) const {
    const GsPage &page = m_pages[index];
    if (blocks == ~0u || page.changed == page.drawn)
        return page.changed;
    uint64_t latest = page.drawn;
    for (; blocks != 0u; blocks &= blocks - 1u)
        latest = std::max(latest, m_blockChanged[index * kGsBlocksPerPage +
                                                 static_cast<uint32_t>(std::countr_zero(blocks))]);
    return latest;
}

bool GsTargetCache::holds(const GsSurface &surface, const GsCells &cells) const {
    for (uint32_t row = cells.first; row < cells.end; ++row) {
        // Ready implies held, and is what most cells of a live target are.
        for (uint32_t mask = cells.rows[row] & ~surface.ready[row]; mask != 0u; mask &= mask - 1u) {
            const GsPage &page = m_pages[surface.pageAt(row, static_cast<uint32_t>(std::countr_zero(mask)))];
            if ((page.holders & slotBit(surface)) == 0u || page.pending != 0u)
                return false;
        }
    }
    return true;
}

void GsTargetCache::addCopy(std::vector<CellCopy> &copies, const CellCopy &cell) {
    if (!copies.empty()) {
        CellCopy &last = copies.back();
        if (last.from == cell.from && last.rows == 1u && last.row == cell.row &&
            last.column + last.columns == cell.column && last.sourceRow == cell.sourceRow &&
            last.sourceColumn + last.columns == cell.sourceColumn) {
            ++last.columns;
            return;
        }
    }
    copies.push_back(cell);
}

bool GsTargetCache::recordCopies(GsSurface &surface, std::vector<CellCopy> &copies, bool reinterpret,
                                 std::string &error) {
    // Rows of the same shape one below the other make one rectangle.
    size_t count = 0u;
    for (size_t index = 0u; index < copies.size(); ++index) {
        const CellCopy cell = copies[index];
        bool joined = false;
        for (size_t back = 1u; back <= std::min<size_t>(count, 8u) && !joined; ++back) {
            CellCopy &above = copies[count - back];
            joined = above.from == cell.from && above.columns == cell.columns && above.column == cell.column &&
                     above.sourceColumn == cell.sourceColumn && above.row + above.rows == cell.row &&
                     above.sourceRow + above.rows == cell.sourceRow;
            if (joined)
                above.rows += cell.rows;
        }
        if (!joined)
            copies[count++] = cell;
    }
    copies.resize(count);
    if (copies.empty())
        return true;

    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    if (reinterpret && !(pipeline = m_device.screenPipeline(GsScreenShader::Reinterpret, error)))
        return false;
    const uint32_t scale = surface.scale;
    for (const CellCopy &cell : copies) {
        const GsRegion to = surface.cellRegion(cell.row, cell.column, cell.rows, cell.columns);
        if (!reinterpret) {
            const GsRegion from = cell.from->cellRegion(cell.sourceRow, cell.sourceColumn);
            m_stream.copy({cell.from->texture, surface.texture, from.x0 * scale, from.y0 * scale, to.x0 * scale,
                           to.y0 * scale, to.width() * scale, to.height() * scale});
            m_stats.pageCopies += cell.rows * cell.columns;
            continue;
        }
        GsGpuStream::Pass pass{};
        pass.pipeline = pipeline;
        pass.target = surface.texture;
        pass.viewport = {0, 0, int(surface.width * scale), int(surface.height * scale)};
        pass.scissor = {int(to.x0 * scale), int(to.y0 * scale), int(to.width() * scale), int(to.height() * scale)};
        pass.textures[0] = cell.from->texture;
        pass.uniforms = {surface.psm == GS_PSM_CT16 ? 1u : 0u, scale, 0u, 0u, cell.sourceColumn - cell.column,
                         cell.sourceRow - cell.row};
        pass.uniformBytes = 32u;
        m_stream.pass(pass);
        m_stats.pageReinterprets += cell.rows * cell.columns;
    }
    copies.clear();
    return true;
}

bool GsTargetCache::makeCurrent(GsSurface &surface, const GsCells &cells, std::string &error) {
    const uint64_t bit = slotBit(surface);
    surface.lastUsed = ++m_uses;
    // A copy between surfaces keeps an upscaled target's detail, so it comes
    // before local memory even where that is current.
    const auto copies = [&](const GsPage &page, const GsSurface &from) {
        return from.psm == surface.psm || (!page.memory && reinterprets(from.psm, surface.psm));
    };

    // Pages nothing but local memory can give, or that the GPU cannot merge
    // with what the CPU wrote. One wait does for all of them.
    GsPageSet unread;
    m_patched.clear();
    cells.forEach([&](uint32_t row, uint32_t column) {
        const uint32_t index = surface.pageAt(row, column);
        GsPage &page = m_pages[index];
        if ((surface.ready[row] & (1u << column)) != 0u)
            return;
        settle(page);
        GsSurface *holder = (page.holders & bit) != 0u ? &surface : holderOf(page, surface.psm);
        if (!holder)
            return;
        if (!copies(page, *holder)) {
            if (!page.memory)
                unread.set(index);
            return;
        }
        if (page.pending == 0u)
            return;
        if (cutsChannels(*holder, index)) {
            unread.set(index);
            ++m_stats.fragmentResolves;
        }
        auto patched = std::find_if(m_patched.begin(), m_patched.end(),
                                    [&](const auto &entry) { return entry.first == holder; });
        if (patched == m_patched.end())
            patched = m_patched.insert(m_patched.end(), {holder, GsCells{}});
        uint32_t holderRow = 0u, holderColumn = 0u;
        holder->cellOf(index, holderRow, holderColumn);
        patched->second.add(holderRow, 1u << holderColumn);
    });
    if (unread.any() && !resolve(unread, error))
        return false;
    for (const auto &[holder, stale] : m_patched)
        if (!flushPending(*holder, stale, error))
            return false;

    GsCells uploads;
    m_copies.clear();
    m_reinterprets.clear();
    cells.forEach([&](uint32_t row, uint32_t column) {
        const uint32_t index = surface.pageAt(row, column);
        GsPage &page = m_pages[index];
        if ((surface.ready[row] & (1u << column)) != 0u || (page.holders & bit) != 0u)
            return;
        GsSurface *from = holderOf(page, surface.psm);
        if (from && copies(page, *from)) {
            uint32_t sourceRow = 0u, sourceColumn = 0u;
            from->cellOf(index, sourceRow, sourceColumn);
            from->lastUsed = m_uses;
            addCopy(from->psm == surface.psm ? m_copies : m_reinterprets,
                    {from, sourceRow, sourceColumn, row, column, 1u, 1u});
        } else {
            uploads.add(row, 1u << column);
        }
        clearReady(index);
        if (page.pending != 0u) {
            // The others lack what this one just got from local memory.
            page.holders = 0u;
            page.pending = 0u;
        }
        page.holders |= bit;
        if (!page.memory)
            surface.dirty.merge(surface.cellRegion(row, column));
    });
    if (!recordCopies(surface, m_copies, false, error) || !recordCopies(surface, m_reinterprets, true, error))
        return false;
    bool done = true;
    uploads.forEachRun([&](uint32_t row, uint32_t column, uint32_t rows, uint32_t columns) {
        done = done && uploadRegion(surface, surface.cellRegion(row, column, rows, columns), error);
    });
    return done;
}

bool GsTargetCache::prepareDraw(GsSurface &surface, const GsCells &touched, const GsRegion &written,
                                const GsRegion &replaced, std::string &error) {
    surface.lastUsed = ++m_uses;
    surface.dirty.merge(written.intersection(surface.wholeRegion()));
    GsCells unready, stale;
    for (uint32_t row = touched.first; row < touched.end; ++row) {
        const uint32_t mask = touched.rows[row] & ~surface.ready[row];
        if (mask == 0u)
            continue;
        unready.add(row, mask);
        uint32_t needed = mask;
        if (!replaced.empty())
            for (uint32_t left = mask; left != 0u; left &= left - 1u) {
                const auto column = static_cast<uint32_t>(std::countr_zero(left));
                if (replaced.contains(surface.cellRegion(row, column)))
                    needed &= ~(1u << column);
            }
        if (needed != 0u)
            stale.add(row, needed);
    }
    if (unready.empty())
        return true;
    if (!stale.empty() && !makeCurrent(surface, stale, error))
        return false;
    ++m_clock;
    unready.forEach([&](uint32_t row, uint32_t column) {
        const uint32_t index = surface.pageAt(row, column);
        clearReady(index);
        GsPage &page = m_pages[index];
        // Where local memory was current it still is outside the draw; where
        // it was not, the cell joined `dirty` when it was copied in. That
        // leaves cells this draw replaces, which `written` covers.
        page.holders = slotBit(surface);
        page.memory = false;
        page.whole = page.partial = page.pending = 0u;
        page.changed = page.drawn = m_clock;
        page.readySlot = static_cast<int8_t>(surface.slot);
        surface.ready[row] |= 1u << column;
    });
    return true;
}

GsSurface *GsTargetCache::gather(const GsPageSet &pages, uint32_t base, uint32_t bufferWidth,
                                 std::string &error) {
    uint64_t holders = ~uint64_t(0u);
    uint32_t last = 0u;
    const uint32_t basePage = base >> 5u;
    bufferWidth = std::max(bufferWidth, 1u);
    for (uint32_t index = 0u; index < kGsPageCount; ++index) {
        if (!pages.test(index))
            continue;
        holders &= m_pages[index].holders;
        last = std::max(last, (index + kGsPageCount - basePage) % kGsPageCount);
    }
    GsSurface *surface = nullptr;
    for (uint64_t mask = holders; mask != 0u && !surface; mask &= mask - 1u) {
        GsSurface *candidate = m_slots[static_cast<size_t>(std::countr_zero(mask))];
        if (candidate && candidate->psm == GS_PSM_CT32)
            surface = candidate;
    }
    if (!surface)
        surface = acquire(basePage << 5u, bufferWidth, GS_PSM_CT32, false, (last / bufferWidth + 1u) * 32u, error);
    if (!surface)
        return nullptr;
    GsCells cells;
    for (uint32_t index = 0u; index < kGsPageCount; ++index) {
        uint32_t row = 0u, column = 0u;
        if (!pages.test(index))
            continue;
        if (!surface->cellOf(index, row, column)) {
            error = "no view covers these pages";
            return nullptr;
        }
        cells.add(row, 1u << column);
    }
    return makeCurrent(*surface, cells, error) ? surface : nullptr;
}

bool GsTargetCache::createNative(GsSurface &surface, std::string &error) {
    if (!surface.native)
        surface.native = m_device.createTexture(surface.width, surface.height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                                SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
                                                error);
    return surface.native != nullptr;
}

bool GsTargetCache::uploadRegion(GsSurface &surface, const GsRegion &region, std::string &error) {
    if (surface.scale == 1u)
        return uploadPixels(surface, region, surface.texture, error);
    return createNative(surface, error) && uploadPixels(surface, region, surface.native, error) &&
           spreadPixels(surface, region, kAllChannels, error);
}

// Gives each pixel of `native` its block of the surface, or only some of its
// channels.
bool GsTargetCache::spreadPixels(GsSurface &surface, const GsRegion &region, uint32_t channels, std::string &error) {
    const uint32_t scale = surface.scale;
    GsGpuStream::Pass pass{};
    pass.pipeline =
        m_device.screenPipeline(GsScreenShader::Reinterpret, error, static_cast<uint8_t>(channels));
    if (!pass.pipeline)
        return false;
    pass.target = surface.texture;
    pass.viewport = {0, 0, int(surface.width * scale), int(surface.height * scale)};
    pass.scissor = {int(region.x0 * scale), int(region.y0 * scale), int(region.width() * scale),
                    int(region.height() * scale)};
    pass.textures[0] = surface.native;
    pass.uniforms = {3u, scale};  // MODE_SPREAD
    pass.uniformBytes = 32u;
    m_stream.pass(pass);
    return true;
}

// Local memory's pixels, to the same place in a texture with one for each.
bool GsTargetCache::uploadPixels(const GsSurface &surface, const GsRegion &region, SDL_GPUTexture *texture,
                                 std::string &error) {
    const GsGpuStream::Staging staging =
        m_stream.upload(texture, region.x0, region.y0, region.width(), region.height(), false, error);
    if (!staging.data)
        return false;

    const GsBlockLayout &layout = gsBlockLayout(surface.psm);
    const bool wide = surface.psm == GS_PSM_CT32;
    const uint32_t firstBlock = region.x0 / layout.width, lastBlock = (region.x1 - 1u) / layout.width;
    const uint32_t stride = (lastBlock - firstBlock + 1u) * layout.width;
    // A row of blocks goes through here first: staging memory wants whole
    // rows in order.
    m_rowScratch.resize(size_t(stride) * layout.height);
    for (uint32_t blockY = region.y0 / layout.height; blockY * layout.height < region.y1; ++blockY) {
        const uint32_t cellRow = blockY / layout.rows;
        for (uint32_t blockX = firstBlock; blockX <= lastBlock; ++blockX) {
            const uint32_t page = surface.pageAt(cellRow, blockX / layout.columns);
            const uint32_t place = layout.place[(blockY % layout.rows) * layout.columns + blockX % layout.columns];
            const uint8_t *block = m_vram.data() + page * kGsPageBytes + place * kGsBlockBytes;
            uint32_t *out = m_rowScratch.data() + (blockX - firstBlock) * layout.width;
            if (wide) {
                gsReadBlock32(block, out, stride);
                continue;
            }
            uint16_t packed[128];
            gsReadBlock16(block, packed, 16u);
            for (uint32_t y = 0u; y < 8u; ++y)
                for (uint32_t x = 0u; x < 16u; ++x)
                    out[y * stride + x] = unpackColor16(packed[y * 16u + x]);
        }
        const uint32_t top = std::max(region.y0, blockY * layout.height);
        const uint32_t bottom = std::min(region.y1, (blockY + 1u) * layout.height);
        for (uint32_t y = top; y < bottom; ++y)
            std::memcpy(staging.data + size_t(y - region.y0) * staging.rowBytes,
                        m_rowScratch.data() + size_t(y % layout.height) * stride +
                            (region.x0 - firstBlock * layout.width),
                        size_t(region.width()) * 4u);
    }

    ++m_stats.colorRefreshes;
    m_stats.refreshedPixels += uint64_t(region.width()) * region.height();
    traceSurface("refresh", surface, region);
    return true;
}

uint32_t *GsTargetCache::maskWords(uint32_t page, uint32_t block) {
    if (m_maskWords.empty())
        m_maskWords.resize(kGsVramBytes / 4u);
    return m_maskWords.data() + (page * kGsBlocksPerPage + block) * (kGsBlockBytes / 4u);
}

void GsTargetCache::maskPixels(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region) {
    const GsBlockLayout &layout = gsBlockLayout(psm);
    const uint32_t pagesPerRow = layout.pagesPerRow(bufferWidth);
    const uint32_t bits = pixelBits(psm);
    for (uint32_t blockY = region.y0 / layout.height; blockY * layout.height < region.y1; ++blockY) {
        for (uint32_t blockX = region.x0 / layout.width; blockX * layout.width < region.x1; ++blockX) {
            const uint32_t cell = (blockY / layout.rows) * pagesPerRow + blockX / layout.columns;
            const uint32_t place = layout.place[(blockY % layout.rows) * layout.columns + blockX % layout.columns];
            const uint32_t block = (base + cell * kGsBlocksPerPage + place) % kGsBlockCount;
            const uint32_t bit = 1u << (block & 31u);
            GsPage &page = m_pages[block >> 5u];
            if (page.memory || (page.whole & bit) != 0u)
                continue;
            uint32_t *words = maskWords(block >> 5u, block & 31u);
            if ((page.partial & bit) == 0u)
                std::fill_n(words, kGsBlockBytes / 4u, 0u);
            page.partial |= bit;
            const GsRegion all{blockX * layout.width, blockY * layout.height, (blockX + 1u) * layout.width,
                               (blockY + 1u) * layout.height};
            const GsRegion pixels = region.intersection(all);
            if (pixels.contains(all) && !gsFillsBlocks(psm)) {
                // Some bits of every word, and the same ones in each.
                const uint32_t written = bits << gsPixelPlace(psm, 0u, 0u).shift;
                for (uint32_t index = 0u; index < kGsBlockBytes / 4u; ++index)
                    words[index] |= written;
            } else {
                for (uint32_t y = pixels.y0; y < pixels.y1; ++y)
                    for (uint32_t x = pixels.x0; x < pixels.x1; ++x) {
                        const GsPixelPlace place = gsPixelPlace(psm, x % layout.width, y % layout.height);
                        words[place.word] |= bits << place.shift;
                    }
            }
            if (std::all_of(words, words + kGsBlockBytes / 4u, [](uint32_t word) { return word == ~0u; })) {
                page.whole |= bit;
                page.partial &= ~bit;
                settle(page);
            }
        }
    }
}

void GsTargetCache::settle(GsPage &page) {
    if (!page.memory && page.whole == ~0u) {
        page.memory = true;
        page.whole = page.partial = 0u;
    }
    if (page.memory && page.pending == ~0u) {
        page.holders = 0u;
        page.pending = 0u;
    }
}

void GsTargetCache::hostWrite(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region) {
    // Local memory ignores writes in a format the GS does not have.
    if (region.empty() || !gsBlockLayout(psm).valid())
        return;
    ++m_clock;
    const bool fills = gsFillsBlocks(psm);
    bool cut = false;
    GsPageSet discards;
    gsForEachPage(base, bufferWidth, psm, region.x0, region.y0, region.width(), region.height(),
                  [&](uint32_t index, uint32_t touched, uint32_t covered) {
        GsPage &page = m_pages[index];
        page.changed = m_clock;
        for (uint32_t blocks = touched; blocks != 0u; blocks &= blocks - 1u)
            m_blockChanged[index * kGsBlocksPerPage + static_cast<uint32_t>(std::countr_zero(blocks))] = m_clock;
        if (m_depthPages.test(index))
            discards.set(index);
        if (page.holders == 0u)
            return;
        clearReady(index);
        page.pending |= touched;
        if (!page.memory) {
            if (fills) {
                page.whole |= covered;
                page.partial &= ~covered;
            }
            cut = cut || (touched & ~page.whole) != 0u;
        }
        settle(page);
    });
    if (cut)
        maskPixels(base, bufferWidth, psm, region);
    if (discards.none())
        return;
    // Depth is never read back, so the next draw into it starts clean.
    for (auto &surface : m_surfaces) {
        if (!surface->depth || surface->undefined)
            continue;
        for (uint32_t index = 0u; index < kGsPageCount && !surface->undefined; ++index) {
            uint32_t row = 0u, column = 0u;
            surface->undefined = discards.test(index) && surface->cellOf(index, row, column);
        }
        if (surface->undefined) {
            ++m_stats.depthDiscards;
            traceSurface("discard", *surface);
        }
    }
}

void GsTargetCache::addStalePages(uint32_t base, uint32_t bufferWidth, uint32_t psm, const GsRegion &region,
                                  GsPageSet &pages) const {
    gsForEachPage(base, bufferWidth, psm, region.x0, region.y0, region.width(), region.height(),
                  [&](uint32_t index, uint32_t touched, uint32_t) {
        if (!memoryHas(index, touched))
            pages.set(index);
    });
}

bool GsTargetCache::memoryHasPixel(uint32_t base, uint32_t bufferWidth, uint32_t psm, uint32_t x,
                                   uint32_t y) const {
    bool has = false;
    gsForEachPage(base, bufferWidth, psm, x, y, 1u, 1u, [&](uint32_t index, uint32_t block, uint32_t) {
        has = memoryHas(index, block);
        if (has || (m_pages[index].partial & block) == 0u)
            return;
        const GsBlockLayout &layout = gsBlockLayout(psm);
        const GsPixelPlace place = gsPixelPlace(psm, x % layout.width, y % layout.height);
        const uint32_t bits = pixelBits(psm) << place.shift;
        const size_t first = (index * kGsBlocksPerPage + static_cast<uint32_t>(std::countr_zero(block))) *
                             size_t(kGsBlockBytes / 4u);
        has = (m_maskWords[first + place.word] & bits) == bits;
    });
    return has;
}

// Whether the CPU wrote only part of a channel anywhere, as a surface has
// them. The rest of it takes a readback to get.
bool GsTargetCache::cutsChannels(const GsSurface &surface, uint32_t index) {
    const GsPage &page = m_pages[index];
    if (page.memory)
        return false;
    const auto cut = [&](uint32_t bits) { return bits != 0u && channelsOf(bits, surface.psm) == 0u; };
    uint32_t last = 0u;
    for (uint32_t blocks = page.pending & ~page.whole; blocks != 0u; blocks &= blocks - 1u) {
        const uint32_t *words = maskWords(index, static_cast<uint32_t>(std::countr_zero(blocks)));
        for (uint32_t word = 0u; word < kGsBlockBytes / 4u; ++word) {
            if (words[word] == last)
                continue;
            last = words[word];
            if (surface.psm == GS_PSM_CT32 ? cut(last) : cut(last & 0xffffu) || cut(last >> 16u))
                return true;
        }
    }
    return false;
}

// Gives a surface what the CPU wrote into these cells since, which makes it
// their only holder. The GPU keeps the channels the CPU left alone.
bool GsTargetCache::flushPending(GsSurface &surface, const GsCells &cells, std::string &error) {
    const GsBlockLayout &layout = gsBlockLayout(surface.psm);
    const uint32_t bits = pixelBits(surface.psm);
    for (std::vector<GsRegion> &regions : m_written)
        regions.clear();
    cells.forEach([&](uint32_t row, uint32_t column) {
        const uint32_t index = surface.pageAt(row, column);
        const GsRegion cell = surface.cellRegion(row, column);
        GsPage &page = m_pages[index];
        for (uint32_t blockY = 0u; blockY < layout.rows; ++blockY) {
            for (uint32_t blockX = 0u; blockX < layout.columns; ++blockX) {
                const uint32_t place = layout.place[blockY * layout.columns + blockX];
                const uint32_t bit = 1u << place;
                if ((page.pending & bit) == 0u)
                    continue;
                const uint32_t left = cell.x0 + blockX * layout.width, top = cell.y0 + blockY * layout.height;
                const GsRegion block{left, top, left + layout.width, top + layout.height};
                if (page.memory || (page.whole & bit) != 0u) {
                    addRegion(m_written[kAllChannels], block);
                    continue;
                }
                const uint32_t *words = maskWords(index, place);
                if (surface.psm == GS_PSM_CT32 && std::all_of(words + 1, words + kGsBlockBytes / 4u,
                                                              [&](uint32_t word) { return word == words[0]; })) {
                    addRegion(m_written[channelsOf(words[0], surface.psm)], block);
                    continue;
                }
                const auto written = [&](uint32_t x, uint32_t y) {
                    const GsPixelPlace at = gsPixelPlace(surface.psm, x, y);
                    return (words[at.word] >> at.shift) & bits;
                };
                for (uint32_t y = 0u; y < layout.height; ++y) {
                    for (uint32_t x = 0u, end = 0u; x < layout.width; x = end) {
                        const uint32_t first = written(x, y);
                        for (end = x + 1u; end < layout.width && written(end, y) == first;)
                            ++end;
                        if (first != 0u)
                            addRegion(m_written[channelsOf(first, surface.psm)],
                                      {left + x, top + y, left + end, top + y + 1u});
                    }
                }
            }
        }
        clearReady(index);
        page.pending = 0u;
        page.holders = slotBit(surface);
    });

    for (const GsRegion &region : m_written[kAllChannels])
        if (!uploadRegion(surface, region, error))
            return false;
    for (uint32_t channels = 1u; channels < kAllChannels; ++channels) {
        GsRegion bounds;
        for (const GsRegion &region : m_written[channels])
            bounds.merge(region);
        if (bounds.empty())
            continue;
        if (!createNative(surface, error) || !uploadPixels(surface, bounds, surface.native, error))
            return false;
        for (const GsRegion &region : m_written[channels])
            if (!spreadPixels(surface, region, channels, error))
                return false;
    }
    return true;
}

void GsTargetCache::writeBack(const GsSurface &surface, uint32_t row, uint32_t column, const GsRegion &region,
                              const uint8_t *pixels, uint32_t rowBytes) {
    const uint32_t index = surface.pageAt(row, column);
    const GsPage &page = m_pages[index];
    const GsRegion cell = surface.cellRegion(row, column);
    const GsBlockLayout &layout = gsBlockLayout(surface.psm);
    const bool wide = surface.psm == GS_PSM_CT32;
    uint8_t *memory = m_vram.data() + index * kGsPageBytes;
    for (uint32_t blockY = (region.y0 - cell.y0) / layout.height; cell.y0 + blockY * layout.height < region.y1;
         ++blockY) {
        for (uint32_t blockX = (region.x0 - cell.x0) / layout.width; cell.x0 + blockX * layout.width < region.x1;
             ++blockX) {
            const uint32_t place = layout.place[blockY * layout.columns + blockX];
            const uint32_t bit = 1u << place;
            // The CPU has replaced all of it since.
            if ((page.whole & bit) != 0u)
                continue;
            const uint32_t left = cell.x0 + blockX * layout.width, top = cell.y0 + blockY * layout.height;
            const GsRegion block{left, top, left + layout.width, top + layout.height};
            const GsRegion part = block.intersection(region);
            const uint8_t *in = pixels + size_t(part.y0 - region.y0) * rowBytes + (part.x0 - region.x0) * 4u;
            uint8_t *out = memory + place * kGsBlockBytes;
            if ((page.partial & bit) == 0u && part.contains(block)) {
                if (wide) {
                    gsWriteBlock(GS_PSM_CT32, out, in, rowBytes);
                    continue;
                }
                uint16_t packed[128];
                for (uint32_t y = 0u; y < 8u; ++y)
                    for (uint32_t x = 0u; x < 16u; ++x)
                        packed[y * 16u + x] = packColor16(in + size_t(y) * rowBytes + x * 4u);
                gsWriteBlock(GS_PSM_CT16, out, reinterpret_cast<const uint8_t *>(packed), sizeof(packed) / 8u);
                continue;
            }
            const uint32_t *written = (page.partial & bit) != 0u ? maskWords(index, place) : nullptr;
            for (uint32_t y = part.y0; y < part.y1; ++y) {
                const uint8_t *pixel = pixels + size_t(y - region.y0) * rowBytes + (part.x0 - region.x0) * 4u;
                for (uint32_t x = part.x0; x < part.x1; ++x, pixel += 4u) {
                    const GsPixelPlace at = gsPixelPlace(surface.psm, x - left, y - top);
                    uint32_t mask = wide ? ~0u : 0xffffu << at.shift;
                    if (written)
                        mask &= ~written[at.word];
                    const uint32_t value = wide ? load32(pixel) : uint32_t(packColor16(pixel)) << at.shift;
                    const uint32_t word = (load32(out + at.word * 4u) & ~mask) | (value & mask);
                    std::memcpy(out + at.word * 4u, &word, sizeof(word));
                }
            }
        }
    }
}

bool GsTargetCache::resolve(const GsPageSet &pages, std::string &error) {
    struct Read {
        GsSurface *surface;
        GsCells cells;
    };
    struct Rows {
        GsSurface *surface;
        GsRegion region;
        GsGpuStream::Download download;
    };
    std::vector<Read> reads;
    GsPageSet stale;
    for (uint32_t index = 0u; index < kGsPageCount; ++index) {
        const GsPage &page = m_pages[index];
        if (!pages.test(index) || page.memory)
            continue;
        stale.set(index);
        GsSurface *surface = holderOf(page, GS_PSM_CT32);
        uint32_t row = 0u, column = 0u;
        if (!surface || !surface->cellOf(index, row, column))
            continue;
        auto read = std::find_if(reads.begin(), reads.end(), [&](const Read &r) { return r.surface == surface; });
        if (read == reads.end())
            read = reads.insert(reads.end(), Read{surface, {}});
        read->cells.add(row, 1u << column);
    }
    if (stale.none())
        return true;

    std::vector<Rows> rows;
    for (const Read &read : reads) {
        GsSurface &surface = *read.surface;
        // Outside `dirty` nothing was drawn, and local memory still has it.
        m_regions.clear();
        read.cells.forEachRun([&](uint32_t row, uint32_t column, uint32_t rowCount, uint32_t columnCount) {
            const GsRegion region = surface.cellRegion(row, column, rowCount, columnCount).intersection(surface.dirty);
            if (!region.empty())
                m_regions.push_back(region);
        });
        if (m_regions.empty())
            continue;
        ++m_stats.colorResolves;
        SDL_GPUTexture *texture = surface.texture;
        if (surface.scale > 1u) {
            SDL_GPUGraphicsPipeline *pipeline = m_device.screenPipeline(GsScreenShader::Reinterpret, error);
            if (!pipeline || !createNative(surface, error))
                return false;
            for (const GsRegion &region : m_regions) {
                GsGpuStream::Pass pass{};
                pass.pipeline = pipeline;
                pass.target = surface.native;
                pass.viewport = {0, 0, int(surface.width), int(surface.height)};
                pass.scissor = {int(region.x0), int(region.y0), int(region.width()), int(region.height())};
                pass.textures[0] = surface.texture;
                pass.uniforms = {2u, surface.scale};
                pass.uniformBytes = 32u;
                m_stream.pass(pass);
            }
            texture = surface.native;
        }
        for (const GsRegion &region : m_regions) {
            rows.push_back({&surface, region,
                            m_stream.download(texture, region.x0, region.y0, region.width(), region.height())});
            m_stats.resolvedPixels += uint64_t(region.width()) * region.height();
            traceSurface("resolve", surface, region);
        }
    }
    if (!rows.empty()) {
        if (!m_stream.finish(error))
            return false;
        for (const Rows &read : rows) {
            const GsSurface &surface = *read.surface;
            const uint8_t *pixels = m_stream.downloaded(read.download);
            GsCells cells;
            surface.addCells(read.region, cells);
            cells.forEach([&](uint32_t row, uint32_t column) {
                const GsRegion part = surface.cellRegion(row, column).intersection(read.region);
                writeBack(surface, row, column, part,
                          pixels + size_t(part.y0 - read.region.y0) * read.download.rowBytes +
                              size_t(part.x0 - read.region.x0) * 4u,
                          read.download.rowBytes);
            });
        }
    }
    for (uint32_t index = 0u; index < kGsPageCount; ++index) {
        if (!stale.test(index))
            continue;
        clearReady(index);
        m_pages[index].memory = true;
        m_pages[index].whole = m_pages[index].partial = 0u;
    }
    // With nothing left that local memory lacks, `dirty` can start over.
    for (const Read &read : reads) {
        GsSurface &surface = *read.surface;
        GsCells cells;
        surface.addCells(surface.dirty, cells);
        bool clean = true;
        cells.forEach([&](uint32_t row, uint32_t column) {
            const GsPage &page = m_pages[surface.pageAt(row, column)];
            clean = clean && (page.memory || (page.holders & slotBit(surface)) == 0u);
        });
        if (clean)
            surface.dirty.clear();
    }
    return true;
}

bool GsTargetCache::resolveAll(std::string &error) {
    GsPageSet pages;
    pages.set();
    return resolve(pages, error);
}

bool GsTargetCache::download(GsSurface &surface, std::vector<uint8_t> &out, std::string &error) {
    return m_stream.play(error) &&
           m_device.downloadTexture(surface.texture, surface.width * surface.scale, surface.height * surface.scale,
                                    out, error);
}

void GsTargetCache::endFrame() {
    if (++m_frame % kIdleFrames != 0u)
        return;
    std::vector<GsSurface *> idle;
    for (const auto &surface : m_surfaces) {
        if (surface->depth || surface->lastUsed > m_idleMark)
            continue;
        const uint64_t bit = slotBit(*surface);
        // One that alone has a page stays: dropping it would cost a readback.
        if (std::none_of(m_pages.begin(), m_pages.end(),
                         [bit](const GsPage &page) { return !page.memory && page.holders == bit; }))
            idle.push_back(surface.get());
    }
    std::string error;
    for (GsSurface *surface : idle)
        evict(*surface, error);
    m_idleMark = m_uses;
}

} // namespace dq8::gfx
