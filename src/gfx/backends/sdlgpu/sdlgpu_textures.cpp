#include "gfx/backends/sdlgpu/sdlgpu_textures.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace GSMem {
void ReadRowCT16(uint8_t *data, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
                 uint32_t count, uint8_t *dst);
void ReadRowCT16S(uint8_t *data, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
                  uint32_t count, uint8_t *dst);
void ReadRowP4(uint8_t *data, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
               uint32_t count, uint8_t *dst);
}

namespace dq8::gfx {

namespace {

struct ScopedTexTimer {
    uint64_t &sink;
    bool enabled;
    std::chrono::steady_clock::time_point start;
    ScopedTexTimer(uint64_t &target, bool active)
        : sink(target), enabled(active),
          start(active ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
    ~ScopedTexTimer() {
        if (!enabled)
            return;
        sink += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
    }
};

// Beyond this the cache is cleared wholesale rather than evicting cleverly.
// A GS scene addresses far fewer distinct textures than this; the cap exists
// so a pathological stream cannot exhaust GPU memory.
constexpr size_t kMaxEntries = 2048u;

uint32_t rgba5551To8888(uint32_t value) {
    const uint32_t r = (value & 0x1fu) << 3u;
    const uint32_t g = ((value >> 5u) & 0x1fu) << 3u;
    const uint32_t b = ((value >> 10u) & 0x1fu) << 3u;
    const uint32_t a = ((value >> 15u) & 0x01u) << 7u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

struct TexaState {
    uint8_t ta0 = 0u;
    bool aem = false;
    uint8_t ta1 = 0u;
};

TexaState unpackTexa(uint32_t packed) {
    return {static_cast<uint8_t>(packed & 0xffu),
            ((packed >> 8u) & 0x1u) != 0u,
            static_cast<uint8_t>((packed >> 16u) & 0xffu)};
}

// TEXA supplies the alpha a format has no room for: CT24 has none at all, and
// CT16's single bit selects between TA0 and TA1. AEM additionally forces alpha
// to zero when RGB is black, which is how a colour-keyed texture is done.
uint32_t applyTexa(const TexaState &texa, uint32_t psm, uint32_t texel) {
    if ((psm & 0x3fu) == GS_PSM_CT32)
        return texel;

    const bool rgbZero = (texel & 0x00ffffffu) == 0u;
    uint8_t alpha = static_cast<uint8_t>((texel >> 24u) & 0xffu);
    switch (psm & 0x3fu) {
    case GS_PSM_CT24:
        alpha = (texa.aem && rgbZero) ? 0u : texa.ta0;
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        if ((alpha & 0x80u) != 0u)
            alpha = texa.ta1;
        else
            alpha = (texa.aem && rgbZero) ? 0u : texa.ta0;
        break;
    default:
        break;
    }
    return (texel & 0x00ffffffu) | (static_cast<uint32_t>(alpha) << 24u);
}

// CSM1 swaps address bits 3 and 4 of the palette index; a 16-bit CLUT exposes
// a ninth bit through CSA[4].
uint32_t swizzleClutIndexCsm1(uint32_t index) {
    return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
}

uint32_t resolveClutIndex(uint32_t index, uint32_t cpsm, uint32_t csm, uint32_t csa,
                          uint32_t sourcePsm) {
    const bool fourBitSource = (sourcePsm & 0x3fu) == GS_PSM_T4 ||
                               (sourcePsm & 0x3fu) == GS_PSM_T4HH ||
                               (sourcePsm & 0x3fu) == GS_PSM_T4HL;
    // CSM2 addresses the palette directly through TEXCLUT, and CSA must be
    // zero there, so it does not offset anything.
    if (csm != 0u)
        return fourBitSource ? (index & 0x0fu) : index;

    const bool sixteenBitClut = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBitClut ? 0x1fu : 0x0fu;
    const uint32_t indexMask = sixteenBitClut ? 0x1ffu : 0x0ffu;
    const uint32_t base = (csa & csaMask) << 4u;

    uint32_t resolved = index;
    switch (sourcePsm & 0x3fu) {
    case GS_PSM_T4:
    case GS_PSM_T4HH:
    case GS_PSM_T4HL:
        resolved = base + (index & 0x0fu);
        break;
    case GS_PSM_T8:
    case GS_PSM_T8H:
        resolved = base + index;
        break;
    default:
        return index;
    }
    return swizzleClutIndexCsm1(resolved & indexMask);
}

// Writes an expanded texture as a PPM next to a one-line description, when
// DQ8_GFX_DUMP_TEXTURES names a directory. Expansion is where PSM, CLUT and
// TEXA all meet, so "is the texture wrong or is the shader wrong" is the first
// question every texturing bug asks.
void dumpTexture(const GsTextureKey &key,
                 const GsTextureIdentity &identity,
                 const std::vector<uint8_t> &rgba,
                 uint64_t index) {
    const char *directory = std::getenv("DQ8_GFX_DUMP_TEXTURES");
    if (!directory || *directory == '\0')
        return;

    // Named by identity, not by address: that is the name a replacement pack
    // would use, so a dump doubles as the pack's index.
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%016llx_%016llx_%ux%u_psm%02x.ppm", directory,
                  static_cast<unsigned long long>(identity.texels),
                  static_cast<unsigned long long>(identity.clut), key.width, key.height,
                  key.psm);
    std::FILE *file = std::fopen(path, "wb");
    if (!file)
        return;
    std::fprintf(file, "P6\n%u %u\n255\n", key.width, key.height);
    for (size_t i = 0u; i + 3u < rgba.size(); i += 4u)
        std::fwrite(rgba.data() + i, 1u, 3u, file);
    std::fclose(file);

    uint64_t opaque = 0u;
    uint64_t nonBlack = 0u;
    for (size_t i = 0u; i + 3u < rgba.size(); i += 4u) {
        if (rgba[i] != 0u || rgba[i + 1u] != 0u || rgba[i + 2u] != 0u)
            ++nonBlack;
        if (rgba[i + 3u] != 0u)
            ++opaque;
    }
    std::fprintf(stderr,
                 "[texture %llu] id=%016llx/%016llx tbp0=%04x psm=%02x %ux%u cbp=%04x "
                 "cpsm=%02x csa=%u non-black=%llu alpha>0=%llu\n",
                 static_cast<unsigned long long>(index),
                 static_cast<unsigned long long>(identity.texels),
                 static_cast<unsigned long long>(identity.clut), key.tbp0, key.psm,
                 key.width, key.height, key.cbp, key.cpsm, key.csa,
                 static_cast<unsigned long long>(nonBlack),
                 static_cast<unsigned long long>(opaque));
}

// FNV-1a. Not cryptographic, and does not need to be: a texture pack holds
// thousands of entries, not billions.
constexpr uint64_t kHashSeed = 1469598103934665603ull;

uint64_t hashStep(uint64_t hash, uint64_t value) {
    for (int byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xffull;
        hash *= 1099511628211ull;
    }
    return hash;
}

// The same FNV-1a over a byte string, one machine word at a time. The
// per-pixel hashStep it replaces cost eight multiply-xor rounds per texel,
// which at 512x448 was a third of what expansion cost.
uint64_t hashBytes(uint64_t hash, const uint8_t *data, size_t size) {
    size_t i = 0;
    for (; i + 8u <= size; i += 8u) {
        uint64_t word;
        std::memcpy(&word, data + i, sizeof(word));
        hash = (hash ^ word) * 1099511628211ull;
    }
    for (; i < size; ++i)
        hash = (hash ^ data[i]) * 1099511628211ull;
    return hash;
}

} // namespace

size_t GsTextureKeyHash::operator()(const GsTextureKey &key) const {
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    };
    mix(key.tbp0);
    mix(static_cast<uint64_t>(key.tbw) | (static_cast<uint64_t>(key.psm) << 16u) |
        (static_cast<uint64_t>(key.width) << 24u) |
        (static_cast<uint64_t>(key.height) << 40u));
    mix(key.cbp);
    mix(static_cast<uint64_t>(key.cpsm) | (static_cast<uint64_t>(key.csm) << 8u) |
        (static_cast<uint64_t>(key.csa) << 16u));
    mix(key.texa);
    mix(key.texclut);
    return static_cast<size_t>(hash);
}

size_t GsTextureCache::HashCacheKeyHash::operator()(const HashCacheKey &k) const {
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    };
    mix(static_cast<uint64_t>(k.width) | (static_cast<uint64_t>(k.height) << 16u) |
        (static_cast<uint64_t>(k.psm) << 32u));
    mix(k.texa);
    mix(k.texels);
    mix(k.clut);
    return static_cast<size_t>(hash);
}

namespace {
bool hashCacheEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_DISABLE_HASH_CACHE");
        return value == nullptr || *value == '\0' || std::strcmp(value, "0") == 0;
    }();
    return enabled;
}

bool supportsRawWholeHash(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_T8:
    case GS_PSM_T4:
        return true;
    default:
        return false;
    }
}

void expandIndexedRow4x(const uint8_t *raw, uint32_t count, const uint32_t *clut, uint32_t *dst) {
    uint32_t x = 0u;
    for (; x + 4u <= count; x += 4u) {
        dst[x + 0u] = clut[raw[x + 0u]];
        dst[x + 1u] = clut[raw[x + 1u]];
        dst[x + 2u] = clut[raw[x + 2u]];
        dst[x + 3u] = clut[raw[x + 3u]];
    }
    for (; x < count; ++x)
        dst[x] = clut[raw[x]];
}

// Tile hashes (GsTextureCache::Entry::tiles). A tile is kTileSize texels square
// on the texture's own grid, clipped at the right and bottom edges.
constexpr uint32_t kTileSize = 16u;

