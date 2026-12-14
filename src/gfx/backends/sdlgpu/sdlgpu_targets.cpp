#include "gfx/backends/sdlgpu/sdlgpu_targets.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dq8::gfx {

namespace {

struct ScopedStatsTimer {
    uint64_t &sink;
    bool enabled;
    std::chrono::steady_clock::time_point start;
    ScopedStatsTimer(uint64_t &target, bool active)
        : sink(target), enabled(active),
          start(active ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
    ~ScopedStatsTimer() {
        if (!enabled)
            return;
        sink += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    }
};

// A GS buffer has no height register, so surfaces grow to fit what is drawn
// into them. The cap is generous next to the 1024-line maximum the CRTC can
// scan and keeps a nonsense scissor from asking for a huge allocation.
constexpr uint32_t kMaxSurfaceHeight = 2048u;
constexpr uint32_t kMaxSurfaceWidth = 2048u;

constexpr auto kBlockPositions = [] {
    std::array<std::array<uint32_t, 2>, 32> result{};
    for (uint32_t y = 0u; y < 4u; ++y)
        for (uint32_t x = 0u; x < 8u; ++x)
            result[GSPSMCT32::blockTable32[y][x]] = {x * 8u, y * 8u};
    return result;
}();

uint64_t ct32Words(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    if (x0 == 0u && y0 == 0u && x1 == 8u && y1 == 8u)
        return ~uint64_t(0u);
    uint64_t mask = 0u;
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x)
            mask |= uint64_t(1u) << GSPSMCT32::columnTable32[y][x];
    return mask;
}

void addCpuPatch(GsSurface &surface, GsRegion region) {
    if (region.empty()) return;
    // Join rectangles only along a complete edge; bounding disjoint writes
    // would upload stale CPU pixels over their GPU-owned neighbours.
    for (;;) {
        bool merged = false;
        for (size_t i = 0u; i < surface.cpuPatches.size(); ++i) {
            GsRegion &existing = surface.cpuPatches[i];
            if (existing.contains(region))
                return;
            if (region.contains(existing)) {
                region.merge(existing);
                surface.cpuPatches.erase(surface.cpuPatches.begin() + static_cast<ptrdiff_t>(i));
                merged = true;
                break;
            }
            if ((existing.x0 == region.x0 && existing.x1 == region.x1 &&
                 existing.y0 <= region.y1 && region.y0 <= existing.y1) ||
                (existing.y0 == region.y0 && existing.y1 == region.y1 &&
                 existing.x0 <= region.x1 && region.x0 <= existing.x1)) {
                region.merge(existing);
                surface.cpuPatches.erase(surface.cpuPatches.begin() + static_cast<ptrdiff_t>(i));
                merged = true;
                break;
            }
        }
        if (!merged)
            break;
    }
    surface.cpuPatches.push_back(region);
}

uint32_t packColorToPsm(uint32_t psm, const uint8_t *rgba) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT24:
        return static_cast<uint32_t>(rgba[0]) |
               (static_cast<uint32_t>(rgba[1]) << 8u) |
               (static_cast<uint32_t>(rgba[2]) << 16u);
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        // RGBA5551. The GS treats alpha at or above 0x80 as the set bit.
        return static_cast<uint32_t>(((rgba[0] >> 3u) & 0x1fu) |
                                     (((rgba[1] >> 3u) & 0x1fu) << 5u) |
                                     (((rgba[2] >> 3u) & 0x1fu) << 10u) |
                                     ((rgba[3] >= 0x80u) ? 0x8000u : 0u));
    case GS_PSM_CT32:
    default:
        return static_cast<uint32_t>(rgba[0]) |
               (static_cast<uint32_t>(rgba[1]) << 8u) |
               (static_cast<uint32_t>(rgba[2]) << 16u) |
               (static_cast<uint32_t>(rgba[3]) << 24u);
    }
}

void unpackPsmToColor(uint32_t psm, uint32_t value, uint8_t *rgba) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT16:
    case GS_PSM_CT16S: {
        const uint32_t r = value & 0x1fu;
        const uint32_t g = (value >> 5u) & 0x1fu;
        const uint32_t b = (value >> 10u) & 0x1fu;
        rgba[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
        rgba[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
        rgba[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
        rgba[3] = ((value & 0x8000u) != 0u) ? 0x80u : 0u;
        break;
    }
    case GS_PSM_CT24:
        rgba[0] = static_cast<uint8_t>(value);
        rgba[1] = static_cast<uint8_t>(value >> 8u);
        rgba[2] = static_cast<uint8_t>(value >> 16u);
        rgba[3] = 0u;
        break;
    case GS_PSM_CT32:
    default:
        rgba[0] = static_cast<uint8_t>(value);
        rgba[1] = static_cast<uint8_t>(value >> 8u);
        rgba[2] = static_cast<uint8_t>(value >> 16u);
        rgba[3] = static_cast<uint8_t>(value >> 24u);
        break;
    }
}

enum class ReadbackMode : uint8_t { Accurate = 0u, NoReadbacks = 1u, Disabled = 2u };

ReadbackMode configuredReadbackMode() {
    static const ReadbackMode mode = [] {
        const char *value = std::getenv("DQ8_GFX_READBACK_MODE");
        if (!value || *value == '\0' || std::strcmp(value, "0") == 0 ||
            std::strcmp(value, "accurate") == 0)
            return ReadbackMode::Accurate;
        if (std::strcmp(value, "disabled") == 0 || std::strcmp(value, "off") == 0 ||
            std::strcmp(value, "2") == 0)
            return ReadbackMode::Disabled;
        return ReadbackMode::NoReadbacks;
    }();
    return mode;
}

bool nativeEffectsEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_NATIVE_EFFECTS");
        return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// Ownership moves between local memory and the GPU on every transfer, draw and
// present, and getting that order wrong shows up as a buffer that is correct
// but blank. DQ8_GFX_TRACE_TARGETS prints the moves.
bool traceEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_TRACE_TARGETS");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

void traceSurface(const char *what, const GsSurface &surface, uint64_t extra = 0u) {
    if (!traceEnabled())
        return;
    std::fprintf(stderr,
                 "[target] %-10s %s base=%05x fbw=%u psm=%02x %ux%u scale=%u "
                 "gpuDirty=%ux%u upload=%ux%u undefined=%d extra=%llu\n",
                 what, surface.depth ? "Z" : "C", surface.base, surface.bufferWidth,
                 surface.psm, surface.width, surface.height, surface.scale,
                 surface.gpuDirty.width(), surface.gpuDirty.height(),
                 surface.needsUpload.width(), surface.needsUpload.height(),
                 surface.undefined ? 1 : 0, static_cast<unsigned long long>(extra));
}

} // namespace

GsTargetCache::GsTargetCache(SdlGpuDevice &device, GsVram &vram)
    : m_device(device), m_vram(vram) {}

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
    m_lastCleanColorView = nullptr;
    for (auto &surface : m_surfaces)
        destroySurface(*surface);
    m_surfaces.clear();
    m_pageGeneration.fill(0u);
    m_cpuWords.fill({});
    if (m_upload && m_device.valid())
        SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_upload);
    m_upload = nullptr;
    m_uploadCapacity = 0u;
    m_uploadCursor = 0u;
    if (m_download && m_device.valid())
        SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_download);
    m_download = nullptr;
    m_downloadCapacity = 0u;
    if (m_resolveStaging && m_device.valid())
        SDL_ReleaseGPUTexture(m_device.handle(), m_resolveStaging);
    m_resolveStaging = nullptr;
    m_resolveStagingWidth = 0u;
    m_resolveStagingHeight = 0u;
    if (m_refreshStaging && m_device.valid())
        SDL_ReleaseGPUTexture(m_device.handle(), m_refreshStaging);
    m_refreshStaging = nullptr;
    m_refreshStagingWidth = 0u;
    m_refreshStagingHeight = 0u;
}

void GsTargetCache::destroySurface(GsSurface &surface) {
    if (surface.texture && m_device.valid())
        SDL_ReleaseGPUTexture(m_device.handle(), surface.texture);
    surface.texture = nullptr;
}

void GsTargetCache::recomputePages(GsSurface &surface) {
    surface.pages.reset();
    gsMarkPages(surface.pages, surface.base, surface.bufferWidth, surface.psm,
                surface.width, surface.height);
}

bool GsTargetCache::createTexture(GsSurface &surface, std::string &error) {
    if (!m_device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (surface.texture)
        SDL_ReleaseGPUTexture(m_device.handle(), surface.texture);
    surface.texture = nullptr;

    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.width = surface.width * surface.scale;
    info.height = surface.height * surface.scale;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    if (surface.depth) {
        info.format = m_device.depthFormat();
        info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    } else {
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        // SAMPLER so a target can later be sampled as a texture, which is how
        // render-to-texture is handled without a round trip through memory.
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    }

    surface.texture = SDL_CreateGPUTexture(m_device.handle(), &info);
    if (!surface.texture) {
        error = std::string("SDL_CreateGPUTexture(render target): ") + SDL_GetError();
        return false;
    }
    surface.undefined = true;
    surface.readbacksSinceDraw = 0u;
    return true;
}

GsSurface *GsTargetCache::acquire(uint32_t base,
                                  uint32_t bufferWidth,
                                  uint32_t psm,
                                  bool depth,
                                  uint32_t minWidth,
                                  uint32_t minHeight,
                                  std::string &error) {
    bufferWidth = std::max<uint32_t>(bufferWidth, 1u);
    const uint32_t wantWidth =
        std::clamp(std::max(minWidth, bufferWidth * 64u), 1u, kMaxSurfaceWidth);
    const uint32_t wantHeight = std::clamp(minHeight, 1u, kMaxSurfaceHeight);

    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.base != base || surface.psm != psm || surface.depth != depth ||
            surface.bufferWidth != bufferWidth)
            continue;

        if (wantWidth <= surface.width && wantHeight <= surface.height)
            return &surface;

        // Growing loses the old contents unless they are preserved. Resolving
        // first and letting the reload path bring them back keeps that simple
        // and correct; growth happens a handful of times per scene.
        if (!surface.depth && !surface.gpuDirty.empty() &&
            !resolveSurface(surface, error))
            return nullptr;
        surface.width = std::max(surface.width, wantWidth);
        surface.height = std::max(surface.height, wantHeight);
        if (!createTexture(surface, error))
            return nullptr;
        recomputePages(surface);
        surface.gpuDirty.clear();
        surface.ownedPages.reset();
        surface.needsUpload = surface.depth ? GsRegion{} : surface.wholeRegion();
        m_lastCleanColorView = nullptr;
        return &surface;
    }

    auto created = std::make_unique<GsSurface>();
    created->base = base;
    created->bufferWidth = bufferWidth;
    created->psm = psm;
    created->depth = depth;
    created->width = wantWidth;
    created->height = wantHeight;
    const bool isDisplayTarget = (base == m_displayBase1 || base == m_displayBase2);
    created->scale = (nativeEffectsEnabled() && !depth && !isDisplayTarget &&
                      base >= 0x02c40u && bufferWidth <= 4u)
                         ? 1u
                         : m_scale;
    if (!createTexture(*created, error))
        return nullptr;
    recomputePages(*created);
    // A colour surface starts by adopting whatever local memory already holds,
    // which is how a buffer the game filled with transfers becomes drawable.
    created->needsUpload = depth ? GsRegion{} : created->wholeRegion();
    ++m_stats.surfacesCreated;
    traceSurface("create", *created);
    m_surfaces.push_back(std::move(created));
    m_lastCleanColorView = nullptr;
    return m_surfaces.back().get();
}

