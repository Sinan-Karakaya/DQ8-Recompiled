// Texture cache: GS texture regions expanded to RGBA8 GPU textures.
//
// Everything the GS can put in front of the texture unit ends up as one
// R8G8B8A8 texture here -- indexed formats resolved through their CLUT, 16-bit
// formats expanded, TEXA applied. The fragment shader then only has to deal
// with wrapping and filtering, not with PSM variety.
//
// Two levels. A binding is what a draw names: an address, a format, a palette.
// It remembers which blocks of local memory it reads, so a glance at their
// versions tells whether anything changed. Behind it is a texture found by its
// contents, because games stream textures through a small part of local memory
// and send the same ones again every frame: whatever address they land at, and
// however often, they are expanded once.
//
// Indexed textures whose texels a render target holds are expanded on the GPU
// from that target. Those belong to their binding and are redone in place.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace dq8::gfx {

class GsGpuStream;
class SdlGpuDevice;

struct GsTextureKey {
    uint32_t tbp0 = 0u;
    uint32_t tbw = 1u;
    uint32_t psm = 0u;
    uint32_t width = 1u;
    uint32_t height = 1u;
    uint32_t cbp = 0u;
    uint32_t cpsm = 0u;
    uint32_t csm = 0u;
    uint32_t csa = 0u;
    // TA0 | AEM << 8 | TA1 << 16: part of the key because TEXA decides the
    // alpha of every texel in a 16- or 24-bit format.
    uint32_t texa = 0u;
    // CBW | COU << 8 | COV << 16, which addresses a CSM2 palette.
    uint32_t texclut = 0u;

    bool operator==(const GsTextureKey &other) const = default;
};

struct GsTextureKeyHash {
    size_t operator()(const GsTextureKey &key) const;
};

struct GsTextureCacheStats {
    uint64_t lookups = 0u;
    // Nothing the texture reads had changed.
    uint64_t hits = 0u;
    // Something had, to contents already expanded before.
    uint64_t contentHits = 0u;
    uint64_t builds = 0u;
    // Page cells expanded again in place, and the texels that cost.
    uint64_t partialUpdates = 0u;
    uint64_t texelsUpdated = 0u;
    uint64_t texelsExpanded = 0u;
    uint64_t evictions = 0u;
    // Indexed textures built on the GPU from a render target's texels.
    uint64_t expandedFromTargets = 0u;
    // Textures that needed a render target or a palette read back: a stall.
    uint64_t readbacks = 0u;

    double hitRate() const {
        return lookups == 0u ? 0.0
                             : static_cast<double>(hits + contentHits) / static_cast<double>(lookups);
    }
};

class GsTextureCache {
public:
    GsTextureCache(SdlGpuDevice &device, GsGpuStream &stream, GsVram &vram, GsTargetCache &targets);
    ~GsTextureCache();

    GsTextureCache(const GsTextureCache &) = delete;
    GsTextureCache &operator=(const GsTextureCache &) = delete;

    void reset();

    // The GPU texture for this draw state's TEX0/TEXA/TEXCLUT, brought up to
    // date in stream order: draws recorded before see what it was. Null on
    // failure, with `error` filled.
    SDL_GPUTexture *acquire(const GSDrawState &state, std::string &error);
    // The same if it needs no work at all, else null.
    SDL_GPUTexture *current(const GSDrawState &state);
    // Every page of local memory it reads, those of its palette included.
    const std::vector<uint16_t> &pages(const GSDrawState &state) { return bindingFor(keyFor(state)).pages; }
    // Local memory has all of it, so acquire() has nothing to read back.
    bool inMemory(const GSDrawState &state);

    // Once per presented frame, with the stream played: lets go of textures
    // not used for a while.
    void endFrame();

