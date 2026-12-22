#include "gfx/backends/sdlgpu/sdlgpu_textures.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace dq8::gfx {

namespace {

// Beyond this the cache is cleared wholesale rather than evicting cleverly.
// A GS scene addresses far fewer distinct textures than this; the cap exists
// so a pathological stream cannot exhaust GPU memory.
constexpr size_t kMaxEntries = 2048u;

// Shared contents no address shows are kept this many frames, and this many
// bytes of them, for the address that shows them next.
constexpr uint64_t kIdleFrames = 300u;
constexpr uint64_t kMaxIdleBytes = 64u << 20u;
constexpr size_t kMaxSeenContents = 8192u;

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

// 64x64 to 128 bit multiply folded in half: every input bit reaches every
// output bit, which a shared texture's name needs.
uint64_t foldMultiply(uint64_t a, uint64_t b) {
    const unsigned __int128 product = static_cast<unsigned __int128>(a) * b;
    return static_cast<uint64_t>(product) ^ static_cast<uint64_t>(product >> 64u);
}

uint64_t hashBytes(uint64_t hash, const uint8_t *data, size_t size) {
    constexpr uint64_t kA = 0xa0761d6478bd642full, kB = 0xe7037ed1a0b428dbull;
    size_t i = 0;
    for (; i + 16u <= size; i += 16u) {
        uint64_t words[2];
        std::memcpy(words, data + i, sizeof(words));
        hash = foldMultiply(words[0] ^ kA, words[1] ^ hash);
    }
    uint64_t tail[2] = {};
    std::memcpy(tail, data + i, size - i);
    return foldMultiply(foldMultiply(tail[0] ^ kA, tail[1] ^ hash) ^ kB, size ^ kB);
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

size_t GsTextureContentKeyHash::operator()(const GsTextureContentKey &key) const {
    return static_cast<size_t>(foldMultiply(key.identity.texels ^ key.texa, key.identity.clut ^ kHashSeed));
}

GsTextureCache::GsTextureCache(SdlGpuDevice &device, GsVram &vram, GsTargetCache &targets)
    : m_device(device), m_vram(vram), m_targets(targets) {}

GsTextureCache::~GsTextureCache() {
    reset();
}

void GsTextureCache::reset() {
    if (m_device.valid()) {
        for (auto &[key, entry] : m_entries) {
            (void)key;
            if (entry.own)
                SDL_ReleaseGPUTexture(m_device.handle(), entry.own);
        }
        for (auto &[key, content] : m_contents) {
            (void)key;
            SDL_ReleaseGPUTexture(m_device.handle(), content.texture);
        }
    }
    m_entries.clear();
    m_contents.clear();
}

void GsTextureCache::endFrame() {
    ++m_frame;
    if (m_frame % 32u != 0u)
        return;
    const auto stale = [&](uint64_t frame) { return frame + kIdleFrames < m_frame; };
    for (auto &[key, entry] : m_entries) {
        (void)key;
        if (entry.own && entry.content && stale(entry.ownFrame)) {
            SDL_ReleaseGPUTexture(m_device.handle(), entry.own);
            entry.own = nullptr;
            entry.renderable = false;
        }
    }
    uint64_t idleBytes = 0u;
    std::vector<std::pair<uint64_t, GsTextureContentKey>> idle;
    for (const auto &[key, content] : m_contents) {
        if (content.users != 0u)
            continue;
        idleBytes += content.bytes;
        idle.emplace_back(content.usedFrame, key);
    }
    std::sort(idle.begin(), idle.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &[frame, key] : idle) {
        if (!stale(frame) && idleBytes <= kMaxIdleBytes)
            break;
        const auto found = m_contents.find(key);
        idleBytes -= found->second.bytes;
        SDL_ReleaseGPUTexture(m_device.handle(), found->second.texture);
        m_contents.erase(found);
    }
}

void GsTextureCache::invalidate(const GsPageSet &pages, InvalidationSource source, uint32_t lanes) {
    (void)source;
    // Mapping pages to texels belongs at consumption, not at each of the
    // movie's 896 tiny writes. Bitsets merge those writes without a page walk.
    for (auto &[key, entry] : m_entries) {
        if ((gsByteLanes(key.psm) & lanes) != 0u)
            entry.dirtyPages |= entry.texelPages & pages;
        entry.clutDirty = entry.clutDirty || (entry.clutPages & pages).any();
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

bool GsTextureCache::changeAffectsQueue(const GSDrawState &state, uint64_t queue, std::string &error) {
    const GsTextureKey key = keyFor(state);
    const auto found = m_entries.find(key);
    if (found == m_entries.end() || found->second.ownQueue != queue)
        return false;
    // Another shared texture in its place leaves the one the queue holds alone.
    bool settled = false;
    return !findDirty(key, found->second, error) || !share(key, found->second, settled, error) || !settled;
}

// Turns the pages written since the last use into the texels to refresh.
bool GsTextureCache::findDirty(const GsTextureKey &key, Entry &entry, std::string &error) {
    if (entry.dirtyPages.any()) {
        entry.dirty.merge(regionForPages(key, entry.dirtyPages));
        entry.dirtyPages.reset();
    }
    if (entry.clutDirty) {
        if (!resolveSource(key, {}, error))
            return false;
        refreshClut(key, entry);
    }
    return true;
}

SDL_GPUTexture *GsTextureCache::acquire(const GSDrawState &state, uint64_t queue, std::string &error) {
    const GsTextureKey key = keyFor(state);

    ++m_stats.lookups;
    auto found = m_entries.find(key);
    if (found != m_entries.end()) {
        ++m_stats.hits;
        if (!findDirty(key, found->second, error) || !update(key, found->second, error))
            return nullptr;
    } else {
        if (m_entries.size() >= kMaxEntries) {
            reset();
            ++m_stats.evictions;
        }
        Entry entry{};
        if (!build(key, entry, error))
            return nullptr;
        markTexelPages(key, entry.texelPages);
        markClutPages(key, entry.clutPages);
        found = m_entries.emplace(key, std::move(entry)).first;
    }

    Entry &entry = found->second;
    if (entry.content) {
        entry.content->usedFrame = m_frame;
        return entry.content->texture;
    }
    entry.ownFrame = m_frame;
    entry.ownSerial = m_device.serial();
    entry.ownQueue = queue;
    return entry.own;
}

// The palette as final RGBA, looked up once per texel.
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

// Reads the raw texels of one rectangle into m_raw, tightly packed: a byte per
// texel for indices, else a word. Returns their hash, which is the texture's
// identity when the rectangle is all of it.
//
// CT32/Z32, T8 and the indices inside a 32-bit layout (T8H, T4HL, T4HH) are
// read a row at a time; they carry nearly everything DQ8 draws.
uint64_t GsTextureCache::readTexels(const GsTextureKey &key, const GsRegion &region) {
    const uint32_t width = region.width();
    const uint32_t psm = key.psm & 0x3fu;
    const bool indexed = gsIsIndexedPsm(key.psm);
    m_raw.resize(static_cast<size_t>(width) * region.height() * (indexed ? 1u : 4u));
    uint8_t *row = m_raw.data();
    for (uint32_t y = region.y0; y < region.y1; ++y) {
        switch (psm) {
        case GS_PSM_CT32:
            GSMem::ReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width, row);
            break;
        case GS_PSM_Z32:
            GSMem::ReadRowZ32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width, row);
            break;
        case GS_PSM_T8:
            GSMem::ReadRowP8(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width, row);
            break;
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH: {
            m_words.resize(width);
            GSMem::ReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width,
                               reinterpret_cast<uint8_t *>(m_words.data()));
            const uint32_t shift = psm == GS_PSM_T4HH ? 28u : 24u;
            const uint32_t mask = psm == GS_PSM_T8H ? 0xffu : 0x0fu;
            for (uint32_t x = 0u; x < width; ++x)
                row[x] = static_cast<uint8_t>((m_words[x] >> shift) & mask);
            break;
        }
        default:
            for (uint32_t x = 0u; x < width; ++x) {
                const uint32_t raw = m_vram.read(key.psm, key.tbp0, key.tbw, region.x0 + x, y);
                if (indexed)
                    row[x] = static_cast<uint8_t>(raw);
                else
                    std::memcpy(row + static_cast<size_t>(x) * 4u, &raw, 4u);
            }
            break;
        }
        row += static_cast<size_t>(width) * (indexed ? 1u : 4u);
    }
    // Dimensions and format go in too: the same bytes read as 64x64 and as
    // 128x128 are different pictures.
    const uint64_t shape = hashStep(hashStep(hashStep(kHashSeed, key.width), key.height), key.psm);
    return hashBytes(shape, m_raw.data(), m_raw.size());
}

// Expands the texels readTexels left in m_raw to RGBA8 at `out`.
void GsTextureCache::expand(const GsTextureKey &key, uint8_t *out) {
    if (gsIsIndexedPsm(key.psm)) {
        buildPalette(key);
        for (size_t i = 0u; i < m_raw.size(); ++i)
            std::memcpy(out + i * 4u, &m_clutRgba[m_raw[i]], 4u);
        return;
    }
    const uint32_t psm = key.psm & 0x3fu;
    // The raw word is the RGBA byte sequence; TEXA does not apply.
    if (psm == GS_PSM_CT32 || psm == GS_PSM_Z32) {
        std::memcpy(out, m_raw.data(), m_raw.size());
        return;
    }
    const TexaState texa = unpackTexa(key.texa);
    const bool sixteenBit = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S;
    for (size_t i = 0u; i < m_raw.size(); i += 4u) {
        uint32_t raw;
        std::memcpy(&raw, m_raw.data() + i, 4u);
        const uint32_t color = sixteenBit ? applyTexa(texa, GS_PSM_CT16, rgba5551To8888(raw))
                                          : applyTexa(texa, key.psm, raw);
        std::memcpy(out + i, &color, 4u);
    }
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

// Expands m_raw into one rectangle of a texture. `early`: nothing recorded
// since the last submission reads the texture, so the copy can go before all of
// it instead of splitting it.
bool GsTextureCache::uploadRegion(const GsTextureKey &key, SDL_GPUTexture *texture, const GsRegion &region,
                                  bool early, std::string &error) {
    const uint32_t width = region.width();
    const uint32_t height = region.height();
    const uint32_t bytes = width * height * 4u;

    SdlGpuDevice::Staging staging;
    if (!m_device.beginStaging(bytes, staging)) {
        error = std::string("upload staging(texture cache): ") + SDL_GetError();
        return false;
    }
    expand(key, staging.data);
    m_device.endStaging(staging);

    SDL_GPUCommandBuffer *commands = early ? nullptr : m_device.commands();
    SDL_GPUCopyPass *copy = early ? m_device.earlyUploads() : commands ? SDL_BeginGPUCopyPass(commands) : nullptr;
    if (!copy) {
        error = std::string("copy pass(texture cache): ") + SDL_GetError();
        m_device.releaseStaging(staging);
        return false;
    }
    SDL_GPUTextureTransferInfo source{};
    source.transfer_buffer = staging.buffer;
    source.offset = staging.offset;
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
    // untouched texels undefined, which a partial update must not do.
    SDL_UploadToGPUTexture(copy, &source, &destination, false);
    m_stats.texelsUploaded += static_cast<uint64_t>(width) * height;
    if (!early)
        SDL_EndGPUCopyPass(copy);
    m_device.releaseStaging(staging);
    if (!m_device.finishCommands()) {
        error = std::string("SDL_SubmitGPUCommandBuffer(texture cache): ") + SDL_GetError();
        return false;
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
    for (uint32_t index = 0u; index < entries; ++index) {
        const uint32_t resolved =
            resolveClutIndex(index, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t clutX = clutOriginU + (resolved & 0x0fu);
        const uint32_t clutY = clutOriginV + (resolved >> 4u);
        clutHash = hashStep(clutHash, m_vram.read(key.cpsm, key.cbp, clutWidth, clutX, clutY));
    }
    return clutHash;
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
    markTexelPages(key, conservative);
    const uint32_t lanes = gsByteLanes(key.psm);
    const bool texelsOwned = m_targets.ownsAny(conservative, lanes);
    conservative.reset();
    markClutPages(key, conservative);
    if (!texelsOwned && !m_targets.ownsAny(conservative)) return true;

    GsPageSet pages;
    if (key.psm == GS_PSM_CT32 || key.psm == GS_PSM_CT24 ||
        key.psm == GS_PSM_T8H || key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH) {
        m_targets.markReadPagesCt32(pages, key.tbp0, key.tbw, region);
    } else if (!region.empty()) {
        m_targets.markReadBlocks(pages, key.psm, key.tbp0, key.tbw, region);
    }
    if (texelsOwned && !m_targets.resolve(pages, error, lanes))
        return false;
    pages.reset();
    markClutReads(key, pages);
    return m_targets.resolve(pages, error);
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

bool GsTextureCache::expandFromTarget(const GsTextureKey &key, Entry &entry, GsRegion region,
                                      bool &handled, std::string &error) {
    handled = false;
    if ((key.psm & 0x3fu) != GS_PSM_T8 || (key.tbp0 & 31u) != 0u)
        return true;
    GsPageSet texelPages;
    markTexelPages(key, texelPages);
    GsSurface *target = m_targets.nativeOwner(texelPages, true);
    if (!target)
        return true;

    // The palette is still read on the CPU; only the texels come from the target.
    GsPageSet clutPages;
    markClutReads(key, clutPages);
    if (!m_targets.resolve(clutPages, error) || !m_targets.refresh(*target, error))
        return false;
    buildPalette(key);

    if (!entry.renderable) {
        SDL_GPUTexture *texture = createTexture(
            key, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, error);
        if (!texture)
            return false;
        if (entry.own)
            SDL_ReleaseGPUTexture(m_device.handle(), entry.own);
        entry.own = texture;
        entry.renderable = true;
        region = {0u, 0u, key.width, key.height};
    } else if (entry.content) {
        region = {0u, 0u, key.width, key.height};
    }

    const SDL_Rect rect{int(region.x0), int(region.y0), int(region.width()), int(region.height())};
    const std::array<uint32_t, 4> pages{key.tbp0 >> 5u, std::max<uint32_t>(key.tbw >> 1u, 1u),
                                        target->base >> 5u,
                                        target->bufferWidth | (target->scale.shaderCode() << 16u)};
    if (!m_device.expandIndexed8(target->texture, m_clutRgba.data(), entry.own, key.width,
                                 key.height, rect, pages, error))
        return false;
    setContent(entry, nullptr);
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
    if (!m_device.submitCommands() || !m_device.downloadTexture(entry.own, key.width, key.height, gpu, error) ||
        !resolveSource(key, region, error)) {
        std::fprintf(stderr, "[texture-check] %s\n", error.c_str());
        return;
    }
    readTexels(key, region);
    std::vector<uint8_t> cpu(size_t(region.width()) * region.height() * 4u);
    expand(key, cpu.data());
    uint64_t differing = 0u;
    for (uint32_t y = region.y0; y < region.y1; ++y)
        for (uint32_t x = region.x0; x < region.x1; ++x)
            differing += std::memcmp(gpu.data() + (size_t(y) * key.width + x) * 4u,
                                     cpu.data() + (size_t(y - region.y0) * region.width() + (x - region.x0)) * 4u,
                                     4u) != 0;
    std::fprintf(stderr, "[texture-check] tbp=%05x %ux%u from target: %llu of %llu texels differ\n", key.tbp0,
                 key.width, key.height, static_cast<unsigned long long>(differing),
                 static_cast<unsigned long long>(region.width()) * region.height());
}

SDL_GPUTexture *GsTextureCache::createTexture(const GsTextureKey &key, SDL_GPUTextureUsageFlags usage,
                                              std::string &error) {
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.width = key.width;
    info.height = key.height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.usage = usage;
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(m_device.handle(), &info);
    if (!texture)
        error = std::string("SDL_CreateGPUTexture(texture cache): ") + SDL_GetError();
    return texture;
}

void GsTextureCache::setContent(Entry &entry, Content *content) {
    if (entry.content)
        --entry.content->users;
    entry.content = content;
    if (content)
        ++content->users;
}

// Gives the entry the texture that already shows what local memory now holds
// for it, or makes one when this content is back for the second time: DQ8 pages
// the same textures in and out of a few addresses every frame. Contents seen
// once stay with their entry, so a movie does not leave a texture per frame.
// `settled`: the entry is up to date. If not and the whole texture was read,
// m_raw holds it and entry.identity names it.
bool GsTextureCache::share(const GsTextureKey &key, Entry &entry, bool &settled, std::string &error) {
    settled = entry.dirty.empty();
    m_rawWhole = false;
    const GsRegion whole{0u, 0u, key.width, key.height};
    if (settled || (!entry.content && !(entry.dirty == whole)))
        return true;
    // What a render target holds changes too often, and is dearer to read.
    GsPageSet pages;
    markTexelPages(key, pages);
    if (m_targets.ownsAny(pages, gsByteLanes(key.psm)))
        return true;
    if (!resolveSource(key, whole, error))
        return false;

    const uint64_t texels = readTexels(key, whole);
    m_rawWhole = true;
    settled = !entry.content && entry.own && !entry.clutUploadPending && texels == entry.identity.texels;
    entry.identity.texels = texels;
    if (!settled) {
        const GsTextureContentKey name{entry.identity, key.texa};
        auto found = m_contents.find(name);
        if (found != m_contents.end()) {
            ++m_stats.contentHits;
        } else {
            if (m_seen.size() >= kMaxSeenContents)
                m_seen.clear();
            if (m_seen.insert(GsTextureContentKeyHash{}(name)).second)
                return true;
            Content content{};
            content.texture = createTexture(key, SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
            if (!content.texture)
                return false;
            if (!uploadRegion(key, content.texture, whole, true, error)) {
                SDL_ReleaseGPUTexture(m_device.handle(), content.texture);
                return false;
            }
            content.bytes = static_cast<uint64_t>(key.width) * key.height * 4u;
            found = m_contents.emplace(name, content).first;
        }
        setContent(entry, &found->second);
        settled = true;
    }
    entry.clutUploadPending = false;
    entry.dirty.clear();
    return true;
}

bool GsTextureCache::update(const GsTextureKey &key, Entry &entry, std::string &error) {
    if (entry.dirty.empty())
        return true;
    ++m_stats.partialUpdates;
    m_stats.texelsUpdated += static_cast<uint64_t>(entry.dirty.width()) * entry.dirty.height();

    bool settled = false;
    if (!share(key, entry, settled, error))
        return false;
    if (settled)
        return true;
    if (!expandFromTarget(key, entry, entry.dirty, settled, error))
        return false;
    if (settled) {
        entry.identity.texels = 0u;
        entry.clutUploadPending = false;
        entry.dirty.clear();
        return true;
    }

    const GsRegion whole{0u, 0u, key.width, key.height};
    const GsRegion region = entry.own && !entry.content ? entry.dirty : whole;
    if (!m_rawWhole) {
        if (!resolveSource(key, region, error))
            return false;
        const uint64_t texels = readTexels(key, region);
        // A patched texture has no name: finding it would mean reading all of it.
        entry.identity.texels = region == whole ? texels : 0u;
    }
    if (!entry.own) {
        entry.own = createTexture(key, SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
        if (!entry.own)
            return false;
    }
    if (!uploadRegion(key, entry.own, region, entry.ownSerial != m_device.serial(), error))
        return false;
    setContent(entry, nullptr);
    entry.clutUploadPending = false;
    entry.dirty.clear();
    return true;
}

bool GsTextureCache::build(const GsTextureKey &key, Entry &entry, std::string &error) {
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

    // Only the palette window this texture can actually reach: CSA lets many
    // 4-bit textures share one CLUT, and folding in the whole thing would make
    // them all move together.
    if (gsIsIndexedPsm(key.psm)) {
        if (!resolveSource(key, {}, error))
            return false;
        entry.identity.clut = hashClutWindow(key);
    }
    entry.dirty = {0u, 0u, key.width, key.height};
    if (!update(key, entry, error)) {
        if (entry.own)
            SDL_ReleaseGPUTexture(m_device.handle(), entry.own);
        return false;
    }
    if (m_rawWhole && std::getenv("DQ8_GFX_DUMP_TEXTURES")) {
        std::vector<uint8_t> rgba(static_cast<size_t>(key.width) * key.height * 4u);
        expand(key, rgba.data());
        dumpTexture(key, entry.identity, rgba, m_stats.builds);
    }
    --m_stats.partialUpdates;
    m_stats.texelsUpdated -= static_cast<uint64_t>(key.width) * key.height;
    ++m_stats.builds;
    m_stats.texelsExpanded += static_cast<uint64_t>(key.width) * key.height;
    return true;
}

} // namespace dq8::gfx