GsSurface *GsTargetCache::findColorSurface(uint32_t base, uint32_t psm) const {
    for (const auto &candidate : m_surfaces) {
        if (!candidate->depth && candidate->base == base && candidate->psm == psm)
            return candidate.get();
    }
    return nullptr;
}

namespace {
bool sampleCompatible(const GsSurface &surface, uint32_t base, uint32_t psm, uint32_t bufferWidth) {
    const bool compatible = surface.psm == psm || (surface.psm == GS_PSM_CT32 && psm == GS_PSM_CT24);
    return !surface.depth && surface.base == base && compatible &&
           surface.bufferWidth == std::max<uint32_t>(bufferWidth, 1u) && !surface.undefined;
}
}

GsSurface *GsTargetCache::sampleCandidate(uint32_t base, uint32_t psm, uint32_t bufferWidth) const {
    for (const auto &candidate : m_surfaces)
        if (sampleCompatible(*candidate, base, psm, bufferWidth))
            return candidate.get();
    return nullptr;
}

GsSurface *GsTargetCache::findSampleSource(uint32_t base, uint32_t psm,
                                           uint32_t bufferWidth) {
    for (const auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (!sampleCompatible(surface, base, psm, bufferWidth))
            continue;

        // Native CT32 can upload exact CPU patches alongside owned GPU pages.
        // Other mixed views still require a resolve before sampling.
        if (!surface.cpuPatches.empty()) {
            std::string error;
            if (!applyCpuPatches(surface, error)) continue;
        }
        if (!surface.needsUpload.empty()) {
            if (!surface.gpuDirty.empty() &&
                !(surface.psm == GS_PSM_CT32 &&
                  (surface.base & 31u) == 0u && surface.width == surface.bufferWidth * 64u &&
                  surface.height % 32u == 0u))
                continue;
            std::string refreshError;
            if (!prepareColorView(surface, refreshError) || !refresh(surface, refreshError))
                continue;
        }
        return &surface;
    }
    return nullptr;
}

// Which part of a surface a set of local-memory pages covers. Pages tile the
// surface in the PSM's page geometry, so this is arithmetic rather than a
// search; the result is a bounding box, which over-covers a scattered set but
// never under-covers one.
GsRegion GsTargetCache::regionForPages(const GsSurface &surface,
                                       const GsPageSet &pages) const {
    GsRegion region{};
    const GsPageExtent extent = gsPageExtent(surface.psm);
    if (!extent.valid())
        return surface.wholeRegion();

    const uint32_t pixelsPerRow = std::max<uint32_t>(surface.bufferWidth, 1u) * 64u;
    const uint32_t pagesPerRow = std::max<uint32_t>(pixelsPerRow / extent.width, 1u);
    const uint32_t basePage = surface.base >> 5u;
    const uint32_t pageRows = (surface.height + extent.height - 1u) / extent.height;

    for (uint32_t row = 0u; row < pageRows; ++row) {
        for (uint32_t column = 0u; column < pagesPerRow; ++column) {
            const uint32_t page = (basePage + row * pagesPerRow + column) % kGsPageCount;
            if (!pages.test(page))
                continue;
            GsRegion cell{column * extent.width, row * extent.height,
                          (column + 1u) * extent.width, (row + 1u) * extent.height};
            cell.x1 = std::min(cell.x1, surface.width);
            cell.y1 = std::min(cell.y1, surface.height);
            region.merge(cell);
        }
    }
    return region;
}

void GsTargetCache::markDrawn(GsSurface &surface, const GsRegion &region) {
    GsRegion clipped = region;
    clipped.x1 = std::min(clipped.x1, surface.width);
    clipped.y1 = std::min(clipped.y1, surface.height);
    GsPageSet writtenPages;
    gsMarkPages(writtenPages, surface.base, surface.bufferWidth, surface.psm,
                clipped.width(), clipped.height(), clipped.x0, clipped.y0);
    markDrawn(surface, clipped, writtenPages);
}

void GsTargetCache::markDrawn(GsSurface &surface, const GsRegion &region,
                              const GsPageSet &writtenPages) {
    if (m_lastCleanColorView != &surface)
        m_lastCleanColorView = nullptr;
    GsRegion clipped = region;
    clipped.x1 = std::min(clipped.x1, surface.width);
    clipped.y1 = std::min(clipped.y1, surface.height);
    surface.gpuDirty.merge(clipped);
    surface.undefined = false;
    surface.readbacksSinceDraw = 0u;
    surface.ownedPages |= writtenPages;
    // A word at a time: this runs for every batch drawn.
    const GsPageSet lowWord(~0ull);
    for (uint32_t first = 0u; first < kGsPageCount; first += 64u) {
        for (uint64_t word = ((writtenPages >> first) & lowWord).to_ullong(); word != 0u; word &= word - 1u)
            ++m_pageGeneration[first + static_cast<uint32_t>(std::countr_zero(word))];
    }
    for (auto &candidate : m_surfaces) {
        GsSurface &other = *candidate;
        if (&other != &surface && !other.depth && (other.pages & writtenPages).any())
            other.needsUpload.merge(regionForPages(other, writtenPages));
    }
    // The texture is now ahead of local memory here, so a pending upload of the
    // same region would undo the draw.
    if (surface.needsUpload.empty())
        return;
    if (clipped.contains(surface.needsUpload))
        surface.needsUpload.clear();
}

void GsTargetCache::invalidate(const GsPageSet &pages, bool preserveOwned) {
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if ((surface.pages & pages).none())
            continue;
        if (!preserveOwned && !surface.depth && surface.gpuDirty.empty() &&
            surface.ownedPages.none() && surface.needsUpload.contains(surface.wholeRegion()))
            continue;
        m_lastCleanColorView = nullptr;
        if (preserveOwned && !surface.depth && !surface.gpuDirty.empty()) {
            surface.needsUpload.merge(regionForPages(surface, pages & ~surface.ownedPages));
            continue;
        }
        if (surface.depth) {
            // Depth is never read back, so a host write to its region simply
            // retires the texture; the next acquire starts clean.
            traceSurface("depth-discard", surface);
            surface.undefined = true;
            surface.gpuDirty.clear();
            surface.ownedPages.reset();
            ++m_stats.depthDiscards;
            continue;
        }

        const GsRegion written = regionForPages(surface, pages);
        if (written.empty())
            continue;

        // Local memory is authoritative for this region now, so the texture
        // must not be resolved back over it. Anything the GPU still owned there
        // was resolved before the write landed (see Impl::settleFor); leaving
        // it marked dirty lets a stale surface overwrite the new contents at
        // the next resolve, which blanked the display buffer.
        surface.needsUpload.merge(written);
        surface.ownedPages &= ~pages;
        if (surface.ownedPages.none() || written.contains(surface.gpuDirty)) {
            surface.gpuDirty.clear();
            surface.ownedPages.reset();
            surface.cpuPatches.clear();
        }
        traceSurface("invalidate", surface);
    }
}

namespace {
// Whole CT32 pages: each GS page is one 64x32 cell of the surface (a block
// scale times that when upscaled), so host writes can be patched in and
// uploads done page by page. `anyScale` accepts an upscaled one too.
bool nativeCt32(const GsSurface &surface, bool anyScale = false) {
    return surface.psm == GS_PSM_CT32 && (anyScale || surface.scale == 1u) && (surface.base & 31u) == 0u &&
           surface.width == surface.bufferWidth * 64u &&
           surface.pages.count() == surface.bufferWidth * ((surface.height + 31u) / 32u) &&
           !surface.undefined;
}
}

GsSurface *GsTargetCache::nativeOwner(const GsPageSet &pages, bool allowScaled) {
    GsSurface *owner = nullptr;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.ownedPages & pages).none())
            continue;
        if (owner)
            return nullptr;
        owner = &surface;
    }
    if (!owner || !nativeCt32(*owner, allowScaled) || (pages & ~owner->pages).any())
        return nullptr;
    return owner;
}