    const GsTextureCacheStats &stats() const { return m_stats; }
    void resetStats() { m_stats = {}; }
    size_t size() const { return m_contents.size(); }

private:
    // The part of a texture in one page-sized cell of its buffer.
    struct Cell {
        uint32_t first = 0u;   // block the cell starts at
        uint32_t blocks = 0u;  // the ones read, counted from there
        uint64_t hash = 0u;
    };
    struct ContentKey {
        uint64_t texels = 0u;
        uint64_t palette = 0u;  // or TEXA, for a format without one
        uint64_t shape = 0u;

        bool operator==(const ContentKey &other) const = default;
    };
    struct ContentKeyHash {
        size_t operator()(const ContentKey &key) const {
            return static_cast<size_t>(key.texels ^ (key.palette * 0x9e3779b97f4a7c15ull) ^ key.shape);
        }
    };
    struct Content {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        uint32_t bindings = 0u;
        uint64_t created = 0u, lastUsed = 0u;  // frames
        bool dropped = false;
    };
    struct PageBlocks {
        uint32_t page = 0u;
        uint32_t blocks = 0u;
    };
    struct Binding {
        std::vector<Cell> cells;  // in reading order, so equal contents hash alike
        uint32_t columns = 1u;
        std::vector<PageBlocks> palettePages;
        std::vector<uint16_t> pages;
        // GsTargetCache::clock() when everything below was last right.
        uint64_t checked = 0u;
        bool hashed = false, paletteHashed = false;
        uint64_t palette = 0u;
        ContentKey contentKey{};
        Content *content = nullptr;
        // Built on the GPU, and whether it is what the binding shows now.
        SDL_GPUTexture *own = nullptr;
        uint64_t ownPalette = 0u;
        uint64_t ownChecked = 0u;
        SDL_GPUTexture *shown = nullptr;
        uint64_t lastUsed = 0u;
    };
    struct Palette {
        SDL_GPUTexture *texture = nullptr;
        uint64_t lastUsed = 0u;
    };

    Binding &bindingFor(const GsTextureKey &key);
    bool unchanged(Binding &binding);
    uint64_t changed(const Cell &cell) const;
    bool inMemory(const Cell &cell) const;
    bool paletteInMemory(const GsTextureKey &key, const Binding &binding) const;
    static GsPageSet pagesOf(const Cell &cell);
    uint64_t hashOf(const Cell &cell) const;
    void attach(Binding &binding, const ContentKey &key, Content &content);
    // Fills m_palette with final RGBA entries; returns their hash.
    uint64_t buildPalette(const GsTextureKey &key);
    // Writes a rectangle of the texture as RGBA8 rows.
    void expand(const GsTextureKey &key, const GsRegion &region, uint8_t *out, uint32_t rowBytes);
    bool uploadCells(const GsTextureKey &key, SDL_GPUTexture *texture, const GsRegion &region, bool fresh,
                     std::string &error);
    bool expandFromTarget(const GsTextureKey &key, Binding &binding, bool &handled, std::string &error);
    SDL_GPUTexture *paletteTexture(uint64_t hash, std::string &error);
    SDL_GPUTexture *takeTexture(uint32_t width, uint32_t height, std::string &error);
    void dump(const GsTextureKey &key);
    void checkAgainstCpu(const GsTextureKey &key, Binding &binding);
    static GsTextureKey keyFor(const GSDrawState &state);

    SdlGpuDevice &m_device;
    GsGpuStream &m_stream;
    GsVram &m_vram;
    GsTargetCache &m_targets;
    std::unordered_map<GsTextureKey, Binding, GsTextureKeyHash> m_bindings;
    std::unordered_map<ContentKey, Content, ContentKeyHash> m_contents;
    std::unordered_map<uint64_t, Palette> m_palettes;
    // Textures of dropped contents, for the next one of their size.
    std::vector<Content> m_spare;
    uint64_t m_contentBytes = 0u;
    uint64_t m_frame = 1u;
    // Consecutive draws mostly name the same texture.
    GsTextureKey m_lastKey{};
    Binding *m_lastBinding = nullptr;
    std::array<uint32_t, 256> m_palette{};
    std::vector<uint32_t> m_rows;
    GsTextureCacheStats m_stats{};
};

} // namespace dq8::gfx