uint32_t tilesAcross(uint32_t width) { return (width + kTileSize - 1u) / kTileSize; }

// hashBytes, with each word folded back into the low bits after the multiply.
// A multiply by an odd constant never moves bit 63 of its input anywhere lower,
// so a change in one texel's alpha (bit 63 of its word) cancelled against the
// same change in another row and left the tile hash equal: a stale GPU copy.
// hashBytes itself stays as it is; it hashes whole textures for identity.
uint64_t hashTileBytes(uint64_t hash, const uint8_t *data, size_t size) {
    size_t i = 0;
    for (; i + 8u <= size; i += 8u) {
        uint64_t word;
        std::memcpy(&word, data + i, sizeof(word));
        hash = (hash ^ word) * 1099511628211ull;
        hash ^= hash >> 32u;
    }
    for (; i < size; ++i)
        hash = (hash ^ data[i]) * 1099511628211ull;
    return hash;
}

// Hash of the tile whose top-left texel is (tx, ty), read from `rgba`, which holds
// `rect` (tile-aligned) row by row. The tile must lie inside `rect`.
uint64_t hashTile(const uint8_t *rgba, const GsRegion &rect, uint32_t tx, uint32_t ty) {
    const uint32_t endX = std::min(tx + kTileSize, rect.x1);
    const uint32_t endY = std::min(ty + kTileSize, rect.y1);
    const size_t rowBytes = static_cast<size_t>(endX - tx) * 4u;
    uint64_t hash = kHashSeed;
    for (uint32_t y = ty; y < endY; ++y)
        hash = hashTileBytes(hash, rgba + (static_cast<size_t>(y - rect.y0) * rect.width() + (tx - rect.x0)) * 4u,
                             rowBytes);
    return hash;
}

// Replaces `tiles` with the hashes of a whole texture of `width` x `height`
// held in `rgba`, one row of width texels after another.
void hashWholeTiles(uint32_t width, uint32_t height, const uint8_t *rgba, std::vector<uint64_t> &tiles) {
    const GsRegion whole{0u, 0u, width, height};
    const uint32_t across = tilesAcross(width);
    tiles.assign(static_cast<size_t>(across) * tilesAcross(height), 0u);
    for (uint32_t ty = 0u; ty < height; ty += kTileSize)
        for (uint32_t tx = 0u; tx < width; tx += kTileSize)
            tiles[static_cast<size_t>(ty / kTileSize) * across + tx / kTileSize] =
                hashTile(rgba, whole, tx, ty);
}
} // namespace

GsTextureCache::GsTextureCache(SdlGpuDevice &device, GsVram &vram, GsTargetCache &targets)
    : m_device(device), m_vram(vram), m_targets(targets) {}

GsTextureCache::~GsTextureCache() {
    reset();
}

void GsTextureCache::reset() {
    m_pendingUploads.clear();
    m_pendingUploadSize = 0u;
    m_pendingUploadBytes.clear();
    m_pendingIndex8.clear();
    m_pendingIndex8SourcePages.reset();
    for (auto &vec : m_texelPageEntries)
        vec.clear();
    for (auto &vec : m_clutPageEntries)
        vec.clear();
    m_activeTexelPages.reset();
    m_activeClutPages.reset();
    if (m_device.valid()) {
        for (auto &[key, entry] : m_entries) {
            (void)key;
            if (entry.texture)
                SDL_ReleaseGPUTexture(m_device.handle(), entry.texture);
        }
        for (auto &[hkey, hentry] : m_hashCache) {
            (void)hkey;
            if (hentry.texture)
                SDL_ReleaseGPUTexture(m_device.handle(), hentry.texture);
        }
        if (m_batchUpload)
            SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_batchUpload);
    }
    m_hashCache.clear();
    m_hashCacheBytes = 0u;
    m_seenTexHashes.fill(0u);
    m_seenClock = 0u;
    m_batchUpload = nullptr;
    m_batchUploadCapacity = 0u;
    m_batchUploadCursor = 0u;
    m_entries.clear();
    releaseUploadPool();
}

void GsTextureCache::reservePendingUpload(size_t needed) {
    if (needed > m_pendingUploadBytes.size())
        m_pendingUploadBytes.resize(needed);
}

bool GsTextureCache::noteSeenHash(uint64_t sig) {
    if (sig == 0u)
        sig = 1u;
    const size_t i0 = static_cast<size_t>(sig) & (m_seenTexHashes.size() - 1u);
    const size_t i1 = static_cast<size_t>(sig >> 11u) & (m_seenTexHashes.size() - 1u);
    if (m_seenTexHashes[i0] == sig || m_seenTexHashes[i1] == sig)
        return true;
    m_seenTexHashes[(m_seenClock++ & 1u) ? i0 : i1] = sig;
    return false;
}

void GsTextureCache::storeInHashCache(const GsTextureKey &key, uint64_t texels, uint64_t clut,
                                      SDL_GPUTexture *texture, uint64_t serial,
                                      std::vector<uint64_t> tiles) {
    if (!texture || texels == 0u || !m_device.valid())
        return;
    constexpr size_t kMaxHashCacheEntries = 256u;
    constexpr size_t kMaxHashCacheBytes = 48u * 1024u * 1024u;
    const size_t bytes = static_cast<size_t>(key.width) * key.height * 4u;
    const uint64_t effectiveClut = gsIsIndexedPsm(key.psm) ? clut : 0u;
    const HashCacheKey hkey{key.width, key.height, key.psm, key.texa, texels, effectiveClut};
    if (auto existing = m_hashCache.find(hkey); existing != m_hashCache.end()) {
        if (existing->second.texture != texture)
            SDL_ReleaseGPUTexture(m_device.handle(), existing->second.texture);
        existing->second.texture = texture;
        existing->second.lastUsed = ++m_hashCacheClock;
        existing->second.serial = serial;
        existing->second.tiles = std::move(tiles);
        return;
    }
    while ((m_hashCache.size() >= kMaxHashCacheEntries || m_hashCacheBytes + bytes > kMaxHashCacheBytes) &&
           !m_hashCache.empty()) {
        auto oldest = m_hashCache.begin();
        for (auto it = std::next(m_hashCache.begin()); it != m_hashCache.end(); ++it) {
            if (it->second.lastUsed < oldest->second.lastUsed)
                oldest = it;
        }
        if (oldest->second.texture)
            SDL_ReleaseGPUTexture(m_device.handle(), oldest->second.texture);
        m_hashCacheBytes -= oldest->second.bytes;
        m_hashCache.erase(oldest);
    }
    m_hashCache.emplace(hkey, HashCacheEntry{texture, bytes, ++m_hashCacheClock, serial,
                                             std::move(tiles)});
    m_hashCacheBytes += bytes;
}

SDL_GPUTexture *GsTextureCache::takeFromHashCache(const GsTextureKey &key, uint64_t texels,
                                                  uint64_t clut, uint64_t &serial,
                                                  std::vector<uint64_t> &tiles) {
    if (texels == 0u || m_hashCache.empty())
        return nullptr;
    const uint64_t effectiveClut = gsIsIndexedPsm(key.psm) ? clut : 0u;
    const HashCacheKey hkey{key.width, key.height, key.psm, key.texa, texels, effectiveClut};
    auto it = m_hashCache.find(hkey);
    if (it == m_hashCache.end())
        return nullptr;
    SDL_GPUTexture *texture = it->second.texture;
    serial = it->second.serial;
    tiles = std::move(it->second.tiles);
    m_hashCacheBytes -= it->second.bytes;
    m_hashCache.erase(it);
    ++m_stats.hashCacheHits;
    return texture;
}

uint64_t GsTextureCache::readAndHashRawWhole(const GsTextureKey &key) {
    ScopedTexTimer timer(m_stats.expandNanos, m_timingEnabled);
    const uint32_t width = key.width;
    const uint32_t height = key.height;
    const uint32_t psm = key.psm & 0x3fu;
    const size_t rawBpp = (psm == GS_PSM_CT32 || psm == GS_PSM_Z32)
                              ? 4u
                              : ((psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) ? 2u : 1u);
    const size_t rowBytes = static_cast<size_t>(width) * rawBpp;
    const size_t totalBytes = rowBytes * height;
    if (totalBytes > m_rawTexBuf.size())
        m_rawTexBuf.resize(totalBytes);

    uint8_t *dst = m_rawTexBuf.data();
    if (psm == GS_PSM_CT32 || psm == GS_PSM_Z32) {
        const auto readRow = psm == GS_PSM_Z32 ? GSMem::ReadRowZ32 : GSMem::ReadRowCT32;
        for (uint32_t y = 0u; y < height; ++y)
            readRow(m_vram.data(), key.tbp0, key.tbw, 0u, y, width, dst + static_cast<size_t>(y) * rowBytes);
    } else if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) {
        const auto readRow = psm == GS_PSM_CT16S ? GSMem::ReadRowCT16S : GSMem::ReadRowCT16;
        for (uint32_t y = 0u; y < height; ++y)
            readRow(m_vram.data(), key.tbp0, key.tbw, 0u, y, width, dst + static_cast<size_t>(y) * rowBytes);
    } else if (psm == GS_PSM_T8) {
        for (uint32_t y = 0u; y < height; ++y)
            GSMem::ReadRowP8(m_vram.data(), key.tbp0, key.tbw, 0u, y, width, dst + static_cast<size_t>(y) * rowBytes);
    } else if (psm == GS_PSM_T4) {
        for (uint32_t y = 0u; y < height; ++y)
            GSMem::ReadRowP4(m_vram.data(), key.tbp0, key.tbw, 0u, y, width, dst + static_cast<size_t>(y) * rowBytes);
    }

    uint64_t texelHash = hashStep(hashStep(hashStep(kHashSeed, key.width), key.height), key.psm);
    return hashBytes(texelHash, dst, totalBytes);
}