GsSurface *GsTargetCache::consolidateNativeOwner(const GsPageSet &pages, bool allowScaled,
                                                 std::string &error,
                                                 SDL_GPUCommandBuffer *commands) {
    std::array<GsSurface *, 8> inlineOwners{};
    size_t count = 0u;
    std::vector<GsSurface *> overflow;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.ownedPages & pages).none())
            continue;
        if (overflow.empty() && count < inlineOwners.size()) {
            inlineOwners[count++] = &surface;
        } else {
            if (overflow.empty())
                overflow.assign(inlineOwners.begin(), inlineOwners.begin() + count);
            overflow.push_back(&surface);
        }
    }
    if (count == 0u)
        return nullptr;
    GsSurface **owners = overflow.empty() ? inlineOwners.data() : overflow.data();
    const size_t ownerCount = overflow.empty() ? count : overflow.size();
    if (ownerCount == 1u) {
        GsSurface *owner = owners[0];
        if (!nativeCt32(*owner, allowScaled) || (pages & ~owner->pages).any())
            return nullptr;
        return owner;
    }

    GsSurface *primary = nullptr;
    for (size_t i = 0u; i < ownerCount; ++i) {
        GsSurface *cand = owners[i];
        if (!nativeCt32(*cand, allowScaled) || cand->height % 32u != 0u || (pages & ~cand->pages).any())
            continue;
        if (!primary || cand->pages.count() > primary->pages.count())
            primary = cand;
    }
    if (!primary)
        return nullptr;

    std::vector<GsSurface *> others;
    others.reserve(ownerCount - 1u);
    for (size_t i = 0u; i < ownerCount; ++i) {
        GsSurface *other = owners[i];
        if (other == primary)
            continue;
        if (!nativeCt32(*other, allowScaled) || other->scale != primary->scale ||
            other->height % 32u != 0u)
            return nullptr;
        others.push_back(other);
    }
    if (!importColorPages(*primary, others, error, commands))
        return nullptr;
    return primary;
}

bool GsTargetCache::canPatchHostWrite(const GsPageSet &pages) const {
    bool owned = false;
    for (const auto &candidate : m_surfaces) {
        const GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.pages & pages).none())
            continue;
        owned = true;
        // Pending uploads are fine: a patch only lands in pages the GPU owns,
        // and a whole-page surface refreshes only the pages it does not.
        if (!nativeCt32(surface, true) || surface.height % 32u != 0u)
            return false;
    }
    return owned;
}

void GsTargetCache::patchHostWrite(const GsPageSet &pages, uint32_t base, uint32_t bw,
                                  uint32_t x, uint32_t y, uint32_t width,
                                  uint32_t firstPixel, uint32_t endPixel) {
    std::vector<GsSurface *> activeSurfaces;
    activeSurfaces.reserve(m_surfaces.size());
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (!surface.depth && !surface.gpuDirty.empty() && (surface.ownedPages & pages).any())
            activeSurfaces.push_back(&surface);
    }

    auto patchSubRect = [&](const GsRegion &rect) {
        for (uint32_t ty = rect.y0; ty < rect.y1;) {
            const uint32_t ey = std::min(rect.y1, (ty | 7u) + 1u);
            for (uint32_t tx = rect.x0; tx < rect.x1;) {
                const uint32_t ex = std::min(rect.x1, (tx | 7u) + 1u);
                const uint32_t block = (GSPSMCT32::addrPSMCT32(base, bw, tx, ty) >> 8u) & 0x3fffu;
                const uint32_t page = block >> 5u;
                auto &words = m_cpuWords[block];
                if (words.generation != m_pageGeneration[page])
                    words = {m_pageGeneration[page], 0u};
                words.mask |= ct32Words(tx & 7u, ty & 7u, ((ex - 1u) & 7u) + 1u, ((ey - 1u) & 7u) + 1u);
                for (GsSurface *surface : activeSurfaces) {
                    if (!surface->ownedPages.test(page))
                        continue;
                    const uint32_t relativePage = (page + kGsPageCount - (surface->base >> 5u)) % kGsPageCount;
                    const auto position = kBlockPositions[block & 31u];
                    const uint32_t dx = (relativePage % surface->bufferWidth) * 64u + position[0] + (tx & 7u);
                    const uint32_t dy = (relativePage / surface->bufferWidth) * 32u + position[1] + (ty & 7u);
                    addCpuPatch(*surface, {dx, dy, std::min(dx + ex - tx, surface->width),
                                           std::min(dy + ey - ty, surface->height)});
                }
                tx = ex;
            }
            ty = ey;
        }
    };

    auto patchRect = [&](const GsRegion &rect) {
        if ((base & 31u) != 0u) {
            patchSubRect(rect);
            return;
        }
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        for (uint32_t py = rect.y0; py < rect.y1;) {
            const uint32_t pey = std::min(rect.y1, (py | 31u) + 1u);
            const bool wholeRow = (py & 31u) == 0u && (pey - py) == 32u;
            for (uint32_t px = rect.x0; px < rect.x1;) {
                const uint32_t pex = std::min(rect.x1, (px | 63u) + 1u);
                if (wholeRow && (px & 63u) == 0u && (pex - px) == 64u) {
                    const uint32_t page = ((base >> 5u) + (py >> 5u) * effBw + (px >> 6u)) % kGsPageCount;
                    const uint64_t gen = m_pageGeneration[page];
                    auto *const blockBase = &m_cpuWords[page << 5u];
                    for (uint32_t b = 0u; b < 32u; ++b)
                        blockBase[b] = {gen, ~uint64_t(0u)};
                    for (GsSurface *surface : activeSurfaces) {
                        if (!surface->ownedPages.test(page))
                            continue;
                        const uint32_t relativePage = (page + kGsPageCount - (surface->base >> 5u)) % kGsPageCount;
                        const uint32_t dx = (relativePage % surface->bufferWidth) * 64u;
                        const uint32_t dy = (relativePage / surface->bufferWidth) * 32u;
                        addCpuPatch(*surface, {dx, dy, std::min(dx + 64u, surface->width),
                                               std::min(dy + 32u, surface->height)});
                    }
                } else {
                    patchSubRect({px, py, pex, pey});
                }
                px = pex;
            }
            py = pey;
        }
    };
    // A byte payload may finish midway through a row or even a packed pixel.
    // Only completed pixels reported by the transfer engine are authoritative.
    if (firstPixel < endPixel && firstPixel % width != 0u) {
        const uint32_t count = std::min(endPixel - firstPixel, width - firstPixel % width);
        patchRect({x + firstPixel % width, y + firstPixel / width,
                   x + firstPixel % width + count, y + firstPixel / width + 1u});
        firstPixel += count;
    }
    const uint32_t rows = (endPixel - firstPixel) / width;
    if (rows != 0u) {
        patchRect({x, y + firstPixel / width, x + width, y + firstPixel / width + rows});
        firstPixel += rows * width;
    }
    if (firstPixel < endPixel)
        patchRect({x, y + firstPixel / width, x + endPixel - firstPixel, y + firstPixel / width + 1u});
    invalidate(pages, true);
}

void GsTargetCache::patchHostWriteIndexed(const GsPageSet &pages, uint32_t base, uint32_t bw,
                                          uint32_t psm, uint32_t x, uint32_t y,
                                          uint32_t width, uint32_t height) {
    const uint32_t p = psm & 0x3fu;
    if ((p != GS_PSM_T4 && p != GS_PSM_T8) || width == 0u || height == 0u)
        return;

    std::vector<GsSurface *> activeSurfaces;
    activeSurfaces.reserve(m_surfaces.size());
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (!surface.depth && !surface.gpuDirty.empty() && (surface.ownedPages & pages).any())
            activeSurfaces.push_back(&surface);
    }

    const uint32_t effBw = std::max<uint32_t>(bw, 1u);
    const uint32_t blockW = (p == GS_PSM_T4) ? 32u : 16u;
    const uint32_t blockH = 16u;
    const uint32_t pageW = 128u;
    const uint32_t pageH = (p == GS_PSM_T4) ? 128u : 64u;
    const bool wholePageCapable = (base & 31u) == 0u && (effBw & 1u) == 0u;
    const uint32_t endX = x + width;
    const uint32_t endY = y + height;

    auto blockOf = [p, base, effBw](uint32_t tx, uint32_t ty) -> uint32_t {
        return (p == GS_PSM_T4)
            ? ((GSPSMT4::addrPSMT4(base, effBw, tx, ty) >> 9u) & 0x3fffu)
            : ((GSPSMT8::addrPSMT8(base, effBw, tx, ty) >> 8u) & 0x3fffu);
    };

    for (uint32_t by = y; by < endY;) {
        const bool wholePageRow =
            wholePageCapable && (by & (pageH - 1u)) == 0u && by + pageH <= endY;
        const uint32_t stepY = wholePageRow ? pageH : blockH;
        const uint32_t nextY = std::min(by + stepY, endY);
        for (uint32_t bx = x; bx < endX;) {
            const bool wholePage =
                wholePageRow && (bx & (pageW - 1u)) == 0u && bx + pageW <= endX;
            if (wholePage) {
                const uint32_t block0 = blockOf(bx, by);
                if ((block0 & 31u) == 0u) {
                    const uint32_t page = block0 >> 5u;
                    const uint64_t gen = m_pageGeneration[page];
                    auto *const blockBase = &m_cpuWords[page << 5u];
                    for (uint32_t b = 0u; b < 32u; ++b)
                        blockBase[b] = {gen, ~uint64_t(0u)};
                    for (GsSurface *surface : activeSurfaces) {
                        if (!surface->ownedPages.test(page))
                            continue;
                        const uint32_t relativePage =
                            (page + kGsPageCount - (surface->base >> 5u)) % kGsPageCount;
                        const uint32_t dx = (relativePage % surface->bufferWidth) * 64u;
                        const uint32_t dy = (relativePage / surface->bufferWidth) * 32u;
                        addCpuPatch(*surface, {dx, dy, std::min(dx + 64u, surface->width),
                                               std::min(dy + 32u, surface->height)});
                    }
                    bx += pageW;
                    continue;
                }
            }

            const uint32_t colStep =
                wholePageRow ? std::min(pageW - (bx & (pageW - 1u)), endX - bx) : (endX - bx);
            const uint32_t spanEndX = wholePage ? (bx + pageW) : (bx + colStep);
            for (uint32_t ty = by; ty < nextY; ty += blockH) {
                for (uint32_t tx = bx; tx < spanEndX; tx += blockW) {
                    const uint32_t block = blockOf(tx, ty);
                    const uint32_t page = block >> 5u;
                    m_cpuWords[block] = {m_pageGeneration[page], ~uint64_t(0u)};
                    for (GsSurface *surface : activeSurfaces) {
                        if (!surface->ownedPages.test(page))
                            continue;
                        const uint32_t relativePage =
                            (page + kGsPageCount - (surface->base >> 5u)) % kGsPageCount;
                        const auto position = kBlockPositions[block & 31u];
                        const uint32_t dx =
                            (relativePage % surface->bufferWidth) * 64u + position[0];
                        const uint32_t dy =
                            (relativePage / surface->bufferWidth) * 32u + position[1];
                        addCpuPatch(*surface, {dx, dy, std::min(dx + 8u, surface->width),
                                               std::min(dy + 8u, surface->height)});
                    }
                }
            }
            bx = spanEndX;
        }
        by = nextY;
    }
    invalidate(pages, true);
}

