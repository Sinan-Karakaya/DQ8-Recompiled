#include "gfx/backends/sdlgpu/sdlgpu_textures.h"

#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_stream.h"
#include "gfx/gs/gs_blocks.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dq8::gfx {

namespace {

// Textures seen in one frame only -- a movie's pictures -- go quickly; ones
// that came back are worth keeping for the next time the camera turns.
constexpr uint64_t kSweepFrames = 8u;
constexpr uint64_t kBriefFrames = 4u;
constexpr uint64_t kIdleFrames = 900u;
constexpr uint64_t kContentBytesLimit = 256u * 1024u * 1024u;
constexpr size_t kSpareLimit = 32u;

uint32_t rgba5551To8888(uint32_t value) {
    const uint32_t r = (value & 0x1fu) << 3u;
    const uint32_t g = ((value >> 5u) & 0x1fu) << 3u;
    const uint32_t b = ((value >> 10u) & 0x1fu) << 3u;
    const uint32_t a = ((value >> 15u) & 0x01u) << 7u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

// TEXA supplies the alpha a format has no room for: CT24 has none at all, and
// CT16's single bit selects between TA0 and TA1. AEM additionally forces alpha
// to zero when RGB is black, which is how a colour-keyed texture is done.
struct Texa {
    explicit Texa(uint32_t packed)
        : ta0((packed & 0xffu) << 24u), ta1(((packed >> 16u) & 0xffu) << 24u), aem((packed & 0x100u) != 0u) {}

    uint32_t from24(uint32_t texel) const {
        texel &= 0x00ffffffu;
        return aem && texel == 0u ? 0u : texel | ta0;
    }
    uint32_t from16(uint32_t texel) const {
        const uint32_t color = rgba5551To8888(texel);
        const uint32_t rgb = color & 0x00ffffffu;
        if ((color >> 31u) != 0u)
            return rgb | ta1;
        return aem && rgb == 0u ? 0u : rgb | ta0;
    }

    uint32_t ta0, ta1;
    bool aem;
};

bool isFourBit(uint32_t psm) {
    return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
}

bool isSixteenBit(uint32_t psm) {
    return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_Z16 || psm == GS_PSM_Z16S;
}

// CSM1 swaps address bits 3 and 4 of the palette index; a 16-bit CLUT exposes
// a ninth bit through CSA[4].
uint32_t swizzleClutIndexCsm1(uint32_t index) {
    return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
}

uint32_t resolveClutIndex(uint32_t index, const GsTextureKey &key) {
    // CSM2 addresses the palette directly through TEXCLUT, and CSA must be
    // zero there, so it does not offset anything.
    if (key.csm != 0u)
        return index;
    const bool sixteenBitClut = isSixteenBit(key.cpsm);
    const uint32_t csaMask = sixteenBitClut ? 0x1fu : 0x0fu;
    const uint32_t indexMask = sixteenBitClut ? 0x1ffu : 0x0ffu;
    return swizzleClutIndexCsm1((((key.csa & csaMask) << 4u) + index) & indexMask);
}

// Where a palette entry sits in the palette's own buffer.
struct ClutPosition {
    uint32_t x, y;
};

ClutPosition clutPosition(uint32_t index, const GsTextureKey &key) {
    const uint32_t resolved = resolveClutIndex(index, key);
    return {((key.texclut >> 8u) & 0xffu) + (resolved & 15u), (key.texclut >> 16u) + (resolved >> 4u)};
}

uint32_t clutBufferWidth(const GsTextureKey &key) {
    return std::max<uint32_t>(key.texclut & 0xffu, 1u);
}

// XXH64's round and finish over 256-byte blocks: this runs over every texture
// the game sends again, so it has to be quick next to sending it.
class BlockHash {
public:
    void add(const uint8_t *block) {
        for (uint32_t offset = 0u; offset < kGsBlockBytes; offset += 32u) {
            for (uint32_t lane = 0u; lane < 4u; ++lane) {
                uint64_t word;
                std::memcpy(&word, block + offset + lane * 8u, sizeof(word));
                m_lanes[lane] = round(m_lanes[lane], word);
            }
        }
    }

    uint64_t finish() const {
        return avalanche(std::rotl(m_lanes[0], 1) + std::rotl(m_lanes[1], 7) + std::rotl(m_lanes[2], 12) +
                         std::rotl(m_lanes[3], 18));
    }

    static uint64_t round(uint64_t lane, uint64_t word) { return std::rotl(lane + word * kPrime2, 31) * kPrime1; }
    static uint64_t avalanche(uint64_t hash) {
        hash = (hash ^ (hash >> 33u)) * kPrime2;
        hash = (hash ^ (hash >> 29u)) * kPrime3;
        return hash ^ (hash >> 32u);
    }

private:
    static constexpr uint64_t kPrime1 = 0x9e3779b185ebca87ull;
    static constexpr uint64_t kPrime2 = 0xc2b2ae3d27d4eb4full;
    static constexpr uint64_t kPrime3 = 0x165667b19e3779f9ull;

    std::array<uint64_t, 4> m_lanes{kPrime1 + kPrime2, kPrime2, 0u, 0u - kPrime1};
};

const char *dumpDirectory() {
    static const char *directory = [] {
        const char *value = std::getenv("DQ8_GFX_DUMP_TEXTURES");
        return value && *value != '\0' ? value : nullptr;
    }();
    return directory;
}

// FNV-1a, for the names of dumped textures.
constexpr uint64_t kNameSeed = 1469598103934665603ull;

uint64_t nameStep(uint64_t hash, uint64_t value) {
    for (int byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xffull;
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t nameBytes(uint64_t hash, const uint8_t *data, size_t size) {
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

GsTextureCache::GsTextureCache(SdlGpuDevice &device, GsGpuStream &stream, GsVram &vram, GsTargetCache &targets)
    : m_device(device), m_stream(stream), m_vram(vram), m_targets(targets) {}

GsTextureCache::~GsTextureCache() {
    reset();
}

void GsTextureCache::reset() {
    for (auto &[key, binding] : m_bindings)
        m_stream.retire(binding.own);
    for (auto &[key, content] : m_contents)
        m_stream.retire(content.texture);
    for (auto &[hash, palette] : m_palettes)
        m_stream.retire(palette.texture);
    for (Content &spare : m_spare)
        m_stream.retire(spare.texture);
    m_bindings.clear();
    m_contents.clear();
    m_palettes.clear();
    m_spare.clear();
    m_contentBytes = 0u;
    m_lastBinding = nullptr;
}

GsTextureKey GsTextureCache::keyFor(const GSDrawState &state) {
    const GSTex0Reg &tex0 = state.context.tex0;
    GsTextureKey key{};
    key.tbp0 = tex0.tbp0;
    key.tbw = std::max<uint32_t>(tex0.tbw, 1u);
    key.psm = tex0.psm & 0x3fu;
    key.width = std::max<uint32_t>(state.textureWidth, 1u);
    key.height = std::max<uint32_t>(state.textureHeight, 1u);
    // What a format does not use must not tell its textures apart.
    const bool indexed = gsIsIndexedPsm(key.psm);
    if (indexed) {
        key.cbp = tex0.cbp;
        key.cpsm = tex0.cpsm;
        key.csm = tex0.csm;
        key.csa = tex0.csa;
        key.texclut = static_cast<uint32_t>(state.texclut.cbw) | (static_cast<uint32_t>(state.texclut.cou) << 8u) |
                      (static_cast<uint32_t>(state.texclut.cov) << 16u);
    }
    const uint32_t colors = indexed ? key.cpsm : key.psm;
    if (colors != GS_PSM_CT32 && colors != GS_PSM_Z32)
        key.texa = static_cast<uint32_t>(state.texa.ta0) | (state.texa.aem ? 0x100u : 0u) |
                   (static_cast<uint32_t>(state.texa.ta1) << 16u);
    return key;
}

GsTextureCache::Binding &GsTextureCache::bindingFor(const GsTextureKey &key) {
    if (m_lastBinding && key == m_lastKey)
        return *m_lastBinding;
    auto [found, created] = m_bindings.try_emplace(key);
    Binding &binding = found->second;
    m_lastKey = key;
    m_lastBinding = &binding;
    if (!created)
        return binding;

    gsForEachCell(key.tbp0, key.tbw, key.psm, 0u, 0u, key.width, key.height,
                  [&](uint32_t first, uint32_t touched, uint32_t) {
        binding.cells.push_back({first % kGsBlockCount, touched, 0u});
    });
    if (const GsBlockLayout &layout = gsBlockLayout(key.psm); layout.valid())
        binding.columns = (key.width + layout.pageWidth() - 1u) / layout.pageWidth();
    if (gsIsIndexedPsm(key.psm)) {
        const uint32_t entries = isFourBit(key.psm) ? 16u : 256u;
        for (uint32_t index = 0u; index < entries; ++index) {
            const ClutPosition at = clutPosition(index, key);
            gsForEachPage(key.cbp, clutBufferWidth(key), key.cpsm, at.x, at.y, 1u, 1u,
                          [&](uint32_t page, uint32_t blocks, uint32_t) {
                auto same = std::find_if(binding.palettePages.begin(), binding.palettePages.end(),
                                         [page](const PageBlocks &entry) { return entry.page == page; });
                if (same == binding.palettePages.end())
                    binding.palettePages.push_back({page, blocks});
                else
                    same->blocks |= blocks;
            });
        }
    }
    GsPageSet pages;
    for (const Cell &cell : binding.cells)
        pages |= pagesOf(cell);
    for (const PageBlocks &entry : binding.palettePages)
        pages.set(entry.page);
    for (uint32_t page = 0u; page < kGsPageCount; ++page)
        if (pages.test(page))
            binding.pages.push_back(static_cast<uint16_t>(page));
    return binding;
}

// A cell whose base lies within a page reaches into the next one.
uint64_t GsTextureCache::changed(const Cell &cell) const {
    const uint64_t blocks = uint64_t(cell.blocks) << (cell.first & 31u);
    const uint32_t page = cell.first >> 5u;
    uint64_t latest = 0u;
    if (uint32_t(blocks) != 0u)
        latest = m_targets.changed(page, uint32_t(blocks));
    if ((blocks >> 32u) != 0u)
        latest = std::max(latest, m_targets.changed((page + 1u) % kGsPageCount, uint32_t(blocks >> 32u)));
    return latest;
}

bool GsTextureCache::inMemory(const Cell &cell) const {
    const uint64_t blocks = uint64_t(cell.blocks) << (cell.first & 31u);
    const uint32_t page = cell.first >> 5u;
    return m_targets.memoryHas(page, uint32_t(blocks)) &&
           ((blocks >> 32u) == 0u || m_targets.memoryHas((page + 1u) % kGsPageCount, uint32_t(blocks >> 32u)));
}

bool GsTextureCache::inMemory(const GSDrawState &state) {
    const GsTextureKey key = keyFor(state);
    const Binding &binding = bindingFor(key);
    return std::all_of(binding.cells.begin(), binding.cells.end(),
                       [this](const Cell &cell) { return inMemory(cell); }) &&
           paletteInMemory(key, binding);
}

bool GsTextureCache::paletteInMemory(const GsTextureKey &key, const Binding &binding) const {
    if (std::all_of(binding.palettePages.begin(), binding.palettePages.end(),
                    [this](const PageBlocks &entry) { return m_targets.memoryHas(entry.page, entry.blocks); }))
        return true;
    // Sixteen colours are only a quarter of a block, and often all of it that
    // was sent since the GPU last drew there.
    const uint32_t entries = isFourBit(key.psm) ? 16u : 256u;
    for (uint32_t index = 0u; index < entries; ++index) {
        const ClutPosition at = clutPosition(index, key);
        if (!m_targets.memoryHasPixel(key.cbp, clutBufferWidth(key), key.cpsm, at.x, at.y))
            return false;
    }
    return true;
}

GsPageSet GsTextureCache::pagesOf(const Cell &cell) {
    const uint64_t blocks = uint64_t(cell.blocks) << (cell.first & 31u);
    GsPageSet pages;
    if (uint32_t(blocks) != 0u)
        pages.set(cell.first >> 5u);
    if ((blocks >> 32u) != 0u)
        pages.set(((cell.first >> 5u) + 1u) % kGsPageCount);
    return pages;
}

uint64_t GsTextureCache::hashOf(const Cell &cell) const {
    BlockHash hash;
    for (uint32_t blocks = cell.blocks; blocks != 0u; blocks &= blocks - 1u) {
        const uint32_t block = (cell.first + static_cast<uint32_t>(std::countr_zero(blocks))) % kGsBlockCount;
        hash.add(m_vram.data() + size_t(block) * kGsBlockBytes);
    }
    return hash.finish() ^ cell.blocks;
}

bool GsTextureCache::unchanged(Binding &binding) {
    const uint64_t now = m_targets.clock();
    if (binding.checked == now)
        return true;
    for (const Cell &cell : binding.cells)
        if (changed(cell) > binding.checked)
            return false;
    for (const PageBlocks &entry : binding.palettePages)
        if (m_targets.changed(entry.page, entry.blocks) > binding.checked)
            return false;
    binding.checked = now;
    return true;
}

SDL_GPUTexture *GsTextureCache::current(const GSDrawState &state) {
    Binding &binding = bindingFor(keyFor(state));
    if (!binding.shown || !unchanged(binding))
        return nullptr;
    binding.lastUsed = m_frame;
    if (binding.content)
        binding.content->lastUsed = m_frame;
    return binding.shown;
}

void GsTextureCache::attach(Binding &binding, const ContentKey &key, Content &content) {
    if (binding.content != &content) {
        if (binding.content)
            --binding.content->bindings;
        ++content.bindings;
    }
    binding.content = &content;
    binding.contentKey = key;
    binding.shown = content.texture;
    content.lastUsed = m_frame;
}

SDL_GPUTexture *GsTextureCache::acquire(const GSDrawState &state, std::string &error) {
    ++m_stats.lookups;
    if (SDL_GPUTexture *texture = current(state)) {
        ++m_stats.hits;
        return texture;
    }
    const GsTextureKey key = keyFor(state);
    if (!m_device.valid() || !gsBlockLayout(key.psm).valid()) {
        error = m_device.valid() ? "texture format the GS does not have" : "SDL GPU device is not available";
        return nullptr;
    }
    Binding &binding = bindingFor(key);
    binding.lastUsed = m_frame;
    const bool indexed = gsIsIndexedPsm(key.psm);

    GsPageSet stale;
    if (!paletteInMemory(key, binding))
        for (const PageBlocks &entry : binding.palettePages)
            stale.set(entry.page);
    const bool onGpu = !std::all_of(binding.cells.begin(), binding.cells.end(),
                                    [this](const Cell &cell) { return inMemory(cell); });
    if (onGpu && !indexed)
        for (const Cell &cell : binding.cells)
            if (!inMemory(cell))
                stale |= pagesOf(cell);
    if (stale.any()) {
        ++m_stats.readbacks;
        if (!m_targets.resolve(stale, error))
            return nullptr;
    }

    if (indexed) {
        bool moved = !binding.paletteHashed;
        for (const PageBlocks &entry : binding.palettePages)
            moved = moved || m_targets.changed(entry.page, entry.blocks) > binding.checked;
        if (moved)
            binding.palette = buildPalette(key);
        binding.paletteHashed = true;
    } else {
        binding.palette = key.texa;
    }

    if (onGpu && indexed) {
        bool handled = false;
        if (!expandFromTarget(key, binding, handled, error))
            return nullptr;
        if (handled)
            return binding.shown;
        // No view of the target fits the texture: read it back after all.
        for (const Cell &cell : binding.cells)
            if (!inMemory(cell))
                stale |= pagesOf(cell);
        ++m_stats.readbacks;
        if (!m_targets.resolve(stale, error))
            return nullptr;
    }

    // Only cells written since the last look need hashing again.
    size_t moved = 0u, lastMoved = 0u;
    uint64_t texels = 0u;
    std::vector<bool> movedCells(binding.cells.size());
    for (size_t index = 0u; index < binding.cells.size(); ++index) {
        Cell &cell = binding.cells[index];
        if (!binding.hashed || changed(cell) > binding.checked) {
            const uint64_t hash = hashOf(cell);
            if (!binding.hashed || hash != cell.hash) {
                cell.hash = hash;
                movedCells[index] = true;
                lastMoved = index;
                ++moved;
            }
        }
        texels = BlockHash::round(texels, cell.hash);
    }
    binding.hashed = true;
    binding.checked = m_targets.clock();
    const ContentKey contentKey{BlockHash::avalanche(texels), binding.palette,
                                uint64_t(key.width) | (uint64_t(key.height) << 16u) | (uint64_t(key.psm) << 32u)};
    if (const auto found = m_contents.find(contentKey); found != m_contents.end()) {
        ++m_stats.contentHits;
        attach(binding, contentKey, found->second);
        return binding.shown;
    }

    // A small change to a texture nothing else shows is made in place.
    if (Content *content = binding.content;
        content && content->bindings == 1u && moved * 4u <= binding.cells.size() &&
        contentKey.palette == binding.contentKey.palette && binding.shown == content->texture) {
        const GsBlockLayout &layout = gsBlockLayout(key.psm);
        for (size_t index = 0u; index <= lastMoved; ++index) {
            if (!movedCells[index])
                continue;
            const uint32_t left = static_cast<uint32_t>(index % binding.columns) * layout.pageWidth();
            const uint32_t top = static_cast<uint32_t>(index / binding.columns) * layout.pageHeight();
            const GsRegion region{left, top, std::min(left + layout.pageWidth(), key.width),
                                  std::min(top + layout.pageHeight(), key.height)};
            if (!uploadCells(key, content->texture, region, false, error))
                return nullptr;
            ++m_stats.partialUpdates;
            m_stats.texelsUpdated += uint64_t(region.width()) * region.height();
        }
        auto node = m_contents.extract(binding.contentKey);
        node.key() = contentKey;
        const auto inserted = m_contents.insert(std::move(node));
        attach(binding, contentKey, inserted.position->second);
        return binding.shown;
    }

    SDL_GPUTexture *texture = takeTexture(key.width, key.height, error);
    if (!texture)
        return nullptr;
    if (!uploadCells(key, texture, {0u, 0u, key.width, key.height}, true, error)) {
        m_stream.retire(texture);
        return nullptr;
    }
    ++m_stats.builds;
    m_stats.texelsExpanded += uint64_t(key.width) * key.height;
    m_contentBytes += uint64_t(key.width) * key.height * 4u;
    Content &content = m_contents[contentKey];
    content.texture = texture;
    content.width = key.width;
    content.height = key.height;
    content.created = m_frame;
    attach(binding, contentKey, content);
    if (dumpDirectory())
        dump(key);
    return texture;
}

SDL_GPUTexture *GsTextureCache::takeTexture(uint32_t width, uint32_t height, std::string &error) {
    const auto spare = std::find_if(m_spare.begin(), m_spare.end(), [&](const Content &candidate) {
        return candidate.width == width && candidate.height == height;
    });
    if (spare != m_spare.end()) {
        SDL_GPUTexture *texture = spare->texture;
        *spare = m_spare.back();
        m_spare.pop_back();
        return texture;
    }
    return m_device.createTexture(width, height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER,
                                  error);
}

bool GsTextureCache::uploadCells(const GsTextureKey &key, SDL_GPUTexture *texture, const GsRegion &region, bool fresh,
                                 std::string &error) {
    if (gsIsIndexedPsm(key.psm))
        buildPalette(key);
    const GsGpuStream::Staging staging =
        m_stream.upload(texture, region.x0, region.y0, region.width(), region.height(), fresh, error);
    if (!staging.data)
        return false;
    expand(key, region, staging.data, staging.rowBytes);
    return true;
}

uint64_t GsTextureCache::buildPalette(const GsTextureKey &key) {
    const Texa texa(key.texa);
    const uint32_t entries = isFourBit(key.psm) ? 16u : 256u;
    const uint32_t bufferWidth = clutBufferWidth(key);
    const bool sixteen = isSixteenBit(key.cpsm);
    const bool wide = key.cpsm == GS_PSM_CT32 || key.cpsm == GS_PSM_CT24;
    if (entries == 256u && wide && key.csm == 0u && (key.csa & 15u) == 0u && key.texclut <= 1u) {
        // The usual palette, 16x16 at the start of its buffer: four blocks.
        std::array<uint32_t, 256> image;
        const GsBlockLayout &layout = gsBlockLayout(GS_PSM_CT32);
        for (uint32_t block = 0u; block < 4u; ++block) {
            const uint32_t column = block & 1u, row = block >> 1u;
            const uint32_t place = (key.cbp + layout.place[row * layout.columns + column]) % kGsBlockCount;
            gsReadBlock32(m_vram.data() + size_t(place) * kGsBlockBytes, image.data() + row * 128u + column * 8u, 16u);
        }
        for (uint32_t index = 0u; index < 256u; ++index)
            m_palette[index] = image[swizzleClutIndexCsm1(index)];
        if (key.cpsm == GS_PSM_CT24)
            for (uint32_t &entry : m_palette)
                entry = texa.from24(entry);
    } else {
        for (uint32_t index = 0u; index < entries; ++index) {
            const ClutPosition at = clutPosition(index, key);
            const uint32_t value = m_vram.read(key.cpsm, key.cbp, bufferWidth, at.x, at.y);
            m_palette[index] = sixteen ? texa.from16(value) : key.cpsm == GS_PSM_CT24 ? texa.from24(value) : value;
        }
    }
    uint64_t hash = entries;
    for (uint32_t index = 0u; index < entries; index += 2u)
        hash = BlockHash::round(hash, m_palette[index] | (uint64_t(m_palette[index + 1u]) << 32u));
    return BlockHash::avalanche(hash);
}

void GsTextureCache::expand(const GsTextureKey &key, const GsRegion &region, uint8_t *out, uint32_t rowBytes) {
    const Texa texa(key.texa);
    const GsBlockLayout &layout = gsBlockLayout(key.psm);
    const uint32_t pagesPerRow = layout.pagesPerRow(key.tbw);
    const uint32_t firstBlock = region.x0 / layout.width, lastBlock = (region.x1 - 1u) / layout.width;
    const uint32_t stride = (lastBlock - firstBlock + 1u) * layout.width;
    // One row of blocks at a time goes through here: the destination is
    // staging memory, which wants whole rows in order.
    m_rows.resize(size_t(stride) * layout.height);
    uint8_t indices[512];
    uint16_t halves[128];
    for (uint32_t blockY = region.y0 / layout.height; blockY * layout.height < region.y1; ++blockY) {
        for (uint32_t blockX = firstBlock; blockX <= lastBlock; ++blockX) {
            const uint32_t cell = (blockY / layout.rows) * pagesPerRow + blockX / layout.columns;
            const uint32_t place = layout.place[(blockY % layout.rows) * layout.columns + blockX % layout.columns];
            const uint8_t *block =
                m_vram.data() + size_t((key.tbp0 + cell * kGsBlocksPerPage + place) % kGsBlockCount) * kGsBlockBytes;
            uint32_t *to = m_rows.data() + (blockX - firstBlock) * layout.width;
            const auto each = [&](auto &&color) {
                for (uint32_t y = 0u; y < layout.height; ++y)
                    for (uint32_t x = 0u; x < layout.width; ++x)
                        color(to[y * stride + x], y * layout.width + x);
            };
            switch (key.psm) {
            case GS_PSM_T8:
                gsReadBlock8(block, indices, 16u);
                each([&](uint32_t &texel, uint32_t index) { texel = m_palette[indices[index]]; });
                break;
            case GS_PSM_T4:
                gsReadBlock4(block, indices, 32u);
                each([&](uint32_t &texel, uint32_t index) { texel = m_palette[indices[index]]; });
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                gsReadBlock16(block, halves, 16u);
                each([&](uint32_t &texel, uint32_t index) { texel = texa.from16(halves[index]); });
                break;
            default: {
                gsReadBlock32(block, to, stride);
                // The formats that ride in 32-bit pixels: an index in the
                // upper byte, or colour with no alpha of its own.
                const uint32_t shift = key.psm == GS_PSM_T4HH ? 28u : 24u;
                const uint32_t mask = key.psm == GS_PSM_T8H ? 255u : 15u;
                if (gsIsIndexedPsm(key.psm))
                    each([&](uint32_t &texel, uint32_t) { texel = m_palette[(texel >> shift) & mask]; });
                else if (key.psm == GS_PSM_CT24 || key.psm == GS_PSM_Z24)
                    each([&](uint32_t &texel, uint32_t) { texel = texa.from24(texel); });
                break;
            }
            }
        }
        const uint32_t top = std::max(region.y0, blockY * layout.height);
        const uint32_t bottom = std::min(region.y1, (blockY + 1u) * layout.height);
        for (uint32_t y = top; y < bottom; ++y)
            std::memcpy(out + size_t(y - region.y0) * rowBytes,
                        m_rows.data() + size_t(y % layout.height) * stride + (region.x0 - firstBlock * layout.width),
                        size_t(region.width()) * 4u);
    }
}

SDL_GPUTexture *GsTextureCache::paletteTexture(uint64_t hash, std::string &error) {
    Palette &palette = m_palettes[hash];
    palette.lastUsed = m_frame;
    if (palette.texture)
        return palette.texture;
    palette.texture = m_device.createTexture(256u, 1u, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
    const GsGpuStream::Staging staging =
        palette.texture ? m_stream.upload(palette.texture, 0u, 0u, 256u, 1u, true, error) : GsGpuStream::Staging{};
    if (!staging.data) {
        m_stream.retire(palette.texture);
        m_palettes.erase(hash);
        return nullptr;
    }
    std::memcpy(staging.data, m_palette.data(), sizeof(m_palette));
    return palette.texture;
}

bool GsTextureCache::expandFromTarget(const GsTextureKey &key, Binding &binding, bool &handled, std::string &error) {
    handled = false;
    const GsBlockLayout &layout = gsBlockLayout(key.psm);
    const uint32_t pagesPerRow = layout.pagesPerRow(key.tbw);
    GsPageSet pages;
    for (const Cell &cell : binding.cells)
        pages |= pagesOf(cell);
    std::string viewError;
    GsSurface *target = m_targets.gather(pages, key.tbp0, std::max(pagesPerRow, 1u), viewError);
    if (!target)
        return true;

    SDL_GPUGraphicsPipeline *pipeline = m_device.screenPipeline(GsScreenShader::Index, error);
    SDL_GPUTexture *placement = pipeline ? m_device.placementTexture(key.psm, error) : nullptr;
    if (!placement)
        return false;
    buildPalette(key);
    SDL_GPUTexture *palette = paletteTexture(binding.palette, error);
    if (!palette)
        return false;

    GsRegion region{0u, 0u, key.width, key.height};
    if (!binding.own) {
        binding.own = m_device.createTexture(key.width, key.height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, error);
        if (!binding.own)
            return false;
    } else if (binding.ownPalette == binding.palette) {
        region.clear();
        for (size_t index = 0u; index < binding.cells.size(); ++index) {
            if (changed(binding.cells[index]) <= binding.ownChecked)
                continue;
            const uint32_t left = static_cast<uint32_t>(index % binding.columns) * layout.pageWidth();
            const uint32_t top = static_cast<uint32_t>(index / binding.columns) * layout.pageHeight();
            region.merge({left, top, std::min(left + layout.pageWidth(), key.width),
                          std::min(top + layout.pageHeight(), key.height)});
        }
    }
    if (!region.empty()) {
        GsGpuStream::Pass pass{};
        pass.pipeline = pipeline;
        pass.target = binding.own;
        pass.replacesTarget = region.width() == key.width && region.height() == key.height;
        pass.viewport = {0, 0, int(key.width), int(key.height)};
        pass.scissor = {int(region.x0), int(region.y0), int(region.width()), int(region.height())};
        pass.textures = {target->texture, palette, placement};
        pass.uniforms = {key.tbp0,
                         pagesPerRow,
                         static_cast<uint32_t>(std::countr_zero(layout.pageWidth())),
                         static_cast<uint32_t>(std::countr_zero(layout.pageHeight())),
                         target->base >> 5u,
                         target->bufferWidth,
                         target->scale};
        pass.uniformBytes = 32u;
        m_stream.pass(pass);
        ++m_stats.expandedFromTargets;
        m_stats.texelsUpdated += uint64_t(region.width()) * region.height();
    }
    for (uint32_t page = 0u; page < kGsPageCount; ++page)
        if (pages.test(page))
            m_targets.observe(page);
    // The shared contents, if any, are what the memory held before.
    binding.hashed = false;
    binding.checked = binding.ownChecked = m_targets.clock();
    binding.ownPalette = binding.palette;
    binding.shown = binding.own;
    handled = true;
    static const bool check = std::getenv("DQ8_GFX_CHECK_GPU_TEXTURES") != nullptr;
    if (check)
        checkAgainstCpu(key, binding);
    return true;
}

// DQ8_GFX_CHECK_GPU_TEXTURES=1 rebuilds every texture expandFromTarget made
// the other way, reading the target back, and reports texels that differ. It
// stalls on every readback, so it is for checking changes, not for play.
void GsTextureCache::checkAgainstCpu(const GsTextureKey &key, Binding &binding) {
    std::vector<uint8_t> gpu, cpu(size_t(key.width) * key.height * 4u);
    std::string error;
    GsPageSet pages;
    for (const Cell &cell : binding.cells)
        pages |= pagesOf(cell);
    if (!m_stream.play(error) || !m_device.downloadTexture(binding.own, key.width, key.height, gpu, error) ||
        !m_targets.resolve(pages, error)) {
        std::fprintf(stderr, "[texture-check] %s\n", error.c_str());
        return;
    }
    buildPalette(key);
    expand(key, {0u, 0u, key.width, key.height}, cpu.data(), key.width * 4u);
    uint64_t differing = 0u;
    for (size_t texel = 0u; texel < gpu.size(); texel += 4u)
        differing += std::memcmp(gpu.data() + texel, cpu.data() + texel, 4u) != 0;
    std::fprintf(stderr, "[texture-check] tbp=%05x psm=%02x %ux%u from target: %llu of %llu texels differ\n",
                 key.tbp0, key.psm, key.width, key.height, static_cast<unsigned long long>(differing),
                 static_cast<unsigned long long>(key.width) * key.height);
}

void GsTextureCache::endFrame() {
    ++m_frame;
    if (m_frame % kSweepFrames != 0u && m_contentBytes <= kContentBytesLimit)
        return;
    m_lastBinding = nullptr;

    // Over the limit, whatever was not used in the last while goes, however
    // long that has to be cut to.
    const auto idle = [this](uint64_t lastUsed, uint64_t limit) { return lastUsed + limit < m_frame; };
    uint64_t limit = kIdleFrames;
    uint64_t bytes = 0u;
    bool any = false;
    do {
        bytes = m_contentBytes;
        for (auto &[key, content] : m_contents) {
            const bool brief = content.created == content.lastUsed;
            content.dropped = idle(content.lastUsed, brief ? std::min(kBriefFrames, limit) : limit);
            if (content.dropped)
                bytes -= uint64_t(content.width) * content.height * 4u;
            any = any || content.dropped;
        }
        limit /= 2u;
    } while (bytes > kContentBytesLimit && limit != 0u);

    std::erase_if(m_bindings, [&](auto &entry) {
        Binding &binding = entry.second;
        if (binding.content && binding.content->dropped) {
            if (binding.shown == binding.content->texture)
                binding.shown = nullptr;
            binding.content = nullptr;
        }
        if (!idle(binding.lastUsed, kIdleFrames))
            return false;
        if (binding.content)
            --binding.content->bindings;
        m_stream.retire(binding.own);
        return true;
    });
    if (any)
        std::erase_if(m_contents, [&](auto &entry) {
            Content &content = entry.second;
            if (!content.dropped)
                return false;
            if (m_spare.size() < kSpareLimit)
                m_spare.push_back(content);
            else
                m_stream.retire(content.texture);
            ++m_stats.evictions;
            return true;
        });
    else if (!m_spare.empty()) {
        m_stream.retire(m_spare.back().texture);
        m_spare.pop_back();
    }
    m_contentBytes = bytes;
    std::erase_if(m_palettes, [&](auto &entry) {
        if (!idle(entry.second.lastUsed, kIdleFrames))
            return false;
        m_stream.retire(entry.second.texture);
        return true;
    });
}

// DQ8_GFX_DUMP_TEXTURES names a directory to write every texture to as it is
// built. Expansion is where PSM, CLUT and TEXA all meet, so "is the texture
// wrong or is the shader wrong" is the first question every texturing bug asks.
void GsTextureCache::dump(const GsTextureKey &key) {
    // Named by contents, not by address: that is the name a replacement pack
    // would use, so a dump doubles as the pack's index. The hash is over the
    // raw texels row by row, and separately over the palette window, so art
    // keeps its name while its palette is animated.
    uint64_t texels = nameStep(nameStep(nameStep(kNameSeed, key.width), key.height), key.psm);
    const bool words = key.psm == GS_PSM_CT32 || key.psm == GS_PSM_Z32;
    const bool bytes = key.psm == GS_PSM_T8 || key.psm == GS_PSM_T8H;
    const bool nibbles = key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH;
    std::vector<uint8_t> row(size_t(key.width) * 4u + 8u);
    for (uint32_t y = 0u; y < key.height; ++y) {
        std::fill(row.begin(), row.end(), 0u);
        for (uint32_t x = 0u; x < key.width; ++x) {
            const uint32_t raw = m_vram.read(key.psm, key.tbp0, key.tbw, x, y);
            if (words)
                std::memcpy(row.data() + size_t(x) * 4u, &raw, 4u);
            else if (bytes)
                row[x] = static_cast<uint8_t>(raw);
            else if (nibbles)
                row[x / 2u] |= static_cast<uint8_t>(raw << ((x & 1u) * 4u));
            else
                texels = nameStep(texels, raw);
        }
        if (words || bytes || nibbles)
            texels = nameBytes(texels, row.data(), words ? size_t(key.width) * 4u : bytes ? key.width : (key.width + 1u) / 2u);
    }
    uint64_t clut = 0u;
    if (gsIsIndexedPsm(key.psm)) {
        clut = nameStep(nameStep(kNameSeed, key.cpsm), key.csm);
        const uint32_t entries = isFourBit(key.psm) ? 16u : isSixteenBit(key.cpsm) ? 512u : 256u;
        for (uint32_t index = 0u; index < entries; ++index) {
            const ClutPosition at = clutPosition(index, key);
            clut = nameStep(clut, m_vram.read(key.cpsm, key.cbp, clutBufferWidth(key), at.x, at.y));
        }
    }

    std::vector<uint8_t> rgba(size_t(key.width) * key.height * 4u);
    expand(key, {0u, 0u, key.width, key.height}, rgba.data(), key.width * 4u);
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%016llx_%016llx_%ux%u_psm%02x.ppm", dumpDirectory(),
                  static_cast<unsigned long long>(texels), static_cast<unsigned long long>(clut), key.width,
                  key.height, key.psm);
    std::FILE *file = std::fopen(path, "wb");
    if (!file)
        return;
    std::fprintf(file, "P6\n%u %u\n255\n", key.width, key.height);
    uint64_t opaque = 0u, nonBlack = 0u;
    for (size_t texel = 0u; texel < rgba.size(); texel += 4u) {
        std::fwrite(rgba.data() + texel, 1u, 3u, file);
        nonBlack += (rgba[texel] | rgba[texel + 1u] | rgba[texel + 2u]) != 0u;
        opaque += rgba[texel + 3u] != 0u;
    }
    std::fclose(file);
    std::fprintf(stderr,
                 "[texture %llu] id=%016llx/%016llx tbp0=%04x psm=%02x %ux%u cbp=%04x cpsm=%02x csa=%u "
                 "non-black=%llu alpha>0=%llu\n",
                 static_cast<unsigned long long>(m_stats.builds), static_cast<unsigned long long>(texels),
                 static_cast<unsigned long long>(clut), key.tbp0, key.psm, key.width, key.height, key.cbp, key.cpsm,
                 key.csa, static_cast<unsigned long long>(nonBlack), static_cast<unsigned long long>(opaque));
}

} // namespace dq8::gfx