void GsTextureCache::expandFromRawWhole(const GsTextureKey &key, uint8_t *dstPixels) {
    ScopedTexTimer timer(m_stats.expandNanos, m_timingEnabled);
    const uint32_t width = key.width;
    const uint32_t height = key.height;
    const size_t count = static_cast<size_t>(width) * height;
    const uint32_t psm = key.psm & 0x3fu;
    const uint8_t *src = m_rawTexBuf.data();
    if (psm == GS_PSM_CT32 || psm == GS_PSM_Z32) {
        std::memcpy(dstPixels, src, count * 4u);
        return;
    }
    if (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S) {
        const TexaState texa = unpackTexa(key.texa);
        const auto *raw16 = reinterpret_cast<const uint16_t *>(src);
        auto *dst = reinterpret_cast<uint32_t *>(dstPixels);
        for (size_t i = 0u; i < count; ++i)
            dst[i] = applyTexa(texa, GS_PSM_CT16, rgba5551To8888(raw16[i]));
        return;
    }
    buildPalette(key);
    const uint32_t *clut = m_clutRgba.data();
    auto *dst = reinterpret_cast<uint32_t *>(dstPixels);
    for (uint32_t y = 0u; y < height; ++y) {
        expandIndexedRow4x(src + static_cast<size_t>(y) * width, width, clut,
                           dst + static_cast<size_t>(y) * width);
    }
}

void GsTextureCache::invalidate(const GsPageSet &pages, InvalidationSource source) {
    const GsPageSet texelHits = m_activeTexelPages & pages;
    const GsPageSet clutHits = m_activeClutPages & pages;
    if (texelHits.none() && clutHits.none())
        return;

    ++m_stats.invalidations;
    if (source == InvalidationSource::Draw)
        ++m_stats.invalidationsFromDraw;
    else
        ++m_stats.invalidationsFromHostWrite;

    const GsPageSet lowWord(~0ull);
    for (uint32_t first = 0u; first < kGsPageCount; first += 64u) {
        for (uint64_t word = ((texelHits >> first) & lowWord).to_ullong(); word != 0u; word &= word - 1u) {
            const uint32_t page = first + static_cast<uint32_t>(std::countr_zero(word));
            for (Entry *entry : m_texelPageEntries[page])
                entry->dirtyPages.set(page);
        }
        for (uint64_t word = ((clutHits >> first) & lowWord).to_ullong(); word != 0u; word &= word - 1u) {
            const uint32_t page = first + static_cast<uint32_t>(std::countr_zero(word));
            for (Entry *entry : m_clutPageEntries[page])
                entry->clutDirty = true;
        }
    }
}

void GsTextureCache::markTexelPages(const GsTextureKey &key, GsPageSet &pages) const {
    gsMarkPages(pages, key.tbp0, key.tbw, key.psm, key.width, key.height);
}

void GsTextureCache::markClutPages(const GsTextureKey &key, GsPageSet &pages) const {
    if (!gsIsIndexedPsm(key.psm))
        return;

    // The palette is a separate region and just as invalidatable: a game that
    // animates a CLUT rewrites it every frame while the indices stay put.
    const bool sixteenBitClut = key.cpsm == GS_PSM_CT16 || key.cpsm == GS_PSM_CT16S;
    const uint32_t entries = (key.csm == 0u && sixteenBitClut) ? 512u : 256u;
    const uint32_t clutWidth = (key.texclut & 0xffu) + 16u;
    const uint32_t clutHeight = ((key.texclut >> 16u) & 0xffffu) + (entries + 15u) / 16u;
    gsMarkPages(pages, key.cbp, std::max<uint32_t>(key.texclut & 0xffu, 1u), key.cpsm,
                clutWidth, clutHeight);
}

void GsTextureCache::markSourcePages(const GsTextureKey &key, GsPageSet &pages) const {
    markTexelPages(key, pages);
    markClutPages(key, pages);
}

bool GsTextureCache::evictionImminent() const {
    return m_entries.size() >= kMaxEntries;
}

GsPageSet GsTextureCache::sourcePagesFor(const GSDrawState &state) const {
    // The pages depend on the key alone, so the memo never goes stale.
    const GsTextureKey key = keyFor(state);
    if (!m_lastSourceValid || !(key == m_lastSourceKey)) {
        m_lastSourcePages.reset();
        markSourcePages(key, m_lastSourcePages);
        m_lastSourceKey = key;
        m_lastSourceValid = true;
    }
    return m_lastSourcePages;
}

GsTextureKey GsTextureCache::keyFor(const GSDrawState &state) {
    const GSTex0Reg &tex0 = state.context.tex0;

    GsTextureKey key{};
    key.tbp0 = tex0.tbp0;
    key.tbw = std::max<uint32_t>(tex0.tbw, 1u);
    key.psm = tex0.psm;
    key.width = std::max<uint32_t>(state.textureWidth, 1u);
    key.height = std::max<uint32_t>(state.textureHeight, 1u);
    key.cbp = tex0.cbp;
    key.cpsm = tex0.cpsm;
    key.csm = tex0.csm;
    key.csa = tex0.csa;
    key.texa = static_cast<uint32_t>(state.texa.ta0) |
               (state.texa.aem ? 0x100u : 0u) |
               (static_cast<uint32_t>(state.texa.ta1) << 16u);
    key.texclut = static_cast<uint32_t>(state.texclut.cbw) |
                  (static_cast<uint32_t>(state.texclut.cou) << 8u) |
                  (static_cast<uint32_t>(state.texclut.cov) << 16u);
    return key;
}

SDL_GPUTexture *GsTextureCache::acquire(const GSDrawState &state, std::string &error,
                                        const GsRegion *sampledRegion,
                                        GsRegion *outDeferredDirty) {
    if (outDeferredDirty)
        outDeferredDirty->clear();
    const GsTextureKey key = keyFor(state);

    ++m_stats.lookups;
    if (auto found = m_entries.find(key); found != m_entries.end()) {
        ++m_stats.hits;
        if (found->second.dirtyPages.any()) {
            found->second.dirty.merge(regionForPages(key, found->second.dirtyPages));
            found->second.dirtyPages.reset();
        }
        if (found->second.clutDirty) {
            if (!resolveSource(key, {}, error)) return nullptr;
            refreshClut(key, found->second);
        }
        if (!found->second.dirty.empty() &&
            (!sampledRegion || sampledRegion->empty() || found->second.dirty.intersects(*sampledRegion)) &&
            !update(key, found->second, error, sampledRegion)) {
            return nullptr;
        }
        if (outDeferredDirty)
            *outDeferredDirty = found->second.dirty;
        m_lastSerial = found->second.serial;
        return found->second.texture;
    }

    if (m_entries.size() >= kMaxEntries) {
        reset();
        ++m_stats.evictions;
    }

    Entry entry{};
    if (!build(key, entry, error, sampledRegion))
        return nullptr;
    if (outDeferredDirty)
        *outDeferredDirty = entry.dirty;
    markSourcePages(key, entry.pages);
    markTexelPages(key, entry.texelPages);
    markClutPages(key, entry.clutPages);
    // build() keeps the serial of a texture taken back from the hash cache.
    if (entry.serial == 0u)
        entry.serial = ++m_serialClock;
    m_lastSerial = entry.serial;
    SDL_GPUTexture *texture = entry.texture;
    auto [inserted, ok] = m_entries.emplace(key, std::move(entry));
    if (ok) {
        Entry *ptr = &inserted->second;
        const GsPageSet lowWord(~0ull);
        for (uint32_t first = 0u; first < kGsPageCount; first += 64u) {
            for (uint64_t word = ((ptr->texelPages >> first) & lowWord).to_ullong(); word != 0u; word &= word - 1u) {
                const uint32_t page = first + static_cast<uint32_t>(std::countr_zero(word));
                m_texelPageEntries[page].push_back(ptr);
            }
            for (uint64_t word = ((ptr->clutPages >> first) & lowWord).to_ullong(); word != 0u; word &= word - 1u) {
                const uint32_t page = first + static_cast<uint32_t>(std::countr_zero(word));
                m_clutPageEntries[page].push_back(ptr);
            }
        }
        m_activeTexelPages |= ptr->texelPages;
        m_activeClutPages |= ptr->clutPages;
    }
    return texture;
}