void GsTargetCache::markReadPagesCt32(GsPageSet &pages, uint32_t base, uint32_t bw,
                                     const GsRegion &region) const {
    for (uint32_t y = region.y0; y < region.y1;) {
        const uint32_t ey = std::min(region.y1, (y | 7u) + 1u);
        for (uint32_t x = region.x0; x < region.x1;) {
            const uint32_t ex = std::min(region.x1, (x | 7u) + 1u);
            const uint32_t block = (GSPSMCT32::addrPSMCT32(base, bw, x, y) >> 8u) & 0x3fffu;
            const uint32_t page = block >> 5u;
            const auto &words = m_cpuWords[block];
            const uint64_t wanted = ct32Words(x & 7u, y & 7u, ((ex - 1u) & 7u) + 1u, ((ey - 1u) & 7u) + 1u);
            if (words.generation != m_pageGeneration[page] || (words.mask & wanted) != wanted)
                pages.set(page);
            x = ex;
        }
        y = ey;
    }
}

void GsTargetCache::markReadPagesIndexed(GsPageSet &pages, uint32_t base, uint32_t bw,
                                         uint32_t psm, const GsRegion &region) const {
    if (region.empty())
        return;
    const uint32_t effBw = std::max<uint32_t>(bw, 1u);
    const uint32_t p = psm & 0x3fu;
    const uint32_t xMask = (p == GS_PSM_T4) ? 31u : 15u;
    for (uint32_t y = region.y0; y < region.y1;) {
        const uint32_t ey = std::min(region.y1, (y | 15u) + 1u);
        for (uint32_t x = region.x0; x < region.x1;) {
            const uint32_t ex = std::min(region.x1, (x | xMask) + 1u);
            const uint32_t block = (p == GS_PSM_T4)
                ? ((GSPSMT4::addrPSMT4(base, effBw, x, y) >> 9u) & 0x3fffu)
                : ((GSPSMT8::addrPSMT8(base, effBw, x, y) >> 8u) & 0x3fffu);
            const uint32_t page = block >> 5u;
            const auto &words = m_cpuWords[block];
            if (words.generation != m_pageGeneration[page] || words.mask != ~uint64_t(0u))
                pages.set(page);
            x = ex;
        }
        y = ey;
    }
}

bool GsTargetCache::allBlocksCpuCurrent(uint32_t base, uint32_t bw, uint32_t psm,
                                        const GsRegion &region) const {
    if (region.empty())
        return true;
    const uint32_t effBw = std::max<uint32_t>(bw, 1u);
    const uint32_t p = psm & 0x3fu;
    const uint32_t xMask = (p == GS_PSM_T4) ? 31u : 15u;
    for (uint32_t y = region.y0; y < region.y1;) {
        const uint32_t ey = std::min(region.y1, (y | 15u) + 1u);
        for (uint32_t x = region.x0; x < region.x1;) {
            const uint32_t ex = std::min(region.x1, (x | xMask) + 1u);
            const uint32_t block = (p == GS_PSM_T4)
                ? ((GSPSMT4::addrPSMT4(base, effBw, x, y) >> 9u) & 0x3fffu)
                : ((GSPSMT8::addrPSMT8(base, effBw, x, y) >> 8u) & 0x3fffu);
            const uint32_t page = block >> 5u;
            const auto &words = m_cpuWords[block];
            if (words.generation != m_pageGeneration[page] || words.mask != ~uint64_t(0u))
                return false;
            x = ex;
        }
        y = ey;
    }
    return true;
}

bool GsTargetCache::ownsAny(const GsPageSet &pages) const {
    for (const auto &candidate : m_surfaces) {
        if (candidate->depth || candidate->gpuDirty.empty())
            continue;
        if ((candidate->ownedPages & pages).any())
            return true;
    }
    return false;
}

bool GsTargetCache::ownsPage(uint32_t page) const {
    for (const auto &candidate : m_surfaces) {
        if (candidate->depth || candidate->gpuDirty.empty())
            continue;
        if (candidate->ownedPages.test(page))
            return true;
    }
    return false;
}

GsSurface *GsTargetCache::findOwnedCt32Page(uint32_t page, uint32_t requiredScale,
                                            uint32_t &outPageX, uint32_t &outPageY) const {
    for (const auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || !surface.ownedPages.test(page) ||
            !nativeCt32(surface, true) || surface.height % 32u != 0u ||
            surface.scale != requiredScale || !surface.texture)
            continue;
        const uint32_t relative = (page + kGsPageCount - (surface.base >> 5u)) % kGsPageCount;
        const uint32_t px = (relative % surface.bufferWidth) * 64u;
        const uint32_t py = (relative / surface.bufferWidth) * 32u;
        if (px + 64u <= surface.width && py + 32u <= surface.height) {
            outPageX = px;
            outPageY = py;
            return &surface;
        }
    }
    return nullptr;
}

GsSurface *GsTargetCache::findOwnedFeedbackTailPage(uint32_t page, uint32_t lx, uint32_t ly,
                                                    uint32_t sw, uint32_t sh, bool allowCt24,
                                                    uint32_t &outX, uint32_t &outY,
                                                    uint32_t &outScale) const {
    for (const auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || !surface.ownedPages.test(page) ||
            surface.undefined || !surface.texture || (surface.base & 31u) != 0u ||
            surface.width != surface.bufferWidth * 64u)
            continue;
        if (surface.psm != GS_PSM_CT32 && (!allowCt24 || surface.psm != GS_PSM_CT24))
            continue;
        const uint32_t relative = (page + kGsPageCount - (surface.base >> 5u)) % kGsPageCount;
        const uint32_t px = (relative % surface.bufferWidth) * 64u;
        const uint32_t py = (relative / surface.bufferWidth) * 32u;
        if (px + lx + sw <= surface.width && py + ly + sh <= surface.height) {
            outX = px + lx;
            outY = py + ly;
            outScale = std::max(surface.scale, 1u);
            return &surface;
        }
    }
    return nullptr;
}

bool GsTargetCache::ensureDownloadBuffer(size_t bytes, std::string &error) {
    if (m_download && m_downloadCapacity >= bytes)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (m_download)
        SDL_ReleaseGPUTransferBuffer(device, m_download);
    m_download = nullptr;
    m_downloadCapacity = 0u;

    size_t capacity = std::max<size_t>(bytes, 256u * 1024u);
    capacity = (capacity + 0xffffu) & ~size_t(0xffffu);
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = static_cast<uint32_t>(capacity);
    m_download = SDL_CreateGPUTransferBuffer(device, &info);
    if (!m_download) {
        error = std::string("SDL_CreateGPUTransferBuffer(resolve): ") + SDL_GetError();
        return false;
    }
    m_downloadCapacity = info.size;
    return true;
}

bool GsTargetCache::ensureUploadBuffer(size_t bytes, std::string &error) {
    if (m_upload && m_uploadCapacity >= bytes)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (m_upload)
        SDL_ReleaseGPUTransferBuffer(device, m_upload);
    m_upload = nullptr;
    m_uploadCapacity = 0u;

    size_t capacity = std::max<size_t>(bytes, 2u * 1024u * 1024u);
    capacity = (capacity + 0xffffu) & ~size_t(0xffffu);
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    info.size = static_cast<uint32_t>(capacity);
    m_upload = SDL_CreateGPUTransferBuffer(device, &info);
    if (!m_upload) {
        error = std::string("SDL_CreateGPUTransferBuffer(refresh): ") + SDL_GetError();
        return false;
    }
    m_uploadCapacity = info.size;
    m_uploadCursor = 0u;
    return true;
}

bool GsTargetCache::ensureStagingTexture(SDL_GPUTexture *&texture, uint32_t &capWidth, uint32_t &capHeight,
                                         uint32_t width, uint32_t height, const char *label,
                                         std::string &error) {
    if (texture && capWidth >= width && capHeight >= height)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    const uint32_t targetWidth = std::max(capWidth, width);
    const uint32_t targetHeight = std::max(capHeight, height);
    if (texture)
        SDL_ReleaseGPUTexture(device, texture);
    texture = nullptr;
    capWidth = 0u;
    capHeight = 0u;

    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.width = targetWidth;
    info.height = targetHeight;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texture = SDL_CreateGPUTexture(device, &info);
    if (!texture) {
        error = std::string("SDL_CreateGPUTexture(") + label + "): " + SDL_GetError();
        return false;
    }
    capWidth = targetWidth;
    capHeight = targetHeight;
    return true;
}

bool GsTargetCache::resolve(const GsPageSet &pages, std::string &error, ResolveCaller caller) {
    std::vector<ResolveItem> items;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty())
            continue;
        if ((surface.ownedPages & pages).none())
            continue;
        // Only the part the caller is about to read, intersected with the part
        // the GPU actually owns.
        const GsRegion wanted = regionForPages(surface, pages);
        if (!wanted.intersects(surface.gpuDirty))
            continue;

        ++surface.readbacksSinceDraw;
        if (surface.readbacksSinceDraw <= 1u &&
            nativeCt32(surface, true) && surface.height % 32u == 0u) {
            const GsPageSet wantedPages = pages & surface.ownedPages;
            GsRegion region = regionForPages(surface, wantedPages);
            region.x0 = std::max(region.x0, surface.gpuDirty.x0);
            region.y0 = std::max(region.y0, surface.gpuDirty.y0);
            region.x1 = std::min(region.x1, surface.gpuDirty.x1);
            region.y1 = std::min(region.y1, surface.gpuDirty.y1);
            if (!region.empty() &&
                uint64_t(region.width()) * region.height() <
                    uint64_t(surface.gpuDirty.width()) * surface.gpuDirty.height()) {
                items.push_back({&surface, region, wantedPages, true, false});
                continue;
            }
        }
        items.push_back({&surface, surface.gpuDirty, {}, false, false});
    }
    return resolveItems(items, caller, error);
}

