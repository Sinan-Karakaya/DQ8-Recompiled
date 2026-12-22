// Texture cache: GS texture regions expanded to RGBA8 GPU textures.
//
// Everything the GS can put in front of the texture unit ends up as one
// R8G8B8A8 texture here -- indexed formats resolved through their CLUT, 16-bit
// formats expanded, TEXA applied. The fragment shader then only has to deal
// with wrapping and filtering, not with PSM variety.
//
// Entries are keyed on everything that changes the texels, and invalidated by
// local-memory page, so transfers refresh only affected texels on next use.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dq8::gfx {

class SdlGpuDevice;
class GsTargetCache;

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

// Content identity independent of the cache address. Separate texel and CLUT
// hashes let replacements match base art across palette animation.
struct GsTextureIdentity {
    uint64_t texels = 0u;
    uint64_t clut = 0u;  // zero when the format is not indexed

    bool operator==(const GsTextureIdentity &other) const = default;
};

// What an expanded texture shows, whatever address it is read from. TEXA is
// not in the palette's hash.
struct GsTextureContentKey {
    GsTextureIdentity identity;
    uint32_t texa = 0u;

    bool operator==(const GsTextureContentKey &other) const = default;
};

struct GsTextureContentKeyHash {
    size_t operator()(const GsTextureContentKey &key) const;
};

struct GsTextureCacheStats {
    uint64_t lookups = 0u;
    uint64_t hits = 0u;
    uint64_t builds = 0u;
    uint64_t invalidations = 0u;
    uint64_t invalidationsFromHostWrite = 0u;
    uint64_t invalidationsFromDraw = 0u;
    // Entries kept and patched in place rather than discarded, and the texels
    // that cost. The difference between this and texelsExpanded is the whole
    // point: a movie writing tiles into a texture should not re-expand the
    // texture.
    uint64_t partialUpdates = 0u;
    uint64_t texelsUpdated = 0u;
    // Updates answered by a texture already on the GPU, and texels sent to it.
    uint64_t contentHits = 0u;
    uint64_t texelsUploaded = 0u;
    uint64_t evictions = 0u;
    uint64_t texelsExpanded = 0u;
    // Textures sourced from a region a render target owns. Correct, but the
    // resolve costs the extra detail a scaled target holds.
    uint64_t renderTargetSources = 0u;
    // Of those, 8-bit indexed ones built on the GPU from the target itself.
    uint64_t expandedFromTargets = 0u;

    double hitRate() const {
        return lookups == 0u ? 0.0
                             : static_cast<double>(hits) / static_cast<double>(lookups);
    }
};

class GsTextureCache {
public:
    GsTextureCache(SdlGpuDevice &device, GsVram &vram, GsTargetCache &targets);
    ~GsTextureCache();

    GsTextureCache(const GsTextureCache &) = delete;
    GsTextureCache &operator=(const GsTextureCache &) = delete;

    void reset();

    // Returns the GPU texture for this draw state's TEX0/TEXA/TEXCLUT, building
    // it from local memory on a miss. Null on failure, with `error` filled.
    // `queue`: the caller's queue of draws the texture is for.
    SDL_GPUTexture *acquire(const GSDrawState &state, uint64_t queue, std::string &error);

    // True when acquiring this texture would change one that draws in the
    // given queue already hold. Reads local memory: no queued draw may still
    // owe the texture content.
    bool changeAffectsQueue(const GSDrawState &state, uint64_t queue, std::string &error);

    // Once per frame, with no draw queued: releases textures long unused.
    void endFrame();

    // Why a range of local memory stopped being trustworthy. Kept apart
    // because the two have very different fixes: a host write really did
    // change the texels, whereas a draw only wrote pixels that may share pages
    // with a texture and often leaves its content identical.
    enum class InvalidationSource { HostWrite, Draw };

    // Marks entries stale; repeated tile writes coalesce until the next acquire.
    void invalidate(const GsPageSet &pages, InvalidationSource source, uint32_t lanes = kGsAllBytes);

    const GsTextureCacheStats &stats() const { return m_stats; }
    void resetStats() { m_stats = {}; }
    size_t size() const { return m_entries.size(); }

    // True when the next miss would clear the cache. Callers holding texture
    // pointers -- a queued draw does -- must retire them before that happens.
    bool evictionImminent() const;

    // Pages a draw state's texture would be built from, so a caller can tell
    // whether queued work still owes it content.
    GsPageSet sourcePagesFor(const GSDrawState &state) const;

private:
    // One texture on the GPU for all the addresses that show the same picture.
    // Never changed once made.
    struct Content {
        SDL_GPUTexture *texture = nullptr;
        uint64_t bytes = 0u;
        uint32_t users = 0u; // entries showing it
        uint64_t usedFrame = 0u;
    };