// Expands one texel rectangle into m_staging as tightly packed RGBA8 rows of
// region.width() pixels, and returns the hash of the raw texels it read.
//
// Three fast paths carry everything DQ8 draws during boot: CT32/Z32 store
// straight into staging (the raw word is the RGBA byte sequence), P8 resolves
// the palette once and indexes it per texel, and the P8H/P4H* family reads
// its row through the CT32 layout and shifts the index out of each word. The
// per-pixel path below remains for every other PSM; it is correct for all of
// them and none of them is hot on this game.
void GsTextureCache::buildPalette(const GsTextureKey &key) {
    const TexaState texa = unpackTexa(key.texa);
    const uint32_t clutWidth = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    const uint32_t clutOriginU = (key.texclut >> 8u) & 0xffu;
    const uint32_t clutOriginV = (key.texclut >> 16u) & 0xffffu;
    const uint32_t psm = key.psm & 0x3fu;
    const bool fourBit = psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    m_clutRgba.resize(fourBit ? 16u : 256u);
    for (uint32_t raw = 0u; raw < m_clutRgba.size(); ++raw) {
        const uint32_t clutIndex = resolveClutIndex(raw, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t clutX = clutOriginU + (clutIndex & 0x0fu);
        const uint32_t clutY = clutOriginV + (clutIndex >> 4u);
        const uint32_t entryValue = m_vram.read(key.cpsm, key.cbp, clutWidth, clutX, clutY);
        uint32_t color = 0u;
        switch (key.cpsm & 0x3fu) {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            color = applyTexa(texa, key.cpsm, rgba5551To8888(entryValue));
            break;
        default:
            color = applyTexa(texa, key.cpsm, entryValue);
            break;
        }
        m_clutRgba[raw] = color;
    }
}

uint64_t GsTextureCache::expand(const GsTextureKey &key, const GsRegion &region, bool computeHash) {
    const size_t bytes = static_cast<size_t>(region.width()) * region.height() * 4u;
    m_staging.resize(bytes);
    return expandInto(key, region, m_staging.data(), computeHash);
}

uint64_t GsTextureCache::expandInto(const GsTextureKey &key, const GsRegion &region,
                                    uint8_t *dstPixels, bool computeHash) {
    ScopedTexTimer timer(m_stats.expandNanos, m_timingEnabled);
    const TexaState texa = unpackTexa(key.texa);
    const bool indexed = gsIsIndexedPsm(key.psm);
    const uint32_t regionWidth = region.width();
    const uint32_t regionHeight = region.height();
    const uint32_t psm = key.psm & 0x3fu;

    uint64_t texelHash = computeHash
        ? hashStep(hashStep(hashStep(kHashSeed, key.width), key.height), key.psm)
        : 0u;

    // The palette resolved to final RGBA once per expand, so the texel loop is
    // a load and a store. A per-pixel swizzled palette read here was the
    // single most expensive thing in the old loop.
    if (indexed)
        buildPalette(key);

    const bool rowIsWords = psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_Z32 ||
                            psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    const bool rowIsHalf = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    m_rawRow.resize(static_cast<size_t>(regionWidth) * (rowIsWords ? 4u : (rowIsHalf ? 2u : 1u)));
    if (computeHash && (psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH))
        m_idxRow.resize(regionWidth);

    auto expandIndexedRow = [](const uint8_t *raw, uint32_t count, const uint32_t *clut, uint32_t *dst) {
        uint32_t x = 0u;
        for (; x + 4u <= count; x += 4u) {
            dst[x + 0u] = clut[raw[x + 0u]];
            dst[x + 1u] = clut[raw[x + 1u]];
            dst[x + 2u] = clut[raw[x + 2u]];
            dst[x + 3u] = clut[raw[x + 3u]];
        }
        for (; x < count; ++x)
            dst[x] = clut[raw[x]];
    };

    for (uint32_t y = region.y0; y < region.y1; ++y) {
        uint8_t *row =
            dstPixels + static_cast<size_t>(y - region.y0) * regionWidth * 4u;
        switch (psm) {
        case GS_PSM_CT32:
        case GS_PSM_Z32: {
            // The raw word is the RGBA byte sequence; TEXA does not apply.
            const auto readRow = psm == GS_PSM_Z32 ? GSMem::ReadRowZ32 : GSMem::ReadRowCT32;
            readRow(m_vram.data(), key.tbp0, key.tbw, region.x0, y, regionWidth, row);
            if (computeHash)
                texelHash = hashBytes(texelHash, row, static_cast<size_t>(regionWidth) * 4u);
            continue;
        }
        case GS_PSM_CT24: {
            uint32_t *words = reinterpret_cast<uint32_t *>(m_rawRow.data());
            GSMem::ReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y,
                               regionWidth, reinterpret_cast<uint8_t *>(words));
            auto *const dst = reinterpret_cast<uint32_t *>(row);
            const uint32_t ta0Word = static_cast<uint32_t>(texa.ta0) << 24u;
            for (uint32_t x = 0u; x < regionWidth; ++x) {
                const uint32_t rgb = words[x] & 0x00ffffffu;
                words[x] = rgb;
                dst[x] = rgb | ((texa.aem && rgb == 0u) ? 0u : ta0Word);
            }
            if (computeHash)
                texelHash = hashBytes(texelHash, reinterpret_cast<const uint8_t *>(words),
                                      static_cast<size_t>(regionWidth) * 4u);
            continue;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S: {
            const auto readRow = psm == GS_PSM_CT16S ? GSMem::ReadRowCT16S : GSMem::ReadRowCT16;
            readRow(m_vram.data(), key.tbp0, key.tbw, region.x0, y, regionWidth, m_rawRow.data());
            if (computeHash)
                texelHash = hashBytes(texelHash, m_rawRow.data(), static_cast<size_t>(regionWidth) * 2u);
            const auto *const raw16 = reinterpret_cast<const uint16_t *>(m_rawRow.data());
            auto *const dst = reinterpret_cast<uint32_t *>(row);
            for (uint32_t x = 0u; x < regionWidth; ++x)
                dst[x] = applyTexa(texa, GS_PSM_CT16, rgba5551To8888(raw16[x]));
            continue;
        }
        case GS_PSM_T8: {
            uint8_t *raw = m_rawRow.data();
            GSMem::ReadRowP8(m_vram.data(), key.tbp0, key.tbw, region.x0, y,
                             regionWidth, raw);
            if (computeHash)
                texelHash = hashBytes(texelHash, raw, regionWidth);
            expandIndexedRow(raw, regionWidth, m_clutRgba.data(), reinterpret_cast<uint32_t *>(row));
            continue;
        }
        case GS_PSM_T4: {
            uint8_t *raw = m_rawRow.data();
            GSMem::ReadRowP4(m_vram.data(), key.tbp0, key.tbw, region.x0, y,
                             regionWidth, raw);
            if (computeHash)
                texelHash = hashBytes(texelHash, raw, regionWidth);
            expandIndexedRow(raw, regionWidth, m_clutRgba.data(), reinterpret_cast<uint32_t *>(row));
            continue;
        }
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH: {
            // Indices ride in a 32-bit layout: read the row as CT32 words and
            // shift each index out. All the index bits are inside the pixel's
            // own word, so the +3-byte read offset the per-pixel path uses is
            // not needed here.
            uint32_t *words = reinterpret_cast<uint32_t *>(m_rawRow.data());
            uint8_t *raw = m_idxRow.data();
            GSMem::ReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y,
                               regionWidth, reinterpret_cast<uint8_t *>(words));
            const uint32_t shift = psm == GS_PSM_T4HH ? 28u : 24u;
            const uint32_t mask = psm == GS_PSM_T8H ? 0xffu : 0x0fu;
            if (computeHash) {
                for (uint32_t x = 0u; x < regionWidth; ++x)
                    raw[x] = static_cast<uint8_t>((words[x] >> shift) & mask);
                if (psm == GS_PSM_T8H) {
                    texelHash = hashBytes(texelHash, raw, regionWidth);
                } else {
                    // Two nibbles per byte, low first, so the packed stream stays
                    // the hash input.
                    const uint32_t pairs = (regionWidth + 1u) / 2u;
                    for (uint32_t p = 0u; p < pairs; ++p)
                        raw[p] = static_cast<uint8_t>(raw[p * 2u] |
                                                      ((p * 2u + 1u < regionWidth
                                                            ? raw[p * 2u + 1u]
                                                            : 0u)
                                                       << 4u));
                    texelHash = hashBytes(texelHash, raw, pairs);
                }
            }
            const uint32_t *const clut = m_clutRgba.data();
            auto *const dst = reinterpret_cast<uint32_t *>(row);
            for (uint32_t x = 0u; x < regionWidth; ++x)
                dst[x] = clut[(words[x] >> shift) & mask];
            continue;
        }
        default:
            break;
        }

        // Formats with no fast path: one swizzled read and one hash word per
        // pixel, exactly as before.
        for (uint32_t x = region.x0; x < region.x1; ++x) {
            const uint32_t raw = m_vram.read(key.psm, key.tbp0, key.tbw, x, y);
            if (computeHash)
                texelHash = hashStep(texelHash, raw);
            uint32_t color = 0u;

            if (indexed) {
                color = m_clutRgba[raw & (m_clutRgba.size() - 1u)];
            } else {
                switch (psm) {
                case GS_PSM_CT16:
                case GS_PSM_CT16S:
                case GS_PSM_Z16:
                case GS_PSM_Z16S:
                    color = applyTexa(texa, GS_PSM_CT16, rgba5551To8888(raw));
                    break;
                default:
                    color = applyTexa(texa, key.psm, raw);
                    break;
                }
            }

            const size_t offset = static_cast<size_t>(x - region.x0) * 4u;
            row[offset] = static_cast<uint8_t>(color);
            row[offset + 1u] = static_cast<uint8_t>(color >> 8u);
            row[offset + 2u] = static_cast<uint8_t>(color >> 16u);
            row[offset + 3u] = static_cast<uint8_t>(color >> 24u);
        }
    }
    return texelHash;
}

// Which texels of a texture a set of local-memory pages covers. Same geometry
// as GsTargetCache::regionForPages, applied to a texture's own base and width.
GsRegion GsTextureCache::regionForPages(const GsTextureKey &key,
                                        const GsPageSet &pages) const {
    GsRegion region{};
    const GsPageExtent extent = gsPageExtent(key.psm);
    if (!extent.valid())
        return {0u, 0u, key.width, key.height};

    const uint32_t pixelsPerRow = std::max<uint32_t>(key.tbw, 1u) * 64u;
    const uint32_t pagesPerRow = std::max<uint32_t>(pixelsPerRow / extent.width, 1u);
    const uint32_t basePage = key.tbp0 >> 5u;
    const uint32_t pageRows = (key.height + extent.height - 1u) / extent.height;
    const uint32_t pageColumns = (key.width + extent.width - 1u) / extent.width;

    for (uint32_t row = 0u; row < pageRows; ++row) {
        for (uint32_t column = 0u; column < pageColumns; ++column) {
            const uint32_t page = (basePage + row * pagesPerRow + column) % kGsPageCount;
            const bool tailHit = (key.tbp0 & 31u) != 0u &&
                                 pages.test((page + 1u) % kGsPageCount);
            if (!pages.test(page) && !tailHit)
                continue;
            GsRegion cell{column * extent.width, row * extent.height,
                          std::min((column + 1u) * extent.width, key.width),
                          std::min((row + 1u) * extent.height, key.height)};
            region.merge(cell);
        }
    }
    return region;
}