bool GsTargetCache::resolveAll(std::string &error) {
    std::vector<GsSurface *> surfaces;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty())
            continue;
        surfaces.push_back(&surface);
    }
    return resolveSurfaces(surfaces, error);
}

bool GsTargetCache::resolveForHostWrite(const GsPageSet &pages, std::string &error,
                                        const GsPageSet &covered) {
    std::vector<ResolveItem> items;
    for (auto &candidate : m_surfaces) {
        auto &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.pages & pages).none())
            continue;
        // Whole CT32 pages refresh page by page, never over a page the GPU
        // still owns, so only the owned pages the write lands in part of
        // need their contents in local memory: it replaces the rest of
        // what it touches. At a scale above 1 a resolve is a full stall and
        // a downsample, and DQ8 reuses target memory for texture uploads.
        if (nativeCt32(surface, true) && surface.height % 32u == 0u) {
            const GsPageSet partial = pages & ~covered & surface.ownedPages;
            if (partial.none())
                continue;
            GsRegion region = regionForPages(surface, partial);
            region.x0 = std::max(region.x0, surface.gpuDirty.x0);
            region.y0 = std::max(region.y0, surface.gpuDirty.y0);
            region.x1 = std::min(region.x1, surface.gpuDirty.x1);
            region.y1 = std::min(region.y1, surface.gpuDirty.y1);
            if (region.empty()) {
                // Local memory now holds them, and the write is about to change
                // them there: hand them over without waiting on a download.
                surface.ownedPages &= ~partial;
                surface.needsUpload.merge(regionForPages(surface, partial));
                if (surface.ownedPages.none()) {
                    surface.gpuDirty.clear();
                    surface.ownedPages.reset();
                }
                m_lastCleanColorView = nullptr;
                continue;
            }
            items.push_back({&surface, region, partial, true, true});
            continue;
        }
        // Include earlier CPU writes: two disjoint invalidations can merge
        // across a GPU-owned middle even when neither alone touches it.
        GsRegion upload = surface.needsUpload;
        upload.merge(regionForPages(surface, pages));
        if (upload.intersects(surface.gpuDirty))
            items.push_back({&surface, surface.gpuDirty, {}, false, false});
    }
    return resolveItems(items, ResolveCaller::HostWrite, error);
}

bool GsTargetCache::resolveSurfaces(const std::vector<GsSurface *> &surfaces,
                                    std::string &error) {
    if (surfaces.empty())
        return true;
    std::vector<ResolveItem> items;
    items.reserve(surfaces.size());
    for (GsSurface *surface : surfaces) {
        if (!surface || surface->gpuDirty.empty())
            continue;
        items.push_back({surface, surface->gpuDirty, {}, false, false});
    }
    return resolveItems(items, ResolveCaller::Other, error);
}

bool GsTargetCache::resolveItems(const std::vector<ResolveItem> &items,
                                 ResolveCaller caller,
                                 std::string &error) {
    if (items.empty())
        return true;
    m_lastCleanColorView = nullptr;
    ScopedStatsTimer timer(m_stats.resolveNanos, m_timingEnabled);
    switch (caller) {
    case ResolveCaller::Texture: ++m_stats.resolveCallsTexture; break;
    case ResolveCaller::HostWrite: ++m_stats.resolveCallsHostWrite; break;
    case ResolveCaller::ColorView: ++m_stats.resolveCallsColorView; break;
    case ResolveCaller::FeedbackTail: ++m_stats.resolveCallsFeedbackTail; break;
    case ResolveCaller::Other:
    default: ++m_stats.resolveCallsOther; break;
    }

    auto applyPartialUpdate = [this](const ResolveItem &item) {
        if (!item.partial)
            return;
        GsSurface &surface = *item.surface;
        surface.ownedPages &= ~item.clearPages;
        if (item.markNeedsUpload)
            surface.needsUpload.merge(regionForPages(surface, item.clearPages));
        if (surface.ownedPages.none()) {
            surface.gpuDirty.clear();
            surface.ownedPages.reset();
        } else if (!item.markNeedsUpload) {
            const auto remaining = regionForPages(surface, surface.ownedPages);
            surface.gpuDirty.x0 = std::max(surface.gpuDirty.x0, remaining.x0);
            surface.gpuDirty.y0 = std::max(surface.gpuDirty.y0, remaining.y0);
            surface.gpuDirty.x1 = std::min(surface.gpuDirty.x1, remaining.x1);
            surface.gpuDirty.y1 = std::min(surface.gpuDirty.y1, remaining.y1);
        }
    };

    const ReadbackMode mode = configuredReadbackMode();
    if (mode == ReadbackMode::Disabled ||
        (mode == ReadbackMode::NoReadbacks &&
         (caller == ResolveCaller::Texture || caller == ResolveCaller::HostWrite))) {
        for (const auto &item : items) {
            if (item.partial) {
                applyPartialUpdate(item);
            } else {
                item.surface->gpuDirty.clear();
                item.surface->ownedPages.reset();
            }
        }
        return true;
    }

    uint64_t bytes = 0u;
    uint32_t stagingWidth = 0u;
    uint32_t stagingHeight = 0u;
    std::vector<GsSurface *> patchSurfaces;
    for (const auto &item : items) {
        const auto &region = item.region;
        bytes += (uint64_t(region.width()) * region.height() * 4u + 255u) & ~uint64_t(255u);
        if (item.surface->scale > 1u) {
            stagingWidth = std::max(stagingWidth, region.width());
            stagingHeight += region.height();
        }
        if (!item.surface->cpuPatches.empty() &&
            std::find(patchSurfaces.begin(), patchSurfaces.end(), item.surface) == patchSurfaces.end()) {
            patchSurfaces.push_back(item.surface);
        }
    }
    const bool canBatch = bytes <= 16u * 1024u * 1024u &&
                          stagingWidth <= 4096u && stagingHeight <= 4096u;
    if (!canBatch) {
        for (const auto &item : items) {
            if (!resolveRegion(*item.surface, item.region, error))
                return false;
            applyPartialUpdate(item);
        }
        return true;
    }
    if (traceEnabled()) {
        const char *callerName =
            caller == ResolveCaller::Texture ? "tex" :
            caller == ResolveCaller::HostWrite ? "host" :
            caller == ResolveCaller::ColorView ? "view" :
            caller == ResolveCaller::FeedbackTail ? "fb" : "other";
        std::fprintf(stderr, "[target] resolve-caller=%s surfaces=%zu bytes=%llu\n",
                     callerName, items.size(), static_cast<unsigned long long>(bytes));
        if (items.size() == 1u)
            traceSurface("resolve", *items[0].surface, uint64_t(items[0].region.width()) * items[0].region.height());
        else
            std::fprintf(stderr, "[target] resolve-batch surfaces=%zu bytes=%llu\n",
                         items.size(), static_cast<unsigned long long>(bytes));
    }

    SDL_GPUDevice *device = m_device.handle();
    if (!ensureDownloadBuffer(static_cast<size_t>(bytes), error))
        return false;
    if (stagingHeight > 0u &&
        !ensureStagingTexture(m_resolveStaging, m_resolveStagingWidth, m_resolveStagingHeight,
                              stagingWidth, stagingHeight, "resolve batch staging", error))
        return false;

    if (!flushBeforeStandalone(error))
        return false;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(resolve batch): ") + SDL_GetError();
        return false;
    }
    if (!patchSurfaces.empty() && !recordUploadPlan(patchSurfaces, commands, false, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (stagingHeight > 0u) {
        uint32_t yOffset = 0u;
        for (const auto &item : items) {
            GsSurface *surface = item.surface;
            if (surface->scale <= 1u)
                continue;
            const auto &region = item.region;
            SDL_GPUBlitInfo blit{};
            blit.source.texture = surface->texture;
            blit.source.x = region.x0 * surface->scale;
            blit.source.y = region.y0 * surface->scale;
            blit.source.w = region.width() * surface->scale;
            blit.source.h = region.height() * surface->scale;
            blit.destination.texture = m_resolveStaging;
            blit.destination.x = 0u;
            blit.destination.y = yOffset;
            blit.destination.w = region.width();
            blit.destination.h = region.height();
            blit.load_op = (yOffset == 0u) ? SDL_GPU_LOADOP_DONT_CARE : SDL_GPU_LOADOP_LOAD;
            blit.filter = SDL_GPU_FILTER_NEAREST;
            SDL_BlitGPUTexture(commands, &blit);
            yOffset += region.height();
        }
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(resolve batch): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    uint32_t offset = 0u;
    uint32_t yOffset = 0u;
    for (const auto &item : items) {
        GsSurface *surface = item.surface;
        const auto &region = item.region;
        SDL_GPUTextureRegion source{};
        if (surface->scale > 1u) {
            source.texture = m_resolveStaging;
            source.x = 0u;
            source.y = yOffset;
            yOffset += region.height();
        } else {
            source.texture = surface->texture;
            source.x = region.x0;
            source.y = region.y0;
        }
        source.w = region.width();
        source.h = region.height();
        source.d = 1u;
        SDL_GPUTextureTransferInfo destination{};
        destination.transfer_buffer = m_download;
        destination.offset = offset;
        destination.pixels_per_row = source.w;
        destination.rows_per_layer = source.h;
        SDL_DownloadFromGPUTexture(copy, &source, &destination);
        offset += (source.w * source.h * 4u + 255u) & ~255u;
    }
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence) {
        error = std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(resolve batch): ") + SDL_GetError();
        return false;
    }
    SDL_GPUFence *fences[] = {fence};
    ++m_stats.resolveFenceWaits;
    const bool waited = SDL_WaitForGPUFences(device, true, fences, 1u);
    SDL_ReleaseGPUFence(device, fence);
    if (!waited) {
        error = std::string("SDL_WaitForGPUFences(resolve batch): ") + SDL_GetError();
        return false;
    }
    const auto *mapped = static_cast<const uint8_t *>(SDL_MapGPUTransferBuffer(device, m_download, false));
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(resolve batch): ") + SDL_GetError();
        return false;
    }
    // The textures are independent; preserve the original VRAM writeback order.
    offset = 0u;
    for (const auto &item : items) {
        const auto &region = item.region;
        writeResolved(*item.surface, region, mapped + offset);
        applyPartialUpdate(item);
        offset += (region.width() * region.height() * 4u + 255u) & ~255u;
    }
    SDL_UnmapGPUTransferBuffer(device, m_download);
    return true;
}