    struct Entry {
        // The texture shown: `content` when set, else `own`, which only this
        // entry uses and which is changed in place.
        SDL_GPUTexture *own = nullptr;
        Content *content = nullptr;
        // Texture pages and palette pages apart, because what a write to each
        // one means is different: a texel write changes what the texture
        // shows, a palette write only might. regionForPages maps texel pages;
        // it has no answer for a palette page, and treating "no answer" as
        // "untrustworthy" was dropping textures on every palette rewrite.
        GsPageSet texelPages;
        GsPageSet clutPages;
        GsTextureIdentity identity;
        // Texels a host write has invalidated but which have not been
        // re-expanded yet. Empty means the texture is current.
        GsRegion dirty;
        GsPageSet dirtyPages;
        // A palette page was written. On next use the palette window is
        // re-hashed; when it is unchanged -- the common case, a game
        // re-uploading the same CLUT every frame -- nothing else happens.
        bool clutDirty = false;
        // Set when a refresh saw the palette actually change and cleared by
        // the next whole-texture upload. The texel hash cannot see a palette
        // change (it hashes indices), so this is what stops an unchanged-
        // indices texture from skipping an upload it needs.
        bool clutUploadPending = false;
        // When a draw last took `own`: SdlGpuDevice::serial(), the queue that
        // draw went to, and the frame.
        uint64_t ownSerial = 0u;
        uint64_t ownQueue = 0u;
        uint64_t ownFrame = 0u;
        // `own` is a colour target too, so it can be built on the GPU.
        bool renderable = false;
    };

    bool build(const GsTextureKey &key, Entry &entry, std::string &error);
    bool resolveSource(const GsTextureKey &key, const GsRegion &region, std::string &error);
    // Pages a palette read needs current in local memory.
    void markClutReads(const GsTextureKey &key, GsPageSet &pages) const;
    // An 8-bit indexed texture whose texels a native CT32 target holds is
    // built on the GPU from that target rather than read back; `handled`
    // stays false when the texture is not one of those.
    bool expandFromTarget(const GsTextureKey &key, Entry &entry, GsRegion region, bool &handled,
                          std::string &error);
    // Fills m_clutRgba with the texture's palette as final RGBA.
    void buildPalette(const GsTextureKey &key);
    void checkAgainstCpu(const GsTextureKey &key, Entry &entry, const GsRegion &region);
    SDL_GPUTexture *createTexture(const GsTextureKey &key, SDL_GPUTextureUsageFlags usage, std::string &error);
    void setContent(Entry &entry, Content *content);
    bool findDirty(const GsTextureKey &key, Entry &entry, std::string &error);
    bool share(const GsTextureKey &key, Entry &entry, bool &settled, std::string &error);
    // Brings the entry up to date: from a texture that already shows the same,
    // else re-expanding and re-uploading only `entry.dirty`.
    bool update(const GsTextureKey &key, Entry &entry, std::string &error);
    // Re-hashes the palette window after a write to a palette page, and
    // schedules a whole-texture re-expand when it really changed.
    void refreshClut(const GsTextureKey &key, Entry &entry);
    // Hash of the palette window this texture's indices resolve into.
    uint64_t hashClutWindow(const GsTextureKey &key) const;
    uint64_t readTexels(const GsTextureKey &key, const GsRegion &region);
    void expand(const GsTextureKey &key, uint8_t *out);
    bool uploadRegion(const GsTextureKey &key, SDL_GPUTexture *texture, const GsRegion &region, bool early,
                      std::string &error);
    void markSourcePages(const GsTextureKey &key, GsPageSet &pages) const;
    void markTexelPages(const GsTextureKey &key, GsPageSet &pages) const;
    void markClutPages(const GsTextureKey &key, GsPageSet &pages) const;
    // Which texels of a texture a set of local-memory pages covers.
    GsRegion regionForPages(const GsTextureKey &key, const GsPageSet &pages) const;
    static GsTextureKey keyFor(const GSDrawState &state);

    SdlGpuDevice &m_device;
    GsVram &m_vram;
    GsTargetCache &m_targets;
    std::unordered_map<GsTextureKey, Entry, GsTextureKeyHash> m_entries;
    std::unordered_map<GsTextureContentKey, Content, GsTextureContentKeyHash> m_contents;
    // Contents seen once (their hashes): the second time makes a Content.
    std::unordered_set<uint64_t> m_seen;
    uint64_t m_frame = 0u;
    // sourcePagesFor's last answer: consecutive draws nearly always share a
    // texture, and the page walk runs twice for each of them.
    mutable GsTextureKey m_lastSourceKey{};
    mutable GsPageSet m_lastSourcePages{};
    mutable bool m_lastSourceValid = false;
    // readTexels' result, whether it is a whole texture that share() left to
    // its caller, its scratch, and the palette as final RGBA.
    std::vector<uint8_t> m_raw;
    bool m_rawWhole = false;
    std::vector<uint32_t> m_words;
    std::vector<uint32_t> m_clutRgba;

    GsTextureCacheStats m_stats{};
};

} // namespace dq8::gfx