// Transfer buffers come back once their fence completes. Reaping happens on
// take; the common case never waits because by the time a buffer is wanted
// again the previous upload has long finished.
SDL_GPUTransferBuffer *GsTextureCache::takeUploadBuffer(size_t bytes) {
    SDL_GPUDevice *device = m_device.handle();
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.fence != nullptr && SDL_QueryGPUFence(device, slot.fence)) {
            SDL_ReleaseGPUFence(device, slot.fence);
            slot.fence = nullptr;
        }
    }
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.fence == nullptr && slot.bytes >= bytes)
            return slot.buffer;
    }

    SDL_GPUTransferBufferCreateInfo transferInfo{};
    transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = static_cast<uint32_t>(bytes);
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    if (buffer)
        m_uploadPool.push_back(UploadBuffer{buffer, nullptr, bytes});
    return buffer;
}

void GsTextureCache::recycleUploadBuffer(SDL_GPUTransferBuffer *buffer, SDL_GPUFence *fence) {
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.buffer == buffer) {
            slot.fence = fence;
            return;
        }
    }
}

void GsTextureCache::releaseUploadPool() {
    if (!m_device.valid())
        return;
    SDL_GPUDevice *device = m_device.handle();
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.fence != nullptr)
            SDL_ReleaseGPUFence(device, slot.fence);
        SDL_ReleaseGPUTransferBuffer(device, slot.buffer);
    }
    m_uploadPool.clear();
}

bool GsTextureCache::ensureBatchUploadBuffer(size_t bytes, std::string &error) {
    if (m_batchUpload && m_batchUploadCapacity >= bytes)
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (m_batchUpload)
        SDL_ReleaseGPUTransferBuffer(device, m_batchUpload);
    m_batchUpload = nullptr;
    m_batchUploadCapacity = 0u;
    m_batchUploadCursor = 0u;

    size_t capacity = std::max<size_t>(bytes, 8u * 1024u * 1024u);
    capacity = (capacity + 0xffffu) & ~size_t(0xffffu);
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    info.size = static_cast<uint32_t>(capacity);
    m_batchUpload = SDL_CreateGPUTransferBuffer(device, &info);
    if (!m_batchUpload) {
        error = std::string("SDL_CreateGPUTransferBuffer(texture batch): ") + SDL_GetError();
        return false;
    }
    m_batchUploadCapacity = info.size;
    m_batchUploadCursor = 0u;
    return true;
}

bool GsTextureCache::hasPendingIndex8For(SDL_GPUTexture *texture) const {
    for (const PendingIndex8 &item : m_pendingIndex8)
        if (item.expand.destination == texture)
            return true;
    return false;
}

bool GsTextureCache::hasPendingCpuFor(SDL_GPUTexture *texture) const {
    for (const PendingUpload &item : m_pendingUploads)
        if (item.texture == texture)
            return true;
    return false;
}

bool GsTextureCache::recordUploads(SDL_GPUCommandBuffer *commands, std::string &error) {
    if (m_pendingUploads.empty() && m_pendingIndex8.empty())
        return true;
    if (!m_pendingUploads.empty()) {
        SDL_GPUDevice *device = m_device.handle();
        if (!ensureBatchUploadBuffer(m_pendingUploadSize, error))
            return false;
        const uint32_t alignedSize = static_cast<uint32_t>((m_pendingUploadSize + 255u) & ~size_t(255u));
        if (m_batchUploadCursor + alignedSize > m_batchUploadCapacity)
            m_batchUploadCursor = 0u;
        const uint32_t baseOffset = m_batchUploadCursor;
        const bool cycle = (baseOffset == 0u);
        void *mapped = SDL_MapGPUTransferBuffer(device, m_batchUpload, cycle);
        if (!mapped) {
            error = std::string("SDL_MapGPUTransferBuffer(texture batch): ") + SDL_GetError();
            return false;
        }
        std::memcpy(static_cast<uint8_t *>(mapped) + baseOffset,
                    m_pendingUploadBytes.data(), m_pendingUploadSize);
        SDL_UnmapGPUTransferBuffer(device, m_batchUpload);

        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            error = std::string("SDL_BeginGPUCopyPass(texture batch): ") + SDL_GetError();
            return false;
        }
        for (const PendingUpload &item : m_pendingUploads) {
            SDL_GPUTextureTransferInfo source{};
            source.transfer_buffer = m_batchUpload;
            source.offset = baseOffset + item.offset;
            source.pixels_per_row = item.region.width();
            source.rows_per_layer = item.region.height();
            SDL_GPUTextureRegion destination{};
            destination.texture = item.texture;
            destination.x = item.region.x0;
            destination.y = item.region.y0;
            destination.w = item.region.width();
            destination.h = item.region.height();
            destination.d = 1u;
            SDL_UploadToGPUTexture(copy, &source, &destination, false);
        }
        SDL_EndGPUCopyPass(copy);
        m_batchUploadCursor = baseOffset + alignedSize;
        m_pendingUploads.clear();
        m_pendingUploadSize = 0u;
    }
    if (!m_pendingIndex8.empty()) {
        m_index8Batch.resize(m_pendingIndex8.size());
        for (size_t i = 0u; i < m_pendingIndex8.size(); ++i) {
            m_index8Batch[i] = m_pendingIndex8[i].expand;
            if (m_pendingIndex8[i].target)
                m_index8Batch[i].target = m_pendingIndex8[i].target->texture;
        }
        if (!m_device.recordExpandIndexed8Batch(commands, m_index8Batch.data(),
                                                m_index8Batch.size(), error))
            return false;
        m_pendingIndex8.clear();
        m_pendingIndex8SourcePages.reset();
    }
    return true;
}

bool GsTextureCache::flushUploads(std::string &error, bool forceStandalone) {
    if (m_pendingUploads.empty() && m_pendingIndex8.empty())
        return true;
    SDL_GPUDevice *device = m_device.handle();
    if (!device)
        return true;
    if (!forceStandalone && m_activeCommandProvider) {
        SDL_GPUCommandBuffer *commands = m_activeCommandProvider(error);
        if (!commands)
            return false;
        if (!recordUploads(commands, error))
            return false;
        ++m_stats.stagedUploadFlushes;
        return true;
    }
    if (m_beforeStandaloneSubmit && !m_beforeStandaloneSubmit(error))
        return false;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(texture flush): ") + SDL_GetError();
        return false;
    }
    if (!recordUploads(commands, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(texture flush): ") + SDL_GetError();
        return false;
    }
    m_batchUploadCursor = 0u;
    ++m_stats.standaloneUploadFlushes;
    return true;
}

bool GsTextureCache::queueOrUploadRegion(SDL_GPUTexture *texture, const GsRegion &region,
                                         std::string &error) {
    if (!m_deferredUploads)
        return uploadRegion(texture, region, error);

    const size_t bytes = static_cast<size_t>(region.width()) * region.height() * 4u;
    if (bytes == 0u)
        return true;
    constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
    if (!m_pendingUploads.empty() && m_pendingUploadSize + bytes > kMaxPendingBytes) {
        if (!flushUploads(error))
            return false;
    }
    const size_t alignedOffset = (m_pendingUploadSize + 255u) & ~size_t(255u);
    reservePendingUpload(alignedOffset + bytes);
    m_pendingUploadSize = alignedOffset + bytes;
    std::memcpy(m_pendingUploadBytes.data() + alignedOffset, m_staging.data(), bytes);
    m_pendingUploads.push_back({texture, region, static_cast<uint32_t>(alignedOffset)});
    return true;
}

bool GsTextureCache::uploadRegion(SDL_GPUTexture *texture, const GsRegion &region,
                                  std::string &error) {
    if (m_beforeStandaloneSubmit && !m_beforeStandaloneSubmit(error))
        return false;
    SDL_GPUDevice *device = m_device.handle();
    const uint32_t width = region.width();
    const uint32_t height = region.height();
    const size_t bytes = static_cast<size_t>(width) * height * 4u;

    SDL_GPUTransferBuffer *upload = takeUploadBuffer(bytes);
    if (!upload) {
        error = std::string("SDL_CreateGPUTransferBuffer(texture cache): ") + SDL_GetError();
        return false;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, upload, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(texture cache): ") + SDL_GetError();
        return false;
    }
    std::memcpy(mapped, m_staging.data(), bytes);
    SDL_UnmapGPUTransferBuffer(device, upload);

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(texture cache): ") + SDL_GetError();
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(texture cache): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    SDL_GPUTextureTransferInfo source{};
    source.transfer_buffer = upload;
    source.pixels_per_row = width;
    source.rows_per_layer = height;
    SDL_GPUTextureRegion destination{};
    destination.texture = texture;
    destination.x = region.x0;
    destination.y = region.y0;
    destination.w = width;
    destination.h = height;
    destination.d = 1u;
    // cycle stays false: a cycled destination would come back with its
    // untouched texels undefined, which a partial update must not do. The
    // buffer side is guarded by the pool fence instead.
    SDL_UploadToGPUTexture(copy, &source, &destination, false);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (fence != nullptr) {
        recycleUploadBuffer(upload, fence);
    }
    return true;
}