bool GsTargetCache::resolveSurface(GsSurface &surface, std::string &error) {
    if (surface.gpuDirty.empty())
        return true;
    ScopedStatsTimer timer(m_stats.resolveNanos, m_timingEnabled);
    ++m_stats.resolveCallsOther;
    return resolveRegion(surface, surface.gpuDirty, error);
}

bool GsTargetCache::resolveRegion(GsSurface &surface, GsRegion region,
                                  std::string &error) {
    if (region.empty())
        return true;
    m_lastCleanColorView = nullptr;
    if (!applyCpuPatches(surface, error))
        return false;
    if (!downloadScaled(surface, region, m_staging, error))
        return false;
    writeResolved(surface, region, m_staging.data());
    return true;
}

void GsTargetCache::writeResolved(GsSurface &surface, GsRegion region,
                                  const uint8_t *pixels) {
    if (traceEnabled()) {
        uint64_t nonBlack = 0u;
        const size_t bytes = size_t(region.width()) * region.height() * 4u;
        for (size_t i = 0u; i < bytes; i += 4u) {
            if (pixels[i] != 0u || pixels[i + 1u] != 0u || pixels[i + 2u] != 0u)
                ++nonBlack;
        }
        traceSurface("resolve", surface, nonBlack);
    }

    const uint32_t regionWidth = region.width();
    GsPageSet resolvedPages;
    gsMarkPages(resolvedPages, surface.base, surface.bufferWidth, surface.psm,
                region.width(), region.height(), region.x0, region.y0);
    if (surface.psm == GS_PSM_CT32 && (resolvedPages & ~surface.ownedPages).none()) {
        GSMem::WriteRunCT32(m_vram.data(), surface.base, surface.bufferWidth,
                            region.x0, region.x1, region.x0, region.y0,
                            pixels, regionWidth * region.height());
    } else {
        for (uint32_t y = region.y0; y < region.y1; ++y) {
            const uint8_t *row =
                pixels + static_cast<size_t>(y - region.y0) * regionWidth * 4u;
            for (uint32_t x = region.x0; x < region.x1; ++x) {
                if (surface.psm == GS_PSM_CT32) {
                    const uint32_t page = (GSPSMCT32::addrPSMCT32(surface.base,
                        surface.bufferWidth, x, y) >> 13u) % kGsPageCount;
                    if (!surface.ownedPages.test(page)) continue;
                }
                m_vram.write(surface.psm, surface.base, surface.bufferWidth, x, y,
                             packColorToPsm(surface.psm, row + (x - region.x0) * 4u));
            }
        }
    }

    if (region.contains(surface.gpuDirty)) {
        surface.gpuDirty.clear();
        surface.ownedPages.reset();
    }
    ++m_stats.colorResolves;
    m_stats.resolvedPixels += static_cast<uint64_t>(regionWidth) * region.height();
}

bool GsTargetCache::refresh(GsSurface &surface, std::string &error) {
    if (surface.cpuPatches.empty() && surface.needsUpload.empty())
        return true;
    if (surface.depth) {
        surface.cpuPatches.clear();
        surface.needsUpload.clear();
        return true;
    }
    std::vector<GsSurface *> one{&surface};
    return recordRefreshes(one, nullptr, error);
}

bool GsTargetCache::prepareColorView(GsSurface &surface, std::string &error,
                                     SDL_GPUCommandBuffer *commands) {
    if (m_lastCleanColorView == &surface)
        return true;
    std::array<GsSurface *, 8> inlineSurfaces{};
    size_t count = 0u;
    std::vector<GsSurface *> overflow;
    for (auto &candidate : m_surfaces) {
        GsSurface &other = *candidate;
        if (&other == &surface || other.depth || other.gpuDirty.empty() ||
            (other.ownedPages & surface.pages).none())
            continue;
        if (overflow.empty() && count < inlineSurfaces.size()) {
            inlineSurfaces[count++] = &other;
        } else {
            if (overflow.empty())
                overflow.assign(inlineSurfaces.begin(), inlineSurfaces.begin() + count);
            overflow.push_back(&other);
        }
    }
    if (count == 0u) {
        m_lastCleanColorView = &surface;
        return true;
    }
    std::vector<GsSurface *> surfaces = overflow.empty()
        ? std::vector<GsSurface *>(inlineSurfaces.begin(), inlineSurfaces.begin() + count)
        : std::move(overflow);
    if (surfaces.size() == 1u && surface.gpuDirty.empty()) {
        GsSurface &source = *surfaces.front();
        const bool to16 = source.psm == GS_PSM_CT32 && surface.psm == GS_PSM_CT16;
        const bool to32 = source.psm == GS_PSM_CT16 && surface.psm == GS_PSM_CT32;
        const uint32_t height32 = to16 ? source.height : surface.height;
        const uint32_t height16 = to16 ? surface.height : source.height;
        if ((to16 || to32) && source.scale == surface.scale &&
            source.base == surface.base && (source.base & 31u) == 0u &&
            source.bufferWidth == surface.bufferWidth && source.width == surface.width &&
            source.width == source.bufferWidth * 64u && height32 % 32u == 0u &&
            height16 == height32 * 2u && source.pages == surface.pages &&
            source.pages.count() == source.bufferWidth * (height32 / 32u) &&
            source.needsUpload.empty() && !source.undefined) {
            // The complete texture is authoritative: GPU-owned pixels plus
            // unchanged pixels imported from VRAM. Reinterpret those same GS
            // bytes and move ownership, so later resolves cannot write an old
            // view over the new format's draws. Mixed owners retain readback.
            const bool ownsCommands = commands == nullptr;
            if (ownsCommands) {
                if (!flushBeforeStandalone(error))
                    return false;
                commands = SDL_AcquireGPUCommandBuffer(m_device.handle());
                if (!commands) {
                    error = std::string("SDL_AcquireGPUCommandBuffer(reinterpret): ") + SDL_GetError();
                    return false;
                }
            }
            if (!source.cpuPatches.empty()) {
                std::vector<GsSurface *> one{&source};
                if (!recordUploadPlan(one, commands, false, error)) {
                    if (ownsCommands)
                        SDL_CancelGPUCommandBuffer(commands);
                    return false;
                }
            }
            if (!m_device.reinterpretColor(source.texture, surface.texture,
                                           surface.width, surface.height, to16, surface.scale,
                                           error, commands)) {
                if (ownsCommands)
                    SDL_CancelGPUCommandBuffer(commands);
                return false;
            }
            if (ownsCommands && !SDL_SubmitGPUCommandBuffer(commands)) {
                error = std::string("SDL_SubmitGPUCommandBuffer(reinterpret): ") + SDL_GetError();
                return false;
            }
            source.gpuDirty.clear();
            source.ownedPages.reset();
            surface.needsUpload.clear();
            markDrawn(surface, surface.wholeRegion());
            traceSurface("reinterpret", surface, source.psm);
            m_lastCleanColorView = &surface;
            return true;
        }
    }
    // Whole CT32 pages at the surface's own scale: GPU page copies between
    // them keep an upscaled target's detail, where a resolve would bring it
    // down to native and stall for the readback.
    auto nativePages = [&surface](const GsSurface &s) {
        return s.psm == GS_PSM_CT32 && s.scale == surface.scale && (s.base & 31u) == 0u &&
               s.width == s.bufferWidth * 64u && s.height % 32u == 0u &&
               s.pages.count() == s.bufferWidth * (s.height / 32u);
    };
    if (!surfaces.empty() && nativePages(surface) &&
        std::all_of(surfaces.begin(), surfaces.end(), [&](const GsSurface *s) {
            return nativePages(*s) && !s->undefined;
        })) {
        if (!importColorPages(surface, surfaces, error, commands))
            return false;
        m_lastCleanColorView = &surface;
        return true;
    }
    std::vector<ResolveItem> resolveList;
    resolveList.reserve(surfaces.size());
    for (GsSurface *other : surfaces) {
        if (!other->gpuDirty.empty())
            resolveList.push_back({other, other->gpuDirty, {}, false, false});
    }
    if (!resolveItems(resolveList, ResolveCaller::ColorView, error))
        return false;
    for (auto *other : surfaces) {
        surface.needsUpload.merge(regionForPages(surface, other->pages));
    }
    m_lastCleanColorView = &surface;
    return true;
}

bool GsTargetCache::importColorPages(GsSurface &surface,
                                     const std::vector<GsSurface *> &sources,
                                     std::string &error,
                                     SDL_GPUCommandBuffer *commands) {
    m_lastCleanColorView = nullptr;
    GsPageSet gpuPages = surface.ownedPages;
    for (auto *source : sources)
        gpuPages |= source->ownedPages;

    // Import CPU pages around the GPU-owned pages, then fill those holes with
    // GPU copies. A bounding upload would silently overwrite resident data.
    for (uint32_t row = 0u; row < surface.height / 32u; ++row) {
        for (uint32_t column = 0u; column < surface.bufferWidth; ++column) {
            const uint32_t page = ((surface.base >> 5u) + row * surface.bufferWidth + column) % kGsPageCount;
            if (gpuPages.test(page)) continue;
            GsRegion region{column * 64u, row * 32u, (column + 1u) * 64u, (row + 1u) * 32u};
            region.x0 = std::max(region.x0, surface.needsUpload.x0);
            region.y0 = std::max(region.y0, surface.needsUpload.y0);
            region.x1 = std::min(region.x1, surface.needsUpload.x1);
            region.y1 = std::min(region.y1, surface.needsUpload.y1);
            addCpuPatch(surface, region);
        }
    }

    auto fail = [&](const char *operation) {
        error = std::string(operation) + "(target page import): " + SDL_GetError();
        return false;
    };
    const bool ownsCommands = commands == nullptr;
    if (ownsCommands) {
        if (!flushBeforeStandalone(error))
            return false;
        commands = SDL_AcquireGPUCommandBuffer(m_device.handle());
        if (!commands) return fail("SDL_AcquireGPUCommandBuffer");
    }

    std::vector<GsSurface *> patchSurfaces;
    patchSurfaces.reserve(sources.size() + 1u);
    patchSurfaces.push_back(&surface);
    for (auto *source : sources)
        patchSurfaces.push_back(source);
    if (!recordUploadPlan(patchSurfaces, commands, false, error)) {
        if (ownsCommands)
            SDL_CancelGPUCommandBuffer(commands);
        return false;
    }

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        if (ownsCommands)
            SDL_CancelGPUCommandBuffer(commands);
        return fail("SDL_BeginGPUCopyPass");
    }
    const GsPageSet lowWord(~0ull);
    const uint32_t scale = std::max(surface.scale, 1u);
    for (auto *source : sources) {
        GsPageSet remaining = source->ownedPages & surface.pages;
        for (uint32_t first = 0u; first < kGsPageCount; first += 64u) {
            for (;;) {
                const uint64_t word = ((remaining >> first) & lowWord).to_ullong();
                if (word == 0u)
                    break;
                const uint32_t page = first + static_cast<uint32_t>(std::countr_zero(word));
                const uint32_t srcPage = (page + kGsPageCount - (source->base >> 5u)) % kGsPageCount;
                const uint32_t dstPage = (page + kGsPageCount - (surface.base >> 5u)) % kGsPageCount;
                const uint32_t srcCol = srcPage % source->bufferWidth;
                const uint32_t dstCol = dstPage % surface.bufferWidth;
                uint32_t run = 1u;
                while ((page + run) < kGsPageCount && remaining.test(page + run) &&
                       (srcPage + run) < kGsPageCount && (dstPage + run) < kGsPageCount &&
                       (srcCol + run) < source->bufferWidth &&
                       (dstCol + run) < surface.bufferWidth) {
                    ++run;
                }
                for (uint32_t r = 0u; r < run; ++r)
                    remaining.reset(page + r);
                SDL_GPUTextureLocation from{};
                from.texture = source->texture;
                from.x = srcCol * 64u * scale;
                from.y = (srcPage / source->bufferWidth) * 32u * scale;
                SDL_GPUTextureLocation to{};
                to.texture = surface.texture;
                to.x = dstCol * 64u * scale;
                to.y = (dstPage / surface.bufferWidth) * 32u * scale;
                SDL_CopyGPUTextureToTexture(copy, &from, &to, 64u * run * scale, 32u * scale, 1u, false);
            }
        }
    }
    SDL_EndGPUCopyPass(copy);
    if (ownsCommands && !SDL_SubmitGPUCommandBuffer(commands)) return fail("SDL_SubmitGPUCommandBuffer");
    for (auto *source : sources) {
        const GsPageSet shared = source->ownedPages & surface.pages;
        surface.ownedPages |= shared;
        surface.gpuDirty.merge(regionForPages(surface, shared));
        source->ownedPages &= ~shared;
        if (source->ownedPages.none()) {
            source->gpuDirty.clear();
        } else {
            const auto remaining = regionForPages(*source, source->ownedPages);
            source->gpuDirty.x0 = std::max(source->gpuDirty.x0, remaining.x0);
            source->gpuDirty.y0 = std::max(source->gpuDirty.y0, remaining.y0);
            source->gpuDirty.x1 = std::min(source->gpuDirty.x1, remaining.x1);
            source->gpuDirty.y1 = std::min(source->gpuDirty.y1, remaining.y1);
        }
        traceSurface("page-import", surface, shared.count());
    }
    surface.needsUpload.clear();
    surface.undefined = false;
    return true;
}

bool GsTargetCache::download(GsSurface &surface,
                             std::vector<uint8_t> &out,
                             std::string &error) {
    if (!applyCpuPatches(surface, error))
        return false;
    return m_device.downloadTexture(surface.texture, surface.width * surface.scale,
                                    surface.height * surface.scale, out, error);
}

// Reads one region of a surface back at GS resolution, as tightly packed RGBA8
// rows of region.width() pixels.
//
// At scale 1 the region comes straight out of the surface. Above it, the region
// is point-sampled down through a staging texture first, because local memory
// has nowhere to put the extra samples.
bool GsTargetCache::downloadScaled(GsSurface &surface,
                                   const GsRegion &region,
                                   std::vector<uint8_t> &out,
                                   std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    if (!device || !surface.texture || region.empty()) {
        error = "render target has no texture to resolve";
        return false;
    }

    const uint32_t width = region.width();
    const uint32_t height = region.height();
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    out.resize(bytes);

    SDL_GPUTexture *native = surface.texture;
    uint32_t sourceX = region.x0;
    uint32_t sourceY = region.y0;

    if (surface.scale != 1u) {
        if (!ensureStagingTexture(m_resolveStaging, m_resolveStagingWidth, m_resolveStagingHeight,
                                  width, height, "resolve staging", error))
            return false;
        native = m_resolveStaging;
        sourceX = 0u;
        sourceY = 0u;
    }

    if (!ensureDownloadBuffer(bytes, error))
        return false;

    if (!flushBeforeStandalone(error))
        return false;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(resolve): ") + SDL_GetError();
        return false;
    }

    if (surface.scale != 1u) {
        SDL_GPUBlitInfo blit{};
        blit.source.texture = surface.texture;
        blit.source.x = region.x0 * surface.scale;
        blit.source.y = region.y0 * surface.scale;
        blit.source.w = width * surface.scale;
        blit.source.h = height * surface.scale;
        blit.destination.texture = m_resolveStaging;
        blit.destination.w = width;
        blit.destination.h = height;
        blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
    }

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(resolve): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    SDL_GPUTextureRegion source{};
    source.texture = native;
    source.x = sourceX;
    source.y = sourceY;
    source.w = width;
    source.h = height;
    source.d = 1u;
    SDL_GPUTextureTransferInfo destination{};
    destination.transfer_buffer = m_download;
    destination.pixels_per_row = width;
    destination.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(copy, &source, &destination);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence) {
        error = std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(resolve): ") + SDL_GetError();
        return false;
    }
    SDL_GPUFence *fences[] = {fence};
    ++m_stats.resolveFenceWaits;
    const bool waited = SDL_WaitForGPUFences(device, true, fences, 1u);
    SDL_ReleaseGPUFence(device, fence);
    if (!waited) {
        error = std::string("SDL_WaitForGPUFences(resolve): ") + SDL_GetError();
        return false;
    }

    void *mapped = SDL_MapGPUTransferBuffer(device, m_download, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(resolve): ") + SDL_GetError();
        return false;
    }
    std::memcpy(out.data(), mapped, bytes);
    SDL_UnmapGPUTransferBuffer(device, m_download);
    return true;
}