// Hash of the palette window this texture's indices resolve into: only the
// entries the CLUT resolution can actually reach, CSA window included.
uint64_t GsTextureCache::hashClutWindow(const GsTextureKey &key) const {
    const uint32_t clutWidth = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    const uint32_t clutOriginU = (key.texclut >> 8u) & 0xffu;
    const uint32_t clutOriginV = (key.texclut >> 16u) & 0xffffu;
    const bool sixteenBitClut = key.cpsm == GS_PSM_CT16 || key.cpsm == GS_PSM_CT16S;
    const uint32_t entries = ((key.psm & 0x3fu) == GS_PSM_T4 ||
                              (key.psm & 0x3fu) == GS_PSM_T4HL ||
                              (key.psm & 0x3fu) == GS_PSM_T4HH)
                                 ? 16u
                                 : (sixteenBitClut ? 512u : 256u);
    uint64_t clutHash = hashStep(hashStep(kHashSeed, key.cpsm), key.csm);
    uint32_t values[512];
    for (uint32_t index = 0u; index < entries; ++index) {
        const uint32_t resolved =
            resolveClutIndex(index, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t clutX = clutOriginU + (resolved & 0x0fu);
        const uint32_t clutY = clutOriginV + (resolved >> 4u);
        values[index] = m_vram.read(key.cpsm, key.cbp, clutWidth, clutX, clutY);
    }
    return hashBytes(clutHash, reinterpret_cast<const uint8_t *>(values),
                     static_cast<size_t>(entries) * sizeof(uint32_t));
}

// A palette-page write landed. Re-hash the window: when it is unchanged --
// games re-upload the same CLUT every frame -- this is the whole cost of the
// write. When it moved, every expanded colour is stale, so the whole texture
// re-expands on next use.
void GsTextureCache::refreshClut(const GsTextureKey &key, Entry &entry) {
    entry.clutDirty = false;
    if (!gsIsIndexedPsm(key.psm))
        return;
    const uint64_t clutHash = hashClutWindow(key);
    if (clutHash == entry.identity.clut)
        return;
    entry.identity.clut = clutHash;
    entry.clutUploadPending = true;
    entry.dirty.merge(GsRegion{0u, 0u, key.width, key.height});
}

// Patches the texels a host write touched, instead of discarding a texture and
// re-expanding all of it. On the DQ8 movie path the written region is a small
// fraction of a 512x512 texture, and rebuilding it was the dominant cost.
bool GsTextureCache::resolveSource(const GsTextureKey &key, const GsRegion &region,
                                  std::string &error) {
    GsPageSet conservative;
    if (region.empty())
        markClutPages(key, conservative);
    else
        markSourcePages(key, conservative);
    if (!m_targets.ownsAny(conservative)) return true;

    ScopedTexTimer timer(m_stats.resolveNanos, m_timingEnabled);
    GsPageSet pages;
    if (!region.empty()) {
        if (key.psm == GS_PSM_CT32 || key.psm == GS_PSM_CT24 ||
            key.psm == GS_PSM_T8H || key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH) {
            m_targets.markReadPagesCt32(pages, key.tbp0, key.tbw, region);
        } else if ((key.psm & 0x3fu) == GS_PSM_T8 || (key.psm & 0x3fu) == GS_PSM_T4) {
            m_targets.markReadPagesIndexed(pages, key.tbp0, key.tbw, key.psm, region);
        } else {
            gsMarkPages(pages, key.tbp0, key.tbw, key.psm,
                        region.width(), region.height(), region.x0, region.y0);
        }
    }
    markClutReads(key, pages);
    return m_targets.resolve(pages, error, ResolveCaller::Texture);
}

void GsTextureCache::markClutReads(const GsTextureKey &key, GsPageSet &pages) const {
    if (!gsIsIndexedPsm(key.psm))
        return;
    if (key.cpsm != GS_PSM_CT32 && key.cpsm != GS_PSM_CT24) {
        markClutPages(key, pages);
        return;
    }
    // Palette words the CPU wrote itself are already right in local memory.
    const bool fourBit = key.psm == GS_PSM_T4 || key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH;
    const uint32_t count = fourBit ? 16u : 256u;
    const uint32_t bw = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t index = resolveClutIndex(i, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t x = ((key.texclut >> 8u) & 0xffu) + (index & 15u);
        const uint32_t y = (key.texclut >> 16u) + (index >> 4u);
        m_targets.markReadPagesCt32(pages, key.cbp, bw, {x, y, x + 1u, y + 1u});
    }
}

bool GsTextureCache::splitCpuReadyPrefix(const GsTextureKey &key, const GsRegion &region,
                                         const GsRegion *sampledRegion, GsRegion &outPrefix,
                                         GsRegion &outDeferred) const {
    outPrefix = region;
    outDeferred.clear();
    if (!sampledRegion || sampledRegion->empty())
        return false;
    const uint32_t p = key.psm & 0x3fu;
    if (p != GS_PSM_T4 && p != GS_PSM_T8)
        return false;
    if (region.x0 != 0u || region.x1 != key.width)
        return false;
    if (sampledRegion->y0 < region.y0 || sampledRegion->y1 > region.y1)
        return false;

    GsPageSet regionPages;
    m_targets.markReadPagesIndexed(regionPages, key.tbp0, key.tbw, key.psm, region);
    if (!m_targets.ownsAny(regionPages))
        return false;

    uint32_t splitY = region.y0;
    for (uint32_t y = region.y0; y < region.y1;) {
        const uint32_t ey = std::min(region.y1, (y | 15u) + 1u);
        GsPageSet bandPages;
        m_targets.markReadPagesIndexed(bandPages, key.tbp0, key.tbw, key.psm,
                                       {0u, y, key.width, ey});
        if (m_targets.ownsAny(bandPages))
            break;
        splitY = ey;
        y = ey;
    }
    if (splitY <= region.y0 || splitY >= region.y1 || sampledRegion->y1 > splitY)
        return false;

    outPrefix = {region.x0, region.y0, region.x1, splitY};
    outDeferred = {region.x0, splitY, region.x1, region.y1};
    return true;
}

bool GsTextureCache::expandFromTarget(const GsTextureKey &key, Entry &entry, GsRegion region,
                                      bool &handled, std::string &error) {
    handled = false;
    if ((key.psm & 0x3fu) != GS_PSM_T8 || (key.tbp0 & 31u) != 0u)
        return true;
    GsPageSet texelPages;
    markTexelPages(key, texelPages);
    if (!m_targets.ownsAny(texelPages))
        return true;
    GsSurface *singleOwner = m_targets.nativeOwner(texelPages, true);
    if (!singleOwner && !m_pendingIndex8.empty() && pendingIndex8Touches(texelPages)) {
        if (!flushUploads(error))
            return false;
    }
    GsSurface *target = singleOwner;
    if (!target) {
        std::string ownerError;
        SDL_GPUCommandBuffer *consolidateCmd = nullptr;
        if (m_activeCommandProvider && m_targets.ownsAny(texelPages)) {
            consolidateCmd = m_activeCommandProvider(ownerError);
            if (!consolidateCmd) {
                error = std::move(ownerError);
                return false;
            }
        }
        target = m_targets.consolidateNativeOwner(texelPages, true, ownerError, consolidateCmd);
        if (!ownerError.empty()) {
            error = std::move(ownerError);
            return false;
        }
    }
    if (!target)
        return true;

    // The palette is still read on the CPU; only the texels come from the target.
    // Flush queued GPU expansions before refreshing target->texture so prior
    // expansions do not observe post-patch target pixels.
    if (!m_pendingIndex8.empty() && (!target->cpuPatches.empty() || !target->needsUpload.empty())) {
        if (!flushUploads(error))
            return false;
    }
    GsPageSet clutPages;
    markClutReads(key, clutPages);
    if (!m_targets.resolve(clutPages, error, ResolveCaller::Texture))
        return false;
    if (!target->cpuPatches.empty() || !target->needsUpload.empty()) {
        if (m_activeCommandProvider) {
            SDL_GPUCommandBuffer *refreshCmd = m_activeCommandProvider(error);
            if (!refreshCmd)
                return false;
            std::vector<GsSurface *> one{target};
            if (!m_targets.recordRefreshes(one, refreshCmd, error))
                return false;
        } else if (!m_targets.refresh(*target, error)) {
            return false;
        }
    }
    buildPalette(key);

    if (!entry.renderable) {
        if (!flushUploads(error, true))
            return false;
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = key.width;
        info.height = key.height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        SDL_GPUTexture *texture = SDL_CreateGPUTexture(m_device.handle(), &info);
        if (!texture) {
            error = std::string("SDL_CreateGPUTexture(indexed from target): ") + SDL_GetError();
            return false;
        }
        if (entry.texture)
            SDL_ReleaseGPUTexture(m_device.handle(), entry.texture);
        entry.texture = texture;
        entry.renderable = true;
        region = {0u, 0u, key.width, key.height};
    }

    const SDL_Rect rect{int(region.x0), int(region.y0), int(region.width()), int(region.height())};
    const std::array<uint32_t, 4> pages{key.tbp0 >> 5u, std::max<uint32_t>(key.tbw >> 1u, 1u),
                                        target->base >> 5u,
                                        target->bufferWidth | (std::max(target->scale, 1u) << 16u)};
    static const bool checkCpuEnabled = [] {
        const char *env = std::getenv("DQ8_GFX_CHECK_GPU_TEXTURES");
        return env != nullptr && *env != '\0';
    }();
    if (m_deferredUploads && !checkCpuEnabled) {
        if (hasPendingIndex8For(entry.texture) || hasPendingCpuFor(entry.texture)) {
            if (!flushUploads(error))
                return false;
        }
        PendingIndex8 pending{};
        pending.target = target;
        pending.expand.target = target->texture;
        pending.expand.destination = entry.texture;
        pending.expand.width = key.width;
        pending.expand.height = key.height;
        pending.expand.region = rect;
        pending.expand.pages = pages;
        std::memcpy(pending.expand.palette.data(), m_clutRgba.data(), sizeof(pending.expand.palette));
        m_pendingIndex8.push_back(pending);
        m_pendingIndex8SourcePages |= target->pages;
    } else {
        if (!m_device.expandIndexed8(target->texture, m_clutRgba.data(), entry.texture, key.width,
                                     key.height, rect, pages, error))
            return false;
    }
    ++m_stats.expandedFromTargets;
    handled = true;
    checkAgainstCpu(key, entry, region);
    return true;
}

// DQ8_GFX_CHECK_GPU_TEXTURES=1 rebuilds every texture expandFromTarget made
// the old way, reading the target back, and reports texels that differ. It
// stalls on every readback, so it is for checking changes, not for play.
void GsTextureCache::checkAgainstCpu(const GsTextureKey &key, Entry &entry, const GsRegion &region) {
    static const bool enabled = std::getenv("DQ8_GFX_CHECK_GPU_TEXTURES") != nullptr;
    if (!enabled)
        return;
    std::vector<uint8_t> gpu;
    std::string error;
    if (!m_device.downloadTexture(entry.texture, key.width, key.height, gpu, error) ||
        !resolveSource(key, region, error)) {
        std::fprintf(stderr, "[texture-check] %s\n", error.c_str());
        return;
    }
    expand(key, region);
    uint64_t differing = 0u;
    for (uint32_t y = region.y0; y < region.y1; ++y)
        for (uint32_t x = region.x0; x < region.x1; ++x)
            differing += std::memcmp(gpu.data() + (size_t(y) * key.width + x) * 4u,
                                     m_staging.data() + (size_t(y - region.y0) * region.width() + (x - region.x0)) * 4u,
                                     4u) != 0;
    std::fprintf(stderr, "[texture-check] tbp=%05x %ux%u from target: %llu of %llu texels differ\n", key.tbp0,
                 key.width, key.height, static_cast<unsigned long long>(differing),
                 static_cast<unsigned long long>(region.width()) * region.height());
}

bool GsTextureCache::update(const GsTextureKey &key, Entry &entry, std::string &error,
                            const GsRegion *sampledRegion) {
    const GsRegion fullDirty = entry.dirty;
    if (fullDirty.empty() || !entry.texture)
        return true;

    bool expanded = false;
    if (!expandFromTarget(key, entry, fullDirty, expanded, error))
        return false;
    if (expanded) {
        // The GPU copy came from a target, so its tiles are unknown.
        entry.tiles.clear();
        entry.serial = ++m_serialClock;
        entry.identity.texels = 0u;
        entry.clutUploadPending = false;
        entry.dirty.clear();
        ++m_stats.partialUpdates;
        m_stats.texelsUpdated += static_cast<uint64_t>(fullDirty.width()) * fullDirty.height();
        return true;
    }

    GsRegion region = fullDirty;
    GsRegion remainingDirty{};
    splitCpuReadyPrefix(key, fullDirty, sampledRegion, region, remainingDirty);

    const bool wholeTexture = region.x0 == 0u && region.y0 == 0u &&
                              region.x1 >= key.width && region.y1 >= key.height;
    if (!wholeTexture && !entry.tiles.empty()) {
        // Partial update of a texture whose tiles are known: only the tiles the
        // region touches are converted, and the serial moves only if one differs.
        bool changed = false;
        if (!updateTiles(key, entry, region, changed, error))
            return false;
        if (changed) {
            entry.serial = ++m_serialClock;
            // The whole-texture hash no longer describes the texture.
            entry.identity.texels = 0u;
        }
        entry.dirty = remainingDirty;
        ++m_stats.partialUpdates;
        m_stats.texelsUpdated += static_cast<uint64_t>(region.width()) * region.height();
        return true;
    }

    if (!resolveSource(key, region, error)) {
        return false;
    }

    uint64_t texelHash = 0u;
    bool unchanged = false;
    if (m_deferredUploads) {
        if (wholeTexture && !entry.renderable && supportsRawWholeHash(key.psm)) {
            texelHash = readAndHashRawWhole(key);
            unchanged = !entry.clutUploadPending && texelHash == entry.identity.texels;
            if (!unchanged) {
                const uint64_t prevTexels = entry.identity.texels;
                const uint64_t prevClut = entry.uploadedClut;
                const bool useHashCache = hashCacheEnabled() && prevTexels != 0u &&
                                          !hasPendingCpuFor(entry.texture) &&
                                          !hasPendingIndex8For(entry.texture);
                if (useHashCache) {
                    uint64_t cachedSerial = 0u;
                    std::vector<uint64_t> cachedTiles;
                    if (SDL_GPUTexture *cached = takeFromHashCache(key, texelHash, entry.identity.clut,
                                                                   cachedSerial, cachedTiles)) {
                        // Content seen before: it keeps the serial it was built with.
                        storeInHashCache(key, prevTexels, prevClut, entry.texture, entry.serial,
                                         std::move(entry.tiles));
                        entry.texture = cached;
                        entry.serial = cachedSerial;
                        entry.tiles = std::move(cachedTiles);
                        entry.identity.texels = texelHash;
                        entry.uploadedClut = gsIsIndexedPsm(key.psm) ? entry.identity.clut : 0u;
                        entry.clutUploadPending = false;
                        entry.dirty.clear();
                        ++m_stats.partialUpdates;
                        m_stats.texelsUpdated += static_cast<uint64_t>(region.width()) * region.height();
                        return true;
                    }
                    // Keep repeating variants in the standby hash cache using a fresh
                    // destination texture, while reusing single-shot dynamic textures in place.
                    const uint64_t prevSig = static_cast<uint64_t>(HashCacheKeyHash{}(
                        HashCacheKey{key.width, key.height, key.psm, key.texa, prevTexels,
                                     gsIsIndexedPsm(key.psm) ? prevClut : 0u}));
                    if (noteSeenHash(prevSig)) {
                        SDL_GPUTextureCreateInfo info{};
                        info.type = SDL_GPU_TEXTURETYPE_2D;
                        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
                        info.width = key.width;
                        info.height = key.height;
                        info.layer_count_or_depth = 1u;
                        info.num_levels = 1u;
                        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
                        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
                        if (SDL_GPUTexture *replacement = SDL_CreateGPUTexture(m_device.handle(), &info)) {
                            storeInHashCache(key, prevTexels, prevClut, entry.texture, entry.serial,
                                             std::move(entry.tiles));
                            entry.texture = replacement;
                            entry.tiles.clear();
                        }
                    }
                }
                if (hasPendingIndex8For(entry.texture) && !flushUploads(error))
                    return false;
                const size_t bytes = static_cast<size_t>(key.width) * key.height * 4u;
                constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
                if (!m_pendingUploads.empty() && m_pendingUploadSize + bytes > kMaxPendingBytes) {
                    if (!flushUploads(error))
                        return false;
                }
                const size_t alignedOffset = (m_pendingUploadSize + 255u) & ~size_t(255u);
                reservePendingUpload(alignedOffset + bytes);
                expandFromRawWhole(key, m_pendingUploadBytes.data() + alignedOffset);
                hashWholeTiles(key.width, key.height, m_pendingUploadBytes.data() + alignedOffset,
                               entry.tiles);
                if (bytes != 0u) {
                    m_pendingUploadSize = alignedOffset + bytes;
                    m_pendingUploads.push_back({entry.texture, region, static_cast<uint32_t>(alignedOffset)});
                }
            }
        } else {
            if (hasPendingIndex8For(entry.texture) && !flushUploads(error))
                return false;
            const size_t bytes = static_cast<size_t>(region.width()) * region.height() * 4u;
            constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
            if (!m_pendingUploads.empty() && m_pendingUploadSize + bytes > kMaxPendingBytes) {
                if (!flushUploads(error))
                    return false;
            }
            const size_t prevSize = m_pendingUploadSize;
            const size_t alignedOffset = (prevSize + 255u) & ~size_t(255u);
            reservePendingUpload(alignedOffset + bytes);
            texelHash = expandInto(key, region, m_pendingUploadBytes.data() + alignedOffset, wholeTexture);
            unchanged = wholeTexture && !entry.clutUploadPending &&
                        texelHash == entry.identity.texels;
            if (!unchanged && wholeTexture)
                hashWholeTiles(key.width, key.height, m_pendingUploadBytes.data() + alignedOffset,
                               entry.tiles);
            if (!unchanged && bytes != 0u) {
                m_pendingUploadSize = alignedOffset + bytes;
                m_pendingUploads.push_back({entry.texture, region, static_cast<uint32_t>(alignedOffset)});
            }
        }
    } else {
        texelHash = expand(key, region, wholeTexture);
        // A whole-texture re-expand whose raw texels hash to what we already hold,
        // with no palette change waiting, is the title screen re-uploading its own
        // UI: the GPU texture is already right, so skip the transfer entirely.
        unchanged = wholeTexture && !entry.clutUploadPending &&
                    texelHash == entry.identity.texels;
        if (!unchanged && wholeTexture)
            hashWholeTiles(key.width, key.height, m_staging.data(), entry.tiles);
        if (!unchanged) {
            if (!queueOrUploadRegion(entry.texture, region, error))
                return false;
        }
    }

    // The stored hash described the whole texture before this patch. A whole-
    // texture expand re-derived it; a partial one would leave it wrong, and
    // rehashing would mean reading every texel, so the identity is cleared
    // rather than left wrong -- nothing should match a partially updated
    // texture against a replacement pack.
    if (wholeTexture) {
        entry.identity.texels = texelHash;
        entry.uploadedClut = gsIsIndexedPsm(key.psm) ? entry.identity.clut : 0u;
        entry.clutUploadPending = false;
    } else {
        entry.identity.texels = 0u;
    }
    // A partial update is taken as a change: its texels are not compared.
    if (!unchanged)
        entry.serial = ++m_serialClock;
    entry.dirty = remainingDirty;
    ++m_stats.partialUpdates;
    m_stats.texelsUpdated += static_cast<uint64_t>(region.width()) * region.height();
    switch (key.psm & 0x3fu) {
    case GS_PSM_CT32: ++m_stats.updatePsmCt32; break;
    case GS_PSM_T8: ++m_stats.updatePsmT8; break;
    case GS_PSM_T8H: ++m_stats.updatePsmT8h; break;
    case GS_PSM_T4: ++m_stats.updatePsmT4; break;
    default: ++m_stats.updatePsmOther; break;
    }
    return true;
}

bool GsTextureCache::updateTiles(const GsTextureKey &key, Entry &entry, const GsRegion &region,
                                 bool &changed, std::string &error) {
    changed = false;
    // The tile-aligned rectangle around the region, clipped to the texture. Every
    // tile in it lies wholly inside, so each one is compared in full.
    GsRegion tiles{};
    tiles.x0 = region.x0 / kTileSize * kTileSize;
    tiles.y0 = region.y0 / kTileSize * kTileSize;
    tiles.x1 = std::min(key.width, (region.x1 + kTileSize - 1u) / kTileSize * kTileSize);
    tiles.y1 = std::min(key.height, (region.y1 + kTileSize - 1u) / kTileSize * kTileSize);

    if (hasPendingIndex8For(entry.texture) && !flushUploads(error))
        return false;
    if (!resolveSource(key, tiles, error))
        return false;
    expand(key, tiles, false);

    const uint32_t across = tilesAcross(key.width);
    for (uint32_t ty = tiles.y0; ty < tiles.y1; ty += kTileSize) {
        for (uint32_t tx = tiles.x0; tx < tiles.x1; tx += kTileSize) {
            uint64_t &slot = entry.tiles[static_cast<size_t>(ty / kTileSize) * across + tx / kTileSize];
            const uint64_t hash = hashTile(m_staging.data(), tiles, tx, ty);
            if (hash != slot) {
                slot = hash;
                changed = true;
            }
        }
    }
    if (!changed)
        return true;
    // Uploads the whole rectangle: the tiles that matched carry the same texels.
    return queueOrUploadRegion(entry.texture, tiles, error);
}

bool GsTextureCache::build(const GsTextureKey &key, Entry &entry, std::string &error,
                           const GsRegion *sampledRegion) {
    if (!m_device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }

    // A texture may be sourced from a region a render target still owns --
    // render-to-texture, which DQ8 uses. Resolving costs the extra detail a
    // scaled target holds; sampling the target directly is the fix, and is not
    // done yet.
    GsPageSet sourcePages;
    markSourcePages(key, sourcePages);
    if (m_targets.ownsAny(sourcePages))
        ++m_stats.renderTargetSources;

    bool expanded = false;
    if (!expandFromTarget(key, entry, {0u, 0u, key.width, key.height}, expanded, error))
        return false;
    if (expanded) {
        entry.identity = {};
        entry.identity.clut = hashClutWindow(key);
        ++m_stats.builds;
        return true;
    }

    const uint32_t width = key.width;
    const uint32_t height = key.height;
    const bool indexed = gsIsIndexedPsm(key.psm);
    SDL_GPUDevice *device = m_device.handle();
    static const bool dumpEnabled = [] {
        const char *directory = std::getenv("DQ8_GFX_DUMP_TEXTURES");
        return directory != nullptr && *directory != '\0';
    }();

    if (m_deferredUploads && !dumpEnabled) {
        GsRegion uploadPrefix{0u, 0u, width, height};
        GsRegion remainingDirty{};
        if (splitCpuReadyPrefix(key, uploadPrefix, sampledRegion, uploadPrefix, remainingDirty)) {
            if (!resolveSource(key, uploadPrefix, error))
                return false;
            entry.identity = {};
            if (indexed)
                entry.identity.clut = hashClutWindow(key);

            const size_t bytes = static_cast<size_t>(uploadPrefix.width()) * uploadPrefix.height() * 4u;
            constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
            if (!m_pendingUploads.empty() && m_pendingUploadSize + bytes > kMaxPendingBytes) {
                if (!flushUploads(error))
                    return false;
            }
            const size_t alignedOffset = (m_pendingUploadSize + 255u) & ~size_t(255u);
            reservePendingUpload(alignedOffset + bytes);
            expandInto(key, uploadPrefix, m_pendingUploadBytes.data() + alignedOffset, false);

            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = width;
            info.height = height;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
            entry.texture = SDL_CreateGPUTexture(device, &info);
            if (!entry.texture) {
                error = std::string("SDL_CreateGPUTexture(texture cache): ") + SDL_GetError();
                return false;
            }
            if (bytes != 0u) {
                m_pendingUploadSize = alignedOffset + bytes;
                m_pendingUploads.push_back({entry.texture, uploadPrefix, static_cast<uint32_t>(alignedOffset)});
            }
            entry.dirty = remainingDirty;
            entry.uploadedClut = indexed ? entry.identity.clut : 0u;
            ++m_stats.builds;
            m_stats.texelsExpanded += static_cast<uint64_t>(uploadPrefix.width()) * uploadPrefix.height();
            return true;
        }
    }

    if (!resolveSource(key, {0u, 0u, key.width, key.height}, error)) {
        return false;
    }

    // Identity, computed off the same reads the expansion does. Dimensions and
    // format go into the texel hash because the same bytes read as 64x64 and as
    // 128x128 are different pictures.
    entry.identity = {};
    if (indexed) {
        // Only the palette window this texture can actually reach: CSA lets
        // many 4-bit textures share one CLUT, and folding in the whole thing
        // would make them all move together.
        entry.identity.clut = hashClutWindow(key);
    }

    if (m_deferredUploads && !dumpEnabled) {
        if (hashCacheEnabled() && supportsRawWholeHash(key.psm)) {
            entry.identity.texels = readAndHashRawWhole(key);
            uint64_t cachedSerial = 0u;
            if (SDL_GPUTexture *cached = takeFromHashCache(key, entry.identity.texels, entry.identity.clut,
                                                           cachedSerial, entry.tiles)) {
                entry.texture = cached;
                entry.serial = cachedSerial;
                entry.uploadedClut = indexed ? entry.identity.clut : 0u;
                ++m_stats.builds;
                return true;
            }
            const size_t bytes = static_cast<size_t>(width) * height * 4u;
            constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
            if (!m_pendingUploads.empty() && m_pendingUploadSize + bytes > kMaxPendingBytes) {
                if (!flushUploads(error))
                    return false;
            }
            const size_t alignedOffset = (m_pendingUploadSize + 255u) & ~size_t(255u);
            reservePendingUpload(alignedOffset + bytes);
            expandFromRawWhole(key, m_pendingUploadBytes.data() + alignedOffset);
            hashWholeTiles(width, height, m_pendingUploadBytes.data() + alignedOffset, entry.tiles);

            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = width;
            info.height = height;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
            entry.texture = SDL_CreateGPUTexture(device, &info);
            if (!entry.texture) {
                error = std::string("SDL_CreateGPUTexture(texture cache): ") + SDL_GetError();
                return false;
            }
            if (bytes != 0u) {
                m_pendingUploadSize = alignedOffset + bytes;
                m_pendingUploads.push_back({entry.texture, {0u, 0u, width, height}, static_cast<uint32_t>(alignedOffset)});
            }
        } else {
            const size_t bytes = static_cast<size_t>(width) * height * 4u;
            constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
            if (!m_pendingUploads.empty() && m_pendingUploadSize + bytes > kMaxPendingBytes) {
                if (!flushUploads(error))
                    return false;
            }
            const size_t alignedOffset = (m_pendingUploadSize + 255u) & ~size_t(255u);
            reservePendingUpload(alignedOffset + bytes);
            entry.identity.texels = expandInto(
                key, {0u, 0u, width, height}, m_pendingUploadBytes.data() + alignedOffset);
            hashWholeTiles(width, height, m_pendingUploadBytes.data() + alignedOffset, entry.tiles);

            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = width;
            info.height = height;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
            entry.texture = SDL_CreateGPUTexture(device, &info);
            if (!entry.texture) {
                error = std::string("SDL_CreateGPUTexture(texture cache): ") + SDL_GetError();
                return false;
            }
            if (bytes != 0u) {
                m_pendingUploadSize = alignedOffset + bytes;
                m_pendingUploads.push_back({entry.texture, {0u, 0u, width, height}, static_cast<uint32_t>(alignedOffset)});
            }
        }
    } else {
        m_staging.resize(static_cast<size_t>(width) * height * 4u);
        entry.identity.texels = expand(key, {0u, 0u, width, height});
        hashWholeTiles(width, height, m_staging.data(), entry.tiles);
        dumpTexture(key, entry.identity, m_staging, m_stats.builds);

        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        entry.texture = SDL_CreateGPUTexture(device, &info);
        if (!entry.texture) {
            error = std::string("SDL_CreateGPUTexture(texture cache): ") + SDL_GetError();
            return false;
        }

        if (!queueOrUploadRegion(entry.texture, {0u, 0u, width, height}, error)) {
            SDL_ReleaseGPUTexture(device, entry.texture);
            entry.texture = nullptr;
            return false;
        }
    }

    entry.uploadedClut = indexed ? entry.identity.clut : 0u;
    ++m_stats.builds;
    m_stats.texelsExpanded += static_cast<uint64_t>(width) * height;
    return true;
}

} // namespace dq8::gfx