// Writes one region of GS-resolution pixels into a surface, point-expanding it
// when the surface is scaled.
bool GsTargetCache::recordUploadPlan(const std::vector<GsSurface *> &surfaces,
                                     SDL_GPUCommandBuffer *commands,
                                     bool includeNeedsUpload,
                                     std::string &error) {
    if (surfaces.empty() || !commands)
        return true;

    std::vector<GsSurface *> unique;
    unique.reserve(surfaces.size());
    for (GsSurface *surface : surfaces) {
        if (!surface || surface->depth || !surface->texture)
            continue;
        if (std::find(unique.begin(), unique.end(), surface) == unique.end())
            unique.push_back(surface);
    }
    for (GsSurface *surface : surfaces) {
        if (surface && surface->depth && includeNeedsUpload)
            surface->needsUpload.clear();
    }
    if (unique.empty())
        return true;

    struct PlannedUpload {
        GsSurface *surface = nullptr;
        GsRegion region{};
        uint32_t psm = GS_PSM_CT32;
        uint32_t scale = 1u;
        uint32_t offset = 0u;
        uint32_t stagingY = 0u;
        uint32_t uploadW = 0u;
        uint32_t uploadH = 0u;
        bool staged = false;
        bool isCpuPatch = false;
    };

    std::vector<GsSurface *> foldedWholeCt32;
    std::vector<PlannedUpload> plan;
    uint32_t stagingWidth = 0u;
    uint32_t stagingHeight = 0u;

    for (GsSurface *surface : unique) {
        const uint32_t scale = std::max(surface->scale, 1u);
        bool clearNeedsUploadHere = false;
        if (includeNeedsUpload && !surface->needsUpload.empty()) {
            const GsRegion region = surface->needsUpload;
            if (surface->psm == GS_PSM_CT32 &&
                (surface->base & 31u) == 0u && surface->width == surface->bufferWidth * 64u &&
                surface->ownedPages.any()) {
                for (uint32_t row = 0u; row < (surface->height + 31u) / 32u; ++row) {
                    for (uint32_t column = 0u; column < surface->bufferWidth; ++column) {
                        const uint32_t page =
                            ((surface->base >> 5u) + row * surface->bufferWidth + column) % kGsPageCount;
                        if (surface->ownedPages.test(page)) continue;
                        addCpuPatch(*surface, {std::max(column * 64u, region.x0),
                                               std::max(row * 32u, region.y0),
                                               std::min((column + 1u) * 64u, region.x1),
                                               std::min((row + 1u) * 32u, region.y1)});
                    }
                }
                clearNeedsUploadHere = true;
                foldedWholeCt32.push_back(surface);
            }
        }

        uint64_t surfacePatchPixels = 0u;
        for (const GsRegion &region : surface->cpuPatches)
            surfacePatchPixels += uint64_t(region.width()) * region.height();
        const bool stageSurfacePatches = scale > 1u && surfacePatchPixels >= 2048u;

        for (const GsRegion &region : surface->cpuPatches) {
            if (region.empty())
                continue;
            const uint32_t w = region.width();
            const uint32_t h = region.height();
            const bool canStage = stageSurfacePatches && w <= 4096u && stagingHeight + h <= 4096u;
            PlannedUpload item{};
            item.surface = surface;
            item.region = region;
            item.psm = GS_PSM_CT32;
            item.scale = scale;
            item.staged = canStage;
            item.isCpuPatch = true;
            if (canStage) {
                item.stagingY = stagingHeight;
                item.uploadW = w;
                item.uploadH = h;
                stagingWidth = std::max(stagingWidth, w);
                stagingHeight += h;
            } else {
                item.uploadW = w * scale;
                item.uploadH = h * scale;
            }
            plan.push_back(item);
        }

        if (includeNeedsUpload && !clearNeedsUploadHere && !surface->needsUpload.empty()) {
            const GsRegion region = surface->needsUpload;
            const uint32_t w = region.width();
            const uint32_t h = region.height();
            const bool canStage = scale > 1u && w <= 4096u && stagingHeight + h <= 4096u;
            PlannedUpload item{};
            item.surface = surface;
            item.region = region;
            item.psm = surface->psm;
            item.scale = scale;
            item.staged = canStage;
            item.isCpuPatch = false;
            if (canStage) {
                item.stagingY = stagingHeight;
                item.uploadW = w;
                item.uploadH = h;
                stagingWidth = std::max(stagingWidth, w);
                stagingHeight += h;
            } else {
                item.uploadW = w * scale;
                item.uploadH = h * scale;
            }
            plan.push_back(item);
        }
    }

    if (plan.empty()) {
        for (GsSurface *surface : foldedWholeCt32) {
            surface->needsUpload.clear();
            surface->undefined = false;
        }
        return true;
    }

    size_t totalBytes = 0u;
    for (PlannedUpload &item : plan) {
        item.offset = static_cast<uint32_t>(totalBytes);
        const size_t bytes = size_t(item.uploadW) * item.uploadH * 4u;
        totalBytes += (bytes + 255u) & ~size_t(255u);
    }

    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (stagingHeight > 0u &&
        !ensureStagingTexture(m_refreshStaging, m_refreshStagingWidth, m_refreshStagingHeight,
                              stagingWidth, stagingHeight, "refresh staging", error))
        return false;
    if (!ensureUploadBuffer(totalBytes, error))
        return false;
    const uint32_t alignedTotal = static_cast<uint32_t>((totalBytes + 255u) & ~size_t(255u));
    if (m_uploadCursor + alignedTotal > m_uploadCapacity)
        m_uploadCursor = 0u;
    const uint32_t baseOffset = m_uploadCursor;
    const bool cycle = (baseOffset == 0u);

    auto fail = [&](const char *operation) {
        error = std::string(operation) + "(target upload): " + SDL_GetError();
        return false;
    };

    auto *mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(device, m_upload, cycle));
    if (!mapped)
        return fail("SDL_MapGPUTransferBuffer");

    auto readNativeRow = [&](const GsSurface &surface, uint32_t psm, uint32_t x0, uint32_t y,
                             uint32_t width, uint8_t *dst) {
        if (psm == GS_PSM_CT32) {
            GSMem::ReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth, x0, y, width, dst);
            return;
        }
        if (psm == GS_PSM_CT24) {
            m_patchRow.resize(width);
            auto *tmp = reinterpret_cast<uint8_t *>(m_patchRow.data());
            GSMem::ReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth, x0, y, width, tmp);
            for (uint32_t x = 0u; x < width; ++x)
                tmp[x * 4u + 3u] = 0u;
            std::memcpy(dst, tmp, size_t(width) * 4u);
            return;
        }
        m_patchRow.resize(width);
        auto *tmp = reinterpret_cast<uint8_t *>(m_patchRow.data());
        for (uint32_t x = 0u; x < width; ++x) {
            const uint32_t value =
                m_vram.read(psm, surface.base, surface.bufferWidth, x0 + x, y);
            unpackPsmToColor(psm, value, tmp + x * 4u);
        }
        std::memcpy(dst, tmp, size_t(width) * 4u);
    };

    for (const PlannedUpload &item : plan) {
        const GsSurface &surface = *item.surface;
        const GsRegion &region = item.region;
        const uint32_t width = region.width();
        uint8_t *baseOut = mapped + baseOffset + item.offset;
        if (item.staged || item.scale == 1u) {
            for (uint32_t y = region.y0; y < region.y1; ++y) {
                uint8_t *row = baseOut + size_t(y - region.y0) * width * 4u;
                readNativeRow(surface, item.psm, region.x0, y, width, row);
            }
        } else {
            const uint32_t scale = item.scale;
            m_patchRow.resize(width);
            m_patchWide.resize(size_t(width) * scale);
            for (uint32_t y = region.y0; y < region.y1; ++y) {
                auto *row1x = reinterpret_cast<uint8_t *>(m_patchRow.data());
                if (item.psm == GS_PSM_CT32) {
                    GSMem::ReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth,
                                       region.x0, y, width, row1x);
                } else if (item.psm == GS_PSM_CT24) {
                    GSMem::ReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth,
                                       region.x0, y, width, row1x);
                    for (uint32_t x = 0u; x < width; ++x)
                        row1x[x * 4u + 3u] = 0u;
                } else {
                    for (uint32_t x = 0u; x < width; ++x) {
                        const uint32_t value =
                            m_vram.read(item.psm, surface.base, surface.bufferWidth, region.x0 + x, y);
                        unpackPsmToColor(item.psm, value, row1x + x * 4u);
                    }
                }
                for (uint32_t x = 0u; x < width; ++x)
                    for (uint32_t sx = 0u; sx < scale; ++sx)
                        m_patchWide[size_t(x) * scale + sx] = m_patchRow[x];
                uint8_t *out = baseOut + size_t(y - region.y0) * scale * width * scale * 4u;
                for (uint32_t sy = 0u; sy < scale; ++sy)
                    std::memcpy(out + size_t(sy) * width * scale * 4u,
                                m_patchWide.data(), size_t(width) * scale * 4u);
            }
        }
    }
    SDL_UnmapGPUTransferBuffer(device, m_upload);

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy)
        return fail("SDL_BeginGPUCopyPass");
    for (const PlannedUpload &item : plan) {
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = m_upload;
        source.offset = baseOffset + item.offset;
        source.pixels_per_row = item.uploadW;
        source.rows_per_layer = item.uploadH;
        SDL_GPUTextureRegion destination{};
        if (item.staged) {
            destination.texture = m_refreshStaging;
            destination.x = 0u;
            destination.y = item.stagingY;
        } else {
            destination.texture = item.surface->texture;
            destination.x = item.region.x0 * item.scale;
            destination.y = item.region.y0 * item.scale;
        }
        destination.w = item.uploadW;
        destination.h = item.uploadH;
        destination.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &destination, false);
    }
    SDL_EndGPUCopyPass(copy);
    m_uploadCursor = baseOffset + alignedTotal;

    for (const PlannedUpload &item : plan) {
        if (!item.staged)
            continue;
        SDL_GPUBlitInfo blit{};
        blit.source.texture = m_refreshStaging;
        blit.source.x = 0u;
        blit.source.y = item.stagingY;
        blit.source.w = item.region.width();
        blit.source.h = item.region.height();
        blit.destination.texture = item.surface->texture;
        blit.destination.x = item.region.x0 * item.scale;
        blit.destination.y = item.region.y0 * item.scale;
        blit.destination.w = item.region.width() * item.scale;
        blit.destination.h = item.region.height() * item.scale;
        blit.load_op = SDL_GPU_LOADOP_LOAD;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
    }

    for (GsSurface *surface : unique) {
        uint64_t patchPixels = 0u;
        for (const GsRegion &r : surface->cpuPatches)
            patchPixels += uint64_t(r.width()) * r.height();
        if (patchPixels != 0u) {
            traceSurface("cpu-patch", *surface, patchPixels);
            surface->cpuPatches.clear();
            ++m_stats.colorRefreshes;
            m_stats.refreshedPixels += patchPixels;
        }
        if (includeNeedsUpload && !surface->needsUpload.empty()) {
            const uint64_t refreshPixels =
                uint64_t(surface->needsUpload.width()) * surface->needsUpload.height();
            if (std::find(foldedWholeCt32.begin(), foldedWholeCt32.end(), surface) == foldedWholeCt32.end()) {
                traceSurface("refresh", *surface, refreshPixels);
                ++m_stats.colorRefreshes;
                m_stats.refreshedPixels += refreshPixels;
            }
            surface->needsUpload.clear();
            surface->undefined = false;
        }
    }
    return true;
}

bool GsTargetCache::recordRefreshes(const std::vector<GsSurface *> &surfaces,
                                    SDL_GPUCommandBuffer *commands,
                                    std::string &error) {
    bool anyWork = false;
    for (GsSurface *surface : surfaces) {
        if (surface && (!surface->cpuPatches.empty() || !surface->needsUpload.empty())) {
            anyWork = true;
            break;
        }
    }
    if (!anyWork)
        return true;

    ScopedStatsTimer timer(m_stats.refreshNanos, m_timingEnabled);
    if (commands)
        return recordUploadPlan(surfaces, commands, true, error);

    // Quick check if plan actually uploads anything (e.g., depth-only needsUpload).
    bool needsGpu = false;
    for (GsSurface *surface : surfaces) {
        if (!surface)
            continue;
        if (surface->depth) {
            surface->needsUpload.clear();
            continue;
        }
        if (!surface->cpuPatches.empty() || !surface->needsUpload.empty()) {
            needsGpu = true;
            break;
        }
    }
    if (!needsGpu)
        return true;

    SDL_GPUDevice *device = m_device.handle();
    if (!device) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (!flushBeforeStandalone(error))
        return false;
    SDL_GPUCommandBuffer *owned = SDL_AcquireGPUCommandBuffer(device);
    if (!owned) {
        error = std::string("SDL_AcquireGPUCommandBuffer(refresh): ") + SDL_GetError();
        return false;
    }
    if (!recordUploadPlan(surfaces, owned, true, error)) {
        SDL_CancelGPUCommandBuffer(owned);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(owned)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(refresh): ") + SDL_GetError();
        return false;
    }
    ++m_stats.refreshSubmits;
    return true;
}

// Writes one region of GS-resolution pixels into a surface, point-expanding it
// when the surface is scaled.
bool GsTargetCache::applyCpuPatches(GsSurface &surface, std::string &error) {
    if (surface.cpuPatches.empty()) return true;
    ScopedStatsTimer timer(m_stats.refreshNanos, m_timingEnabled);
    if (!flushBeforeStandalone(error))
        return false;
    SDL_GPUDevice *device = m_device.handle();
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(target CPU patches): ") + SDL_GetError();
        return false;
    }
    std::vector<GsSurface *> one{&surface};
    if (!recordUploadPlan(one, commands, false, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(target CPU patches): ") + SDL_GetError();
        return false;
    }
    ++m_stats.refreshSubmits;
    return true;
}

} // namespace dq8::gfx
