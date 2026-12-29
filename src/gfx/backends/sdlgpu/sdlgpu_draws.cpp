#include "gfx/backends/sdlgpu/sdlgpu_draws.h"

#include "gfx/backends/sdlgpu/sdlgpu_stream.h"
#include "gfx/backends/sdlgpu/sdlgpu_textures.h"
#include "gfx/gs/gs_blocks.h"
#include "gfx/gs/gs_state.h"
#include "gfx/gs/gs_transfer.h"
#include "gfx/gs/gs_vram.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dq8::gfx {

namespace {

// SDL3 GPU normalises every backend onto a Y-up clip space, so a GS window
// coordinate (Y down from the top-left) is flipped on the way out of the
// vertex shader. Verified by sdlgpu_raster_tests' orientation case, which
// fails loudly rather than mirroring the image if this is wrong.
constexpr float kClipYDirection = -1.0f;

// GS samples at integer window coordinates; the host samples at n + 0.5.
// Without this shift, bilinear copies mix adjacent texels and corrupt the
// channel-shuffle passes which reinterpret framebuffer pixels as CT16.
constexpr float kSampleOffset = 0.5f;

// Enough recorded work to start the GPU on while the CPU goes on: at the next
// change of target, where the render pass ends anyway, or regardless.
constexpr size_t kDrawsPerList = 256u;
constexpr size_t kMostDrawsPerList = 1024u;

// A GPU copies this many pixels in the time that one more pass costs. The
// buffer DQ8 blurs its light in has fewer, up to a scale of 4.
constexpr uint32_t kPixelsForAPass = 600'000u;

constexpr size_t kScratchLimit = 16u;
constexpr size_t kCopyMapLimit = 32u;
constexpr uint32_t kCopyMapPixels = 512u * 512u;

uint32_t depthMaximumForPsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return 0xffffu;
    case GS_PSM_Z24:
        return 0xffffffu;
    case GS_PSM_Z32:
    default:
        return 0xffffffffu;
    }
}

// FBMSK masks individual bits; a host colour write mask is per channel. A
// channel is dropped only when every one of its bits is masked, and a partial
// mask is counted so a scene that depends on one is visible in the stats.
uint8_t colorWriteMaskFromFbmsk(uint32_t fbmsk, bool &partial) {
    static constexpr std::array<uint8_t, 4> kFlags{SDL_GPU_COLORCOMPONENT_R, SDL_GPU_COLORCOMPONENT_G,
                                                   SDL_GPU_COLORCOMPONENT_B, SDL_GPU_COLORCOMPONENT_A};
    uint8_t mask = 0u;
    partial = false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t channel = (fbmsk >> (i * 8u)) & 0xffu;
        if (channel == 0xffu)
            continue;
        partial = partial || channel != 0u;
        mask |= kFlags[i];
    }
    return mask;
}

// ceil() without the library call it is on x86 before SSE4.1.
uint32_t roundUp(float value) {
    const auto whole = static_cast<uint32_t>(value);
    return whole + (static_cast<float>(whole) < value ? 1u : 0u);
}

// In this order a NaN gives `low` too.
float within(float value, uint32_t low, uint32_t high) {
    return std::max(static_cast<float>(low), std::min(value, static_cast<float>(high)));
}

// An 8-bit value as a fraction of 255. A frame has some 90,000 vertices of
// five each, enough for the division to show.
const std::array<float, 256> kUnit = [] {
    std::array<float, 256> values{};
    for (uint32_t i = 0u; i < values.size(); ++i)
        values[i] = static_cast<float>(i) / 255.0f;
    return values;
}();

// The alpha every vertex the GS would interpolate has, if a blend constant
// can carry it; else -1.
int32_t constantAlpha(const GsPrimitive &primitive) {
    const uint8_t alpha = primitive.vertices[primitive.vertexCount - 1u].a;
    if (alpha > 0x80u)
        return -1;
    if (primitive.state.prim.iip && primitive.state.prim.type != GS_PRIM_SPRITE)
        for (uint32_t i = 0u; i < primitive.vertexCount; ++i)
            if (primitive.vertices[i].a != alpha)
                return -1;
    return alpha;
}

struct SampledTexels {
    GsRegion native;  // what the GS reads
    GsRegion all;     // and what the shader does, between native pixels at a higher scale
};

// The texels a primitive samples, after wrapping. Exact for sprites, whose
// covered pixels are known; for the rest what their vertices span.
SampledTexels sampledTexels(const GsPrimitive &primitive, const GsRegion &window, uint32_t scale) {
    const GSDrawState &state = primitive.state;
    const GSContext &context = state.context;
    const auto &vertices = primitive.vertices;
    const uint32_t width = std::max<uint32_t>(state.textureWidth, 1u);
    const uint32_t height = std::max<uint32_t>(state.textureHeight, 1u);
    const SampledTexels everything{{0u, 0u, width, height}, {0u, 0u, width, height}};
    const bool sprite = state.prim.type == GS_PRIM_SPRITE;
    const bool uv = state.prim.fst;

    std::array<std::array<double, 3>, 2> texel{};
    for (uint32_t i = 0u; i < primitive.vertexCount; ++i) {
        if (uv) {
            texel[0][i] = vertices[i].u / 16.0;
            texel[1][i] = vertices[i].v / 16.0;
            continue;
        }
        // S/Q stays between the vertices' own only while Q keeps its sign. A
        // sprite has one Q, its second vertex's.
        const double q = vertices[sprite ? 1u : i].q;
        if (!(q * vertices[sprite ? 1u : 0u].q > 1.0e-12))
            return everything;
        texel[0][i] = vertices[i].s / q * width;
        texel[1][i] = vertices[i].t / q * height;
        if (!std::isfinite(texel[0][i]) || !std::isfinite(texel[1][i]))
            return everything;
    }

    // As the fragment shader samples above a scale of 1: a UV draw on the
    // native grid takes each GS pixel at its own position, any other bilinear
    // one filters the target's physical texels.
    const bool nativeGrid = scale > 1u && uv &&
        (!state.linearFilter || context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S);
    const bool physical = scale > 1u && state.linearFilter && !nativeGrid;

    // The span of sample positions along one axis, in texels.
    struct Span {
        double low, high;
    };
    const auto taps = [&](Span span, bool physicalTexels, uint32_t size, GsWrapMode mode, uint32_t minimum,
                          uint32_t maximum, uint32_t &first, uint32_t &end) {
        if (!uv) {
            // The shader divides in single precision.
            span.low -= 1.0 / 16.0;
            span.high += 1.0 / 16.0;
        }
        if (physicalTexels) {
            // The two physical texels about position * scale - 0.5. A copy at
            // 1:1 lands on one of them, leaving the other no weight.
            span.low = std::floor(std::floor(span.low * scale - 0.5) / scale);
            span.high = std::floor(std::ceil(span.high * scale - 0.5 - 1.0 / 256.0) / scale);
        } else if (state.linearFilter) {
            span.low = std::floor(span.low - 0.5);
            span.high = std::ceil(span.high - 0.5);
        } else {
            // The shader's point-sample bias.
            span.low = std::floor(span.low);
            span.high = std::floor(span.high + 1.0 / 256.0);
        }
        const double last = size - 1.0;
        switch (mode) {
        case kWrapRepeat: {
            const double turn = std::floor(span.low / size);
            span = turn == std::floor(span.high / size) ? Span{span.low - turn * size, span.high - turn * size}
                                                        : Span{0.0, last};
            break;
        }
        case kWrapRegionClamp:
            span.low = std::min(std::max(span.low, double(minimum)), double(maximum));
            span.high = std::min(std::max(span.high, double(minimum)), double(maximum));
            break;
        case kWrapRegionRepeat:
            span = {double(maximum), double(maximum | minimum)};
            break;
        case kWrapClamp:
            break;
        }
        first = static_cast<uint32_t>(std::clamp(span.low, 0.0, last));
        end = static_cast<uint32_t>(std::clamp(span.high, 0.0, last)) + 1u;
    };

    const GsClampState wrap = gsDecodeClamp(context.clamp);
    SampledTexels result;
    const auto axis = [&](const std::array<double, 3> &at, float GSVertex::*position, uint32_t offset, uint32_t clip0,
                          uint32_t clip1, uint32_t size, GsWrapMode mode, uint32_t minimum, uint32_t maximum,
                          uint32_t GsRegion::*first, uint32_t GsRegion::*end) {
        const auto [low, high] = std::minmax_element(at.begin(), at.begin() + primitive.vertexCount);
        Span native{*low, *high}, drawn = native;
        if (sprite) {
            // The vertex shader moves geometry half a host pixel, so host
            // pixel h is covered from h = ceil(x * scale) and samples the GS
            // position h / scale; a sprite's far edge is never sampled.
            const double p0 = vertices[0].*position - offset / 16.0, p1 = vertices[1].*position - offset / 16.0;
            const double from = std::max(std::ceil(std::min(p0, p1) * scale), double(clip0) * scale);
            const double to = std::min(std::ceil(std::max(p0, p1) * scale), double(clip1) * scale) - 1.0;
            if (from <= to) {
                const auto sample = [&](double pixel) { return at[0] + (at[1] - at[0]) * (pixel - p0) / (p1 - p0); };
                const auto span = [](double a, double b) { return Span{std::min(a, b), std::max(a, b)}; };
                native = span(sample(std::floor(from / scale)), sample(std::floor(to / scale)));
                drawn = nativeGrid ? native : span(sample(from / scale), sample(to / scale));
            }
        }
        taps(native, false, size, mode, minimum, maximum, result.native.*first, result.native.*end);
        if (scale > 1u)
            taps(drawn, physical, size, mode, minimum, maximum, result.all.*first, result.all.*end);
    };
    axis(texel[0], &GSVertex::x, context.xyoffset.ofx, window.x0, window.x1, width, wrap.wrapU, wrap.minU, wrap.maxU,
         &GsRegion::x0, &GsRegion::x1);
    axis(texel[1], &GSVertex::y, context.xyoffset.ofy, window.y0, window.y1, height, wrap.wrapV, wrap.minV, wrap.maxV,
         &GsRegion::y0, &GsRegion::y1);
    result.all.merge(result.native);
    return result;
}

// Texels past the end of a target's rows are in its next row of pages, as the
// GS addresses them: visit(pixels of the target, how far left and down they
// are of their texels).
template <class Visit>
void forEachBand(const GsSurface &surface, const GsRegion &texels, Visit &&visit) {
    for (uint32_t band = texels.x0 / surface.width; band * surface.width < texels.x1; ++band) {
        const uint32_t left = band * surface.width, down = band * surface.cellHeight;
        const GsRegion part{std::max(texels.x0, left) - left, texels.y0 + down,
                            std::min(texels.x1 - left, surface.width), texels.y1 + down};
        visit(part.intersection(surface.wholeRegion()), left, down);
    }
}

// The height a target needs to have all of these texels.
uint32_t rowsFor(const GsRegion &texels, uint32_t width, uint32_t cellHeight) {
    return texels.y1 + (texels.x1 - 1u) / width * cellHeight;
}

bool spansMeet(const GsSurface &a, const GsSurface &b) {
    const uint32_t first = a.base >> 5u, second = b.base >> 5u;
    return (second + kGsPageCount - first) % kGsPageCount < a.rows() * a.bufferWidth ||
           (first + kGsPageCount - second) % kGsPageCount < b.rows() * b.bufferWidth;
}

// Where each 32-bit word of a page shows in a CT32 page: x | y << 8.
const std::array<uint16_t, kGsPageBytes / 4u> &wordPixels() {
    static const auto table = [] {
        std::array<uint16_t, kGsPageBytes / 4u> pixels{};
        const GsBlockLayout &layout = gsBlockLayout(GS_PSM_CT32);
        for (uint32_t y = 0u; y < 32u; ++y)
            for (uint32_t x = 0u; x < 64u; ++x)
                pixels[layout.place[(y / 8u) * 8u + x / 8u] * 64u + gsPixelPlace(GS_PSM_CT32, x % 8u, y % 8u).word] =
                    static_cast<uint16_t>(x | (y << 8u));
        return pixels;
    }();
    return table;
}

// DQ8_GFX_TRACE_BATCHES prints one line per draw call: which target, which
// pipeline state, how much geometry. The question it answers is "why is this
// buffer empty" -- either nothing targets it, or something does and is being
// rejected by a test.
bool traceEnabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("DQ8_GFX_TRACE_BATCHES");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

} // namespace

// Which source byte a local copy puts in each byte of the target, and where.
struct GsDrawRecorder::CopyMap {
    std::array<uint32_t, 12> key{};
    GsRegion source, destination;  // pixels of the two surfaces
    // Null if the GPU cannot do this one.
    SDL_GPUTexture *texture = nullptr;
    uint64_t lastUsed = 0u;
};

GsDrawRecorder::GsDrawRecorder(SdlGpuDevice &device, GsGpuStream &stream, GsTargetCache &targets,
                               GsTextureCache &textures, SdlGpuStats &stats)
    : m_device(device), m_stream(stream), m_targets(targets), m_textures(textures), m_stats(stats) {}

GsDrawRecorder::~GsDrawRecorder() {
    reset();
}

void GsDrawRecorder::reset() {
    m_draw = {};
    m_edges.clear();
    m_stream.dropUnclaimedVertices();
    m_stream.retire(m_placeholder);
    m_placeholder = nullptr;
    for (const Scratch &entry : m_scratch)
        m_stream.retire(entry.texture);
    m_scratch.clear();
    for (const CopyMap &map : m_copyMaps)
        m_stream.retire(map.texture);
    m_copyMaps.clear();
}

// ---------------------------------------------------------------------------
// Primitives
// ---------------------------------------------------------------------------

GsDrawRecorder::Window GsDrawRecorder::windowFor(const GSDrawState &state, bool framebufferFetch) {
    const GSContext &context = state.context;
    const GSScissorReg &scissor = context.scissor;
    Window window;
    if (!gsIsColorFramePsm(context.frame.psm) || state.prim.type > GS_PRIM_SPRITE || scissor.x0 > scissor.x1 ||
        scissor.y0 > scissor.y1)
        return window;
    const uint32_t width = std::clamp(context.frame.fbw, 1u, GsCells::kColumns) * 64u;
    window.region = {scissor.x0, scissor.y0, std::min(scissor.x1 + 1u, width), scissor.y1 + 1u};
    window.offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
    window.offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
    // A constant factor leaves the shader free to store the original alpha.
    window.foldsAlpha = !framebufferFetch && state.prim.abe &&
                        gsDecodeAlpha(context.alpha).c == kBlendAlphaSource &&
                        (!state.prim.tme || context.tex0.tcc == 0u);
    return window;
}

// The GS pixels a primitive can write: exactly, but for the shape of a
// triangle. The vertex shader's shift puts the sample of host pixel h at
// h / scale, and right and bottom edges are exclusive.
GsRegion GsDrawRecorder::coverage(const GsPrimitive &primitive, const Window &window) const {
    const GSVertex *vertices = primitive.vertices;
    float left = vertices[0].x, right = left, top = vertices[0].y, bottom = top;
    for (uint32_t i = 1u; i < primitive.vertexCount; ++i) {
        left = std::min(left, vertices[i].x);
        right = std::max(right, vertices[i].x);
        top = std::min(top, vertices[i].y);
        bottom = std::max(bottom, vertices[i].y);
    }
    // Points and lines are drawn as quads about their centre.
    const float spread = primitive.state.prim.type <= GS_PRIM_LINESTRIP ? 1.0f : 0.0f;
    const uint32_t scale = m_targets.scale();
    const GsRegion &clip = window.region;
    const auto first = [scale](float value, uint32_t low, uint32_t high) {
        return roundUp(within(value, low, high) * static_cast<float>(scale)) / scale;
    };
    const auto end = [](float value, uint32_t low, uint32_t high) { return roundUp(within(value, low, high)); };
    return {first(left - window.offsetX - spread, clip.x0, clip.x1),
            first(top - window.offsetY - spread, clip.y0, clip.y1),
            end(right - window.offsetX + spread, clip.x0, clip.x1),
            end(bottom - window.offsetY + spread, clip.y0, clip.y1)};
}

// The pixels a sprite covers down to the last subpixel.
GsRegion GsDrawRecorder::replacedPixels(const GsPrimitive &primitive) const {
    const GSVertex &a = primitive.vertices[0], &b = primitive.vertices[1];
    const Window &window = m_draw.window;
    const uint32_t scale = m_targets.scale();
    const GsRegion &clip = window.region;
    const auto first = [](float value, uint32_t low, uint32_t high) { return roundUp(within(value, low, high)); };
    const auto end = [scale](float value, uint32_t low, uint32_t high) {
        return roundUp(within(value, low, high) * static_cast<float>(scale)) / scale;
    };
    return {first(std::min(a.x, b.x) - window.offsetX, clip.x0, clip.x1),
            first(std::min(a.y, b.y) - window.offsetY, clip.y0, clip.y1),
            end(std::max(a.x, b.x) - window.offsetX, clip.x0, clip.x1),
            end(std::max(a.y, b.y) - window.offsetY, clip.y0, clip.y1)};
}

void GsDrawRecorder::submit(const GSPrimitiveRun &run, std::string &error) {
    m_stats.primitivesSubmitted += run.primitives;
    if (run.verticesPerPrimitive == 0u)
        return;
    const GSDrawState &state = *run.state;
    const Window window = windowFor(state, m_device.framebufferFetch());
    if (window.region.empty())
        return;
    // Whether the draw in progress can take a primitive in this state.
    bool continues = m_draw.open && state == m_draw.state;
    for (uint32_t i = 0u; i < run.primitives; ++i) {
        const GsPrimitive primitive{state, run.vertices + size_t(i) * run.verticesPerPrimitive,
                                    run.verticesPerPrimitive};
        const GsRegion covered = coverage(primitive, window);
        if (covered.empty())
            continue;
        const int32_t alpha = window.foldsAlpha ? constantAlpha(primitive) : -1;
        bool fits = continues && alpha == m_draw.alpha && !m_draw.outdated;
        if (fits && m_draw.source) {
            const Sampling sampling = sample(primitive, covered, error);
            if (sampling == Sampling::Written && appendInParts(primitive, covered))
                continue;
            fits = sampling == Sampling::Ready;
        }
        if (!fits) {
            close(error);
            continues = open(primitive, window, alpha, error);
            if (!continues)
                continue;
        }
        append(primitive, covered);
    }
}

// Adds a primitive to the draw, or of a sprite just some of its columns.
void GsDrawRecorder::append(const GsPrimitive &primitive, const GsRegion &covered, const Columns *columns) {
    Draw &draw = m_draw;
    draw.color->addCells(covered, draw.touched);
    draw.written.merge(covered);
    if (draw.opaque)
        draw.replaced.mergeExactly(replacedPixels(primitive).intersection(covered));
    for (uint32_t row = draw.reads.first; row < draw.reads.end; ++row)
        draw.outdated = draw.outdated || (draw.reads.rows[row] & draw.touched.rows[row]) != 0u;
    ++draw.primitives;
    if (draw.scalesAlpha)
        // Alpha above 0x80 asks for a blend factor greater than one, which a
        // fixed-point attachment cannot carry.
        draw.saturated += std::any_of(primitive.vertices, primitive.vertices + primitive.vertexCount,
                                      [](const GSVertex &vertex) { return vertex.a > 0x80u; });
    appendVertices(m_stream.vertices(), primitive, columns);
}

// Adds a sprite that samples what the draw wrote into its own target, if only
// the columns along its left or right edge do: those wait until the rest of
// the draw is done. False when that would not give the same pixels.
bool GsDrawRecorder::appendInParts(const GsPrimitive &primitive, const GsRegion &covered) {
    // More than the widest step of a blur is from its last one.
    constexpr uint32_t kMostColumns = 8u;
    Draw &draw = m_draw;
    if (draw.source != draw.color || draw.depth || primitive.state.prim.type != GS_PRIM_SPRITE)
        return false;
    const uint32_t scale = draw.color->scale;
    const auto texels = [&](const Columns &columns) {
        return sampledTexels(primitive, {columns.first, covered.y0, columns.end, covered.y1}, scale).all;
    };
    const auto unwritten = [&](const Columns &columns) {
        const GsRegion sampled = texels(columns);
        return !sampled.intersects(draw.written) && !sampled.intersects(m_edges.written);
    };
    // The position a sprite samples moves steadily across it, so what is good
    // between its middle and some column is good for all the ones between.
    const uint32_t middle = covered.x0 + covered.width() / 2u;
    if (!unwritten({middle, middle + 1u}))
        return false;
    Columns rest{covered.x0, covered.x1};
    while (rest.first < middle && !unwritten({rest.first, middle}))
        if (++rest.first - covered.x0 > kMostColumns)
            return false;
    while (rest.end > middle + 1u && !unwritten({middle, rest.end}))
        if (covered.x1 - --rest.end > kMostColumns)
            return false;

    const GsRegion now{rest.first, covered.y0, rest.end, covered.y1};
    const GsRegion sampled = texels(rest);
    if (sampled.x1 > draw.color->width || now.intersects(m_edges.sampled) || now.intersects(m_edges.written))
        return false;
    // An edge has to find the pixels it samples as the sprites before left
    // them: not yet changed by its own sprite, nor by another edge to come.
    const std::array<Columns, 2> edges{Columns{covered.x0, rest.first}, Columns{rest.end, covered.x1}};
    std::array<GsRegion, 2> edgeTexels;
    for (size_t i = 0u; i < edges.size(); ++i) {
        if (edges[i].first == edges[i].end)
            continue;
        edgeTexels[i] = texels(edges[i]);
        if (edgeTexels[i].x1 > draw.color->width || edgeTexels[i].intersects(now) ||
            edgeTexels[i].intersects(m_edges.written))
            return false;
    }

    append(primitive, now, &rest);
    draw.sampled.merge(sampled);
    for (size_t i = 0u; i < edges.size(); ++i) {
        const Columns &columns = edges[i];
        if (columns.first == columns.end)
            continue;
        const GsRegion later{columns.first, covered.y0, columns.end, covered.y1};
        draw.color->addCells(later, m_edges.touched);
        m_edges.written.merge(later);
        m_edges.sampled.merge(edgeTexels[i]);
        appendVertices(m_edges.vertices, primitive, &columns);
    }
    return true;
}

// Expands one GS primitive into triangles. Points and lines become thin quads
// rather than host points and lines, whose rasterisation rules and width
// limits vary by driver.
void GsDrawRecorder::appendVertices(std::vector<GsGpuVertex> &out, const GsPrimitive &primitive,
                                    const Columns *columns) {
    const Window &window = m_draw.window;
    const float depthScale = m_draw.depthScale;
    const bool uv = primitive.state.prim.fst;
    const auto convert = [&](const GSVertex &vertex) {
        GsGpuVertex result;
        result.x = vertex.x - window.offsetX;
        result.y = vertex.y - window.offsetY;
        result.z = std::clamp(static_cast<float>(vertex.z * depthScale), 0.0f, 1.0f);
        result.q = vertex.q;
        // UV is a 1/16-texel fixed-point pair.
        result.s = uv ? static_cast<float>(vertex.u) / 16.0f : vertex.s;
        result.t = uv ? static_cast<float>(vertex.v) / 16.0f : vertex.t;
        result.r = kUnit[vertex.r];
        result.g = kUnit[vertex.g];
        result.b = kUnit[vertex.b];
        result.a = kUnit[vertex.a];
        result.fog = kUnit[vertex.fog];
        return result;
    };
    const auto quad = [&](const GsGpuVertex &a, const GsGpuVertex &b, const GsGpuVertex &c, const GsGpuVertex &d) {
        out.insert(out.end(), {a, b, c, a, c, d});
    };
    const auto moved = [](GsGpuVertex vertex, float x, float y) {
        vertex.x += x;
        vertex.y += y;
        return vertex;
    };

    switch (primitive.state.prim.type) {
    case GS_PRIM_POINT: {
        GsGpuVertex corner = convert(primitive.vertices[0]);
        corner.x = std::floor(corner.x);
        corner.y = std::floor(corner.y);
        quad(corner, moved(corner, 1.0f, 0.0f), moved(corner, 1.0f, 1.0f), moved(corner, 0.0f, 1.0f));
        break;
    }
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP: {
        const GsGpuVertex from = convert(primitive.vertices[0]);
        const GsGpuVertex to = convert(primitive.vertices[1]);
        const float dx = to.x - from.x, dy = to.y - from.y;
        const float length = std::sqrt(dx * dx + dy * dy);
        if (length < 1.0e-6f) {
            quad(from, moved(from, 1.0f, 0.0f), moved(from, 1.0f, 1.0f), moved(from, 0.0f, 1.0f));
            break;
        }
        // Half a pixel either side of the centre line.
        const float nx = -dy / length * 0.5f, ny = dx / length * 0.5f;
        quad(moved(from, nx, ny), moved(from, -nx, -ny), moved(to, -nx, -ny), moved(to, nx, ny));
        break;
    }
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        out.push_back(convert(primitive.vertices[0]));
        out.push_back(convert(primitive.vertices[1]));
        out.push_back(convert(primitive.vertices[2]));
        break;
    case GS_PRIM_SPRITE: {
        GsGpuVertex first = convert(primitive.vertices[0]);
        GsGpuVertex last = convert(primitive.vertices[1]);
        // A sprite takes its colour, depth and fog from the second vertex;
        // only position and texture coordinates come from both.
        const GsGpuVertex flat = last;
        if (first.x > last.x) {
            std::swap(first.x, last.x);
            std::swap(first.s, last.s);
        }
        if (first.y > last.y) {
            std::swap(first.y, last.y);
            std::swap(first.t, last.t);
        }
        if (columns) {
            // Whole pixels, so the parts of a sprite meet without a seam.
            const float left = first.x, width = last.x - first.x, s = first.s, across = last.s - first.s;
            const auto cut = [&](GsGpuVertex &side, uint32_t column) {
                side.x = static_cast<float>(column);
                side.s = s + (side.x - left) * across / width;
            };
            if (static_cast<float>(columns->first) > first.x)
                cut(first, columns->first);
            if (static_cast<float>(columns->end) < last.x)
                cut(last, columns->end);
        }
        const auto corner = [&](const GsGpuVertex &horizontal, const GsGpuVertex &vertical) {
            GsGpuVertex vertex = flat;
            vertex.x = horizontal.x;
            vertex.s = horizontal.s;
            vertex.y = vertical.y;
            vertex.t = vertical.t;
            return vertex;
        };
        quad(corner(first, first), corner(last, first), corner(last, last), corner(first, last));
        break;
    }
    }
}

bool GsDrawRecorder::clear(const GSContext &context, uint32_t rgba, std::string &error) {
    GSDrawState state{};
    state.context.frame = context.frame;
    state.context.scissor = context.scissor;
    state.prim.type = GS_PRIM_SPRITE;
    state.colclamp = 1u;
    std::array<GSVertex, 2> corners{};
    GSVertex &first = corners[0], &last = corners[1];
    first.x = context.scissor.x0;
    first.y = context.scissor.y0;
    last.x = context.scissor.x1 + 1.0f;
    last.y = context.scissor.y1 + 1.0f;
    last.r = static_cast<uint8_t>(rgba);
    last.g = static_cast<uint8_t>(rgba >> 8u);
    last.b = static_cast<uint8_t>(rgba >> 16u);
    last.a = static_cast<uint8_t>((rgba >> 24u) | ((context.fba & 1u) != 0u ? 0x80u : 0u));
    submit({&state, corners.data(), 1u, 2u}, error);
    return close(error);
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

bool GsDrawRecorder::open(const GsPrimitive &primitive, const Window &window, int32_t alpha,
                          std::string &error) {
    const GSDrawState &state = primitive.state;
    const GSContext &context = state.context;
    const GsTestState test = gsDecodeTest(context.test);
    const uint32_t bufferWidth = std::max(context.frame.fbw, 1u);
    GsSurface *color =
        m_targets.acquire(context.frame.fbp << 5u, bufferWidth, context.frame.psm, false, window.region.y1, error);
    if (!color)
        return false;
    const size_t pending = m_stream.pendingDraws();
    if (((pending >= kDrawsPerList && color != m_draw.color) || pending >= kMostDrawsPerList) && !m_stream.play(error))
        return false;

    m_draw = {};
    Draw &draw = m_draw;
    draw.state = state;
    draw.window = window;
    draw.alpha = alpha;
    draw.color = color;
    // Depth that is neither tested nor written stays out of the pass:
    // attaching it could grow a live Z buffer, which loses its contents.
    if (gsIsDepthPsm(context.zbuf.psm) && test.depthTestEnabled &&
        (!context.zbuf.zmask || test.depthTest != kDepthAlways)) {
        const uint32_t base = context.zbuf.zbp << 5u;
        const GsSurface *existing = m_targets.find(base, bufferWidth, context.zbuf.psm);
        const uint32_t height = existing && existing->height >= window.region.y1
                                    ? window.region.y1
                                    : std::max(window.region.y1, color->height);
        draw.depth = m_targets.acquire(base, bufferWidth, context.zbuf.psm, true, height, error);
        if (!draw.depth)
            return false;
    }
    draw.depthScale = 1.0f / static_cast<float>(depthMaximumForPsm(context.zbuf.psm));
    // Such a sprite needs nothing of what it covers.
    draw.opaque = state.prim.type == GS_PRIM_SPRITE && !state.prim.abe && context.frame.fbmsk == 0u &&
                  context.frame.psm != GS_PSM_CT24 && !test.destinationAlphaTestEnabled &&
                  (!test.alphaTestEnabled || test.alphaTest == kAlphaAlways) &&
                  (!test.depthTestEnabled || test.depthTest == kDepthAlways);
    setBlend(state, test);

    GsFragmentUniforms &uniforms = draw.uniforms;
    uniforms.control[0] = (state.prim.fge ? kFragFlagFge : 0u) | (test.alphaTestEnabled ? kFragFlagAte : 0u);
    uniforms.control[1] = test.alphaTest;
    uniforms.control[2] = context.tex0.tfx;
    uniforms.fog[0] = kUnit[state.fogR];
    uniforms.fog[1] = kUnit[state.fogG];
    uniforms.fog[2] = kUnit[state.fogB];
    uniforms.fog[3] = kUnit[test.alphaReference];
    if (state.prim.tme)
        openTexture(primitive, error);
    if (!draw.texture && !draw.source) {
        if (!m_placeholder)
            m_placeholder = m_device.createTexture(1u, 1u, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                                   SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
        if (!m_placeholder)
            return false;
        draw.texture = m_placeholder;
    }
    draw.open = true;
    return true;
}

void GsDrawRecorder::setBlend(const GSDrawState &state, const GsTestState &test) {
    const GSContext &context = state.context;
    Draw &draw = m_draw;
    // CT24 leaves the upper byte of a pixel alone, and has it read as 0x80.
    const bool opaqueTarget = context.frame.psm == GS_PSM_CT24;
    const uint32_t fbmsk = context.frame.fbmsk | (opaqueTarget ? 0xff000000u : 0u);
    draw.uniforms.blend[0] = uint32_t(context.alpha & 0xffu) | (uint32_t((context.alpha >> 32u) & 0xffu) << 8u);
    draw.uniforms.blend[1] = fbmsk;
    draw.uniforms.blend[2] = uint32_t(context.test);
    draw.uniforms.blend[3] = (state.prim.abe ? 1u : 0u) | (state.colclamp ? 2u : 0u) | (state.pabe ? 4u : 0u) |
                             ((context.fba & 1u) ? 8u : 0u) | (uint32_t(context.frame.psm) << 8u);

    GsPipelineKey &key = draw.pipeline;
    key.colorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    key.depthFormat = m_device.depthFormat();
    key.hasDepth = draw.depth ? 1u : 0u;
    key.depthCompare = static_cast<uint8_t>(gsTranslateDepthCompare(test.depthTest, draw.depth != nullptr));
    key.depthWrite = draw.depth && !context.zbuf.zmask ? 1u : 0u;
    bool partialMask = false;
    key.colorWriteMask = colorWriteMaskFromFbmsk(fbmsk, partialMask);
    draw.uniforms.misc[0] = 1.0f;
    draw.approximates.alphaFail = test.alphaTestEnabled && test.alphaFail != kAfailKeep;
    // The shader does the rest, exactly, where it can read the target.
    if (m_device.framebufferFetch())
        return;

    GsAlphaState alpha = gsDecodeAlpha(context.alpha);
    if (draw.alpha >= 0) {
        alpha.c = kBlendAlphaFixed;
        alpha.fix = static_cast<uint8_t>(draw.alpha);
    } else if (opaqueTarget && alpha.c == kBlendAlphaDest) {
        alpha.c = kBlendAlphaFixed;
        alpha.fix = 0x80u;
    }
    const GsBlendTranslation blend = gsTranslateBlend(alpha, state.prim.abe);
    key.blendEnabled = blend.enabled ? 1u : 0u;
    key.sourceFactor = static_cast<uint8_t>(blend.sourceFactor);
    key.destinationFactor = static_cast<uint8_t>(blend.destinationFactor);
    key.blendOperation = static_cast<uint8_t>(blend.operation);
    draw.usesBlendConstant = blend.usesConstant;
    draw.blendConstant = blend.constant;

    // The GS blend factor is A/128 while the host reads the emitted alpha as
    // A/255, so the shader scales it. That makes the stored alpha wrong, so
    // the draw leaves it out, and a second one over the same primitives stores
    // it: DQ8 draws its characters into a layer whose alpha becomes the shadow
    // mask.
    draw.scalesAlpha = blend.enabled && alpha.c == kBlendAlphaSource;
    draw.alphaPass = draw.scalesAlpha && (key.colorWriteMask & SDL_GPU_COLORCOMPONENT_A) != 0u;
    if (draw.scalesAlpha) {
        key.colorWriteMask &= static_cast<uint8_t>(~SDL_GPU_COLORCOMPONENT_A);
        draw.uniforms.misc[0] = 255.0f / 128.0f;
    }
    draw.approximates.blend = blend.enabled && !blend.exact;
    draw.approximates.destinationFactor = blend.enabled && alpha.c == kBlendAlphaDest;
    draw.approximates.destinationTest = test.destinationAlphaTestEnabled && !opaqueTarget;
    draw.approximates.mask = partialMask;
    draw.approximates.colorClamp = state.colclamp == 0u;
}

// ---------------------------------------------------------------------------
// Textures
// ---------------------------------------------------------------------------

void GsDrawRecorder::openTexture(const GsPrimitive &primitive, std::string &error) {
    const GSDrawState &state = primitive.state;
    const GSContext &context = state.context;
    Draw &draw = m_draw;
    if (!openTarget(primitive, error)) {
        draw.texture = m_textures.acquire(state, error);
        if (!draw.texture) {
            // The primitive still draws, with vertex colour alone, so the
            // geometry stays visible and the count says how often.
            draw.untranslated = true;
            return;
        }
        for (const uint32_t page : m_textures.pages(state)) {
            uint32_t row = 0u, column = 0u;
            if (draw.color->cellOf(page, row, column))
                draw.reads.add(row, 1u << column);
        }
    }

    GsFragmentUniforms &uniforms = draw.uniforms;
    uniforms.control[0] |= kFragFlagTme | (state.prim.fst ? kFragFlagFst : 0u) |
                           (context.tex0.tcc != 0u ? kFragFlagTcc : 0u) | (state.linearFilter ? kFragFlagLinear : 0u);
    // A sprite's UVs can span a texel more than its pixels (DQ8's font: 23
    // texels over 22 pixels), so the GS never reaches the last one. Sampling
    // between native pixels would, and pull in the neighbouring glyph as thin
    // lines and dots. Draws into a CT16 view are channel shuffles: bit-exact
    // copies of reinterpreted pixels, which filtering between native pixels
    // would blend. They sample on the native grid too, bilinear or not.
    const uint32_t scale = draw.color->scale;
    if (state.prim.fst && scale > 1u &&
        (!state.linearFilter || draw.color->psm == GS_PSM_CT16 || draw.color->psm == GS_PSM_CT16S))
        uniforms.control[0] |= kFragFlagNativeGrid | (std::min(scale, 15u) << kFragTargetScaleShift);

    const GsClampState wrap = gsDecodeClamp(context.clamp);
    uniforms.control[3] = static_cast<uint32_t>(wrap.wrapU) | (static_cast<uint32_t>(wrap.wrapV) << 2u);
    uniforms.region[0] = static_cast<float>(wrap.minU);
    uniforms.region[1] = static_cast<float>(wrap.maxU);
    uniforms.region[2] = static_cast<float>(wrap.minV);
    uniforms.region[3] = static_cast<float>(wrap.maxV);
    const float width = std::max<uint16_t>(state.textureWidth, 1u);
    const float height = std::max<uint16_t>(state.textureHeight, 1u);
    uniforms.textureSize[0] = width;
    uniforms.textureSize[1] = height;
    uniforms.textureSize[2] = 1.0f / width;
    uniforms.textureSize[3] = 1.0f / height;
    uniforms.misc[1] = 1.0f;
    if (!draw.source)
        return;
    // A target has not been through the texture cache's TEXA expansion.
    uniforms.misc[1] = static_cast<float>(draw.source->scale);
    const uint32_t psm = context.tex0.psm & 0x3fu;
    if (psm != GS_PSM_CT32) {
        uniforms.misc[2] = psm == GS_PSM_CT24 ? 1.0f : 2.0f;
        uniforms.misc[3] = static_cast<float>(uint32_t(state.texa.ta0) | (uint32_t(state.texa.ta1) << 8u) |
                                              (state.texa.aem ? 0x10000u : 0u));
    }
}

// Samples a render target's own texture, where it has the texels or local
// memory does not: no readback, and an upscaled one keeps its detail.
bool GsDrawRecorder::openTarget(const GsPrimitive &primitive, std::string &error) {
    const GSDrawState &state = primitive.state;
    const GSTex0Reg &tex0 = state.context.tex0;
    const uint32_t psm = tex0.psm & 0x3fu;
    if (!gsIsColorFramePsm(psm) || (tex0.tbp0 & 31u) != 0u)
        return false;
    Draw &draw = m_draw;
    const uint32_t bufferWidth = std::max<uint32_t>(tex0.tbw, 1u);
    const uint32_t surfacePsm = psm == GS_PSM_CT24 ? uint32_t(GS_PSM_CT32) : psm;
    const GsRegion texels = sampledTexels(primitive, draw.window.region, m_targets.scale()).native;
    const uint32_t width = std::min(bufferWidth, GsCells::kColumns) * 64u;
    const uint32_t rows = rowsFor(texels, width, gsBlockLayout(surfacePsm).pageHeight());

    GsSurface *source = m_targets.find(tex0.tbp0, bufferWidth, surfacePsm);
    bool live = source && source->height >= rows;
    if (live) {
        m_cells.clear();
        forEachBand(*source, texels,
                    [&](const GsRegion &part, uint32_t, uint32_t) { source->addCells(part, m_cells); });
        live = m_targets.holds(*source, m_cells);
    }
    if (!live) {
        if (m_textures.inMemory(state))
            return false;
        source = m_targets.acquire(tex0.tbp0, bufferWidth, surfacePsm, false, rows, error);
        if (!source || source->height < rows)
            return false;
    }
    draw.source = source;
    draw.copiesSource = source == draw.color || texels.x1 > width;
    draw.copyWidth = std::max(width, (texels.x1 + 63u) & ~63u);
    draw.sharesPages = source != draw.color && spansMeet(*source, *draw.color);
    // Nothing has been drawn yet, so this can only fail for want of the GPU.
    if (sample(primitive, {}, error) == Sampling::Ready)
        return true;
    draw.source = nullptr;
    return false;
}

// Readies what a primitive that covers these pixels samples of the source.
// Unless it is ready then, the draw has to be recorded first.
GsDrawRecorder::Sampling GsDrawRecorder::sample(const GsPrimitive &primitive, const GsRegion &covered,
                                                std::string &error) {
    Draw &draw = m_draw;
    GsSurface &source = *draw.source;
    const SampledTexels sampled = sampledTexels(primitive, draw.window.region, source.scale);
    const uint32_t width = draw.copiesSource ? draw.copyWidth : source.width;
    if (sampled.native.x1 > width || rowsFor(sampled.native, source.width, source.cellHeight) > source.height)
        return Sampling::Impossible;
    // What the shader reads beyond that it clamps to the texture it is given.
    const GsRegion texels = sampled.all.intersection({0u, 0u, width, source.height});
    m_cells.clear();
    // The edges come later than this primitive would: it must not change what
    // they sample or blend with.
    bool unwritten = !covered.intersects(m_edges.sampled) && !covered.intersects(m_edges.written);
    forEachBand(source, texels, [&](const GsRegion &part, uint32_t, uint32_t) {
        unwritten = unwritten &&
                    !(&source == draw.color && (part.intersects(draw.written) || part.intersects(m_edges.written)));
        source.addCells(part, m_cells);
    });
    if (draw.sharesPages)
        m_cells.forEach([&](uint32_t cellRow, uint32_t cellColumn) {
            uint32_t row = 0u, column = 0u;
            if (draw.color->cellOf(source.pageAt(cellRow, cellColumn), row, column))
                unwritten = unwritten && (draw.touched.rows[row] & (1u << column)) == 0u;
        });
    if (!unwritten)
        return Sampling::Written;
    if (draw.copiesSource)
        draw.sampled.merge(texels);
    else if (!m_targets.holds(source, m_cells) && !m_targets.makeCurrent(source, m_cells, error))
        return Sampling::Impossible;
    return Sampling::Ready;
}

GsDrawRecorder::Scratch *GsDrawRecorder::scratch(uint32_t width, uint32_t height, std::string &error) {
    for (Scratch &entry : m_scratch)
        if (entry.width == width && entry.height == height)
            return &entry;
    // Like a surface's own texture, since it can become one.
    SDL_GPUTexture *texture =
        m_device.createTexture(width, height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                               SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
    if (!texture)
        return nullptr;
    if (m_scratch.size() >= kScratchLimit) {
        m_stream.retire(m_scratch.front().texture);
        m_scratch.erase(m_scratch.begin());
    }
    m_scratch.push_back({width, height, texture});
    return &m_scratch.back();
}

// Brings what the draw samples of the source up to date.
bool GsDrawRecorder::readySource(std::string &error) {
    GsSurface &source = *m_draw.source;
    m_cells.clear();
    forEachBand(source, m_draw.sampled,
                [&](const GsRegion &part, uint32_t, uint32_t) { source.addCells(part, m_cells); });
    return m_targets.holds(source, m_cells) || m_targets.makeCurrent(source, m_cells, error);
}

SDL_GPUTexture *GsDrawRecorder::copySource(std::string &error) {
    const Draw &draw = m_draw;
    const GsSurface &source = *draw.source;
    const uint32_t scale = source.scale;
    const Scratch *copy = scratch(draw.copyWidth * scale, source.height * scale, error);
    if (!copy)
        return nullptr;
    // One texel more all round, should the GPU round a coordinate out of it.
    const GsRegion &sampled = draw.sampled;
    const GsRegion texels{sampled.x0 - std::min(sampled.x0, 1u), sampled.y0 - std::min(sampled.y0, 1u),
                          std::min(sampled.x1 + 1u, draw.copyWidth), sampled.y1 + 1u};
    forEachBand(source, texels, [&](const GsRegion &part, uint32_t left, uint32_t down) {
        if (!part.empty())
            m_stream.copy({source.texture, copy->texture, part.x0 * scale, part.y0 * scale, (part.x0 + left) * scale,
                           (part.y0 - down) * scale, part.width() * scale, part.height() * scale});
    });
    ++m_stats.feedbackCopies;
    return copy->texture;
}

// Puts a copy in the target's place, in the render pass the draw goes into.
// Returns the texture the target had, for the draw to sample.
SDL_GPUTexture *GsDrawRecorder::replaceTarget(std::string &error) {
    GsSurface &color = *m_draw.color;
    const uint32_t width = color.width * color.scale, height = color.height * color.scale;
    GsGpuStream::Pass pass{};
    pass.pipeline = m_device.screenPipeline(GsScreenShader::Reinterpret, error);
    Scratch *copy = pass.pipeline ? scratch(width, height, error) : nullptr;
    if (!copy)
        return nullptr;
    pass.target = copy->texture;
    pass.replacesTarget = true;
    pass.viewport = pass.scissor = {0, 0, int(width), int(height)};
    pass.textures[0] = color.texture;
    // One pixel for each: see MODE_NATIVE there.
    pass.uniforms = {2u, 1u};
    pass.uniformBytes = 32u;
    m_stream.pass(pass);
    std::swap(color.texture, copy->texture);
    ++m_stats.feedbackCopies;
    return copy->texture;
}

// ---------------------------------------------------------------------------
// Recording
// ---------------------------------------------------------------------------

bool GsDrawRecorder::close(std::string &error) {
    if (!m_draw.open)
        return true;
    Draw &draw = m_draw;
    draw.open = false;
    // Replacing the target copies all of it, so not for a small part of a
    // large one. For the rest, the pass that a copy apart takes costs more.
    const uint32_t pixels = draw.color->width * draw.color->height;
    draw.replacesTarget = draw.source == draw.color && !draw.depth && draw.copyWidth == draw.color->width &&
                          (draw.sampled.width() * draw.sampled.height() >= pixels / 4u ||
                           pixels * draw.color->scale * draw.color->scale <= kPixelsForAPass);
    bool recorded = record(error);
    if (!m_edges.vertices.empty()) {
        m_stream.dropUnclaimedVertices();
        std::vector<GsGpuVertex> &vertices = m_stream.vertices();
        vertices.insert(vertices.end(), m_edges.vertices.begin(), m_edges.vertices.end());
        draw.touched = m_edges.touched;
        draw.written = m_edges.written;
        draw.sampled = m_edges.sampled;
        draw.replaced.clear();
        draw.primitives = draw.saturated = 0u;  // counted by now
        recorded = recorded && record(error);
        m_edges.clear();
    }
    m_stream.dropUnclaimedVertices();
    return recorded;
}

bool GsDrawRecorder::record(std::string &error) {
    Draw &draw = m_draw;
    GsSurface &color = *draw.color;
    SDL_GPUGraphicsPipeline *pipeline = m_device.pipeline(draw.pipeline, error);
    if (!pipeline || (draw.copiesSource && !readySource(error)))
        return false;
    SDL_GPUTexture *texture = !draw.source                                 ? draw.texture
                              : draw.copiesSource && !draw.replacesTarget ? copySource(error)
                                                                          : draw.source->texture;
    if (!texture || !m_targets.prepareDraw(color, draw.touched, draw.written, draw.replaced, error))
        return false;
    if (draw.replacesTarget && !(texture = replaceTarget(error)))
        return false;
    // Only now: bringing pages in may have played the stream, and with it the
    // uniforms and the vertices already claimed.
    const GsGpuStream::VertexRange vertices = m_stream.claimVertices();

    const uint32_t scale = color.scale;
    GsVertexUniforms position{};
    position.targetSize[0] = static_cast<float>(color.width);
    position.targetSize[1] = static_cast<float>(color.height);
    position.targetSize[2] = 1.0f / static_cast<float>(color.width);
    position.targetSize[3] = 1.0f / static_cast<float>(color.height);
    // In GS pixels, before the viewport scales them: half a host pixel, so GS
    // pixel p covers exactly host pixels [p*scale, (p+1)*scale) and its sample
    // point lands on the first of them. Half a GS pixel would be right only at
    // 1x; above it every primitive, and every copy DQ8 makes of the frame, sat
    // half a native pixel off.
    position.adjust[0] = position.adjust[1] = kSampleOffset / static_cast<float>(scale);
    position.adjust[2] = kClipYDirection;

    const GsRegion scissor = draw.window.region.intersection(color.wholeRegion());
    GsGpuStream::Draw out{};
    out.color = color.texture;
    out.depth = draw.depth ? draw.depth->texture : nullptr;
    out.depthHeight = draw.depth ? draw.depth->height * scale : 0u;
    out.pipeline = pipeline;
    out.key = draw.pipeline;
    out.texture = texture;
    out.scissor = {int(scissor.x0 * scale), int(scissor.y0 * scale), int(scissor.width() * scale),
                   int(scissor.height() * scale)};
    out.targetWidth = color.width * scale;
    out.targetHeight = color.height * scale;
    out.firstVertex = vertices.first;
    out.vertexCount = vertices.count;
    out.vertexUniforms = m_stream.vertexUniforms(position);
    out.fragmentUniforms = m_stream.fragmentUniforms(draw.uniforms);
    out.blendConstant = draw.blendConstant;
    out.usesBlendConstant = draw.usesBlendConstant;
    if (draw.depth) {
        out.clearDepth = draw.depth->undefined;
        draw.depth->undefined = false;
    }
    m_stream.draw(out);
    countDraw();
    m_stats.trianglesDrawn += vertices.count / 3u;
    if (traceEnabled())
        trace(draw.pipeline, vertices.count, out.scissor);
    if (!draw.alphaPass)
        return true;

    // The alpha half of a source-alpha blend: the same primitives with
    // blending off, writing exact alpha only, where the colour pass wrote.
    // Colour blending here never reads destination alpha, so drawing all the
    // colour and then all the alpha matches the GS's per-primitive order;
    // with depth write off and the test widened to equality, each pixel takes
    // the alpha of the primitive that won it.
    GsPipelineKey key = draw.pipeline;
    key.blendEnabled = 0u;
    key.sourceFactor = SDL_GPU_BLENDFACTOR_ONE;
    key.destinationFactor = SDL_GPU_BLENDFACTOR_ZERO;
    key.blendOperation = SDL_GPU_BLENDOP_ADD;
    key.colorWriteMask = SDL_GPU_COLORCOMPONENT_A;
    key.depthWrite = 0u;
    if (key.depthCompare == SDL_GPU_COMPAREOP_GREATER) {
        key.depthCompare = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
        m_stats.widenedAlphaReplays += draw.primitives;
    }
    out.pipeline = m_device.pipeline(key, error);
    out.key = key;
    if (!out.pipeline)
        return false;
    GsFragmentUniforms exact = draw.uniforms;
    exact.misc[0] = 1.0f;
    out.fragmentUniforms = m_stream.fragmentUniforms(exact);
    out.usesBlendConstant = false;
    out.clearDepth = false;
    m_stream.draw(out);
    ++m_stats.drawCalls;
    ++m_stats.batches;
    if (traceEnabled())
        trace(key, vertices.count, out.scissor);
    return true;
}

void GsDrawRecorder::countDraw() {
    const Draw &draw = m_draw;
    const uint64_t count = draw.primitives;
    ++m_stats.drawCalls;
    ++m_stats.batches;
    m_stats.primitivesDrawn += count;
    m_stats.saturatedBlendFactors += draw.saturated;
    const Approximations &approximates = draw.approximates;
    m_stats.inexactBlends += approximates.blend ? count : 0u;
    m_stats.destinationAlphaFactors += approximates.destinationFactor ? count : 0u;
    m_stats.destinationAlphaTests += approximates.destinationTest ? count : 0u;
    m_stats.partialChannelMasks += approximates.mask ? count : 0u;
    m_stats.disabledColorClamps += approximates.colorClamp ? count : 0u;
    m_stats.alphaFailModes += approximates.alphaFail ? count : 0u;
    if (!draw.state.prim.tme)
        return;
    m_stats.texturedPrimitives += count;
    if (draw.untranslated)
        m_stats.untranslatedTextures += count;
    if (draw.source)
        (draw.source == draw.color ? m_stats.textureFeedbackHazards : m_stats.texturesFromLiveTargets) += count;
}

void GsDrawRecorder::trace(const GsPipelineKey &pipeline, uint32_t vertices, const SDL_Rect &scissor) const {
    const Draw &draw = m_draw;
    const GsFragmentUniforms &uniforms = draw.uniforms;
    std::fprintf(stderr,
                 "[batch] target=%05x psm=%02x %ux%u depth=%s verts=%u tme=%d source=%05x%s "
                 "ate=%d atst=%u aref=%.0f tfx=%u abe=%u alpha=%04x blend=%d src=%u dst=%u op=%u "
                 "mask=%x zcmp=%u zwrite=%d scissor=(%d,%d %dx%d) written=(%u,%u %ux%u)\n",
                 draw.color->base, draw.state.context.frame.psm, draw.color->width, draw.color->height,
                 draw.depth ? "yes" : "no", vertices, (uniforms.control[0] & kFragFlagTme) != 0u,
                 draw.source ? draw.source->base : draw.state.context.tex0.tbp0,
                 !draw.source ? "" : draw.copiesSource ? "(copy)" : "(target)",
                 (uniforms.control[0] & kFragFlagAte) != 0u, uniforms.control[1], uniforms.fog[3] * 255.0f,
                 uniforms.control[2], uniforms.blend[3] & 1u, uniforms.blend[0], pipeline.blendEnabled,
                 pipeline.sourceFactor, pipeline.destinationFactor, pipeline.blendOperation,
                 pipeline.colorWriteMask, pipeline.depthCompare, pipeline.depthWrite, scissor.x, scissor.y, scissor.w,
                 scissor.h, draw.written.x0, draw.written.y0, draw.written.width(), draw.written.height());
}

// ---------------------------------------------------------------------------
// Local copies
// ---------------------------------------------------------------------------

bool GsDrawRecorder::localCopy(const GSTransferCommand &command, std::string &error) {
    static const bool disabled = std::getenv("DQ8_GFX_CPU_LOCAL_COPY") != nullptr;
    const GsRect from = GsTransferEngine::sourceOf(command), to = GsTransferEngine::destinationOf(command);
    const uint32_t psm = to.psm;
    const bool supported = psm == GS_PSM_T8 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_CT24 ||
                           psm == GS_PSM_CT32;
    if (disabled || command.direction != 2u || from.psm != psm || !supported || to.width == 0u || to.height == 0u ||
        to.width * to.height > kCopyMapPixels)
        return false;

    // Local memory can take part of a block the GPU owns, as long as those are
    // whole pixels of it; anything less would have to be read back later.
    GsPageSet sourcePages, destinationPages;
    bool stalls = false;
    gsForEachPage(from.base, from.bufferWidth, psm, from.x, from.y, from.width, from.height,
                  [&](uint32_t page, uint32_t touched, uint32_t) {
        sourcePages.set(page);
        stalls = stalls || !m_targets.memoryHas(page, touched);
    });
    gsForEachPage(to.base, to.bufferWidth, psm, to.x, to.y, to.width, to.height,
                  [&](uint32_t page, uint32_t touched, uint32_t covered) {
        destinationPages.set(page);
        const uint32_t cut = gsFillsBlocks(psm) ? touched & ~covered : touched;
        stalls = stalls || (psm != GS_PSM_CT32 && !m_targets.memoryHas(page, cut));
    });
    if (!stalls)
        return false;

    // Without a view that holds them the transfer falls back to local memory.
    std::string viewError;
    const GsBlockLayout &layout = gsBlockLayout(psm);
    GsSurface *source =
        m_targets.gather(sourcePages, from.base, std::max(layout.pagesPerRow(from.bufferWidth), 1u), viewError);
    GsSurface *target = source
        ? m_targets.gather(destinationPages, to.base, std::max(layout.pagesPerRow(to.bufferWidth), 1u), viewError)
        : nullptr;
    if (!target)
        return false;
    const CopyMap *map = copyMap(command, *source, *target, error);
    SDL_GPUGraphicsPipeline *pipeline =
        map && map->texture ? m_device.screenPipeline(GsScreenShader::LocalCopy, error) : nullptr;
    if (!pipeline)
        return false;

    // The pass cannot read what it writes, so it reads a copy: of the pixels
    // it changes, and of the source where that is the same target.
    const uint32_t scale = target->scale;
    const GsRegion &box = map->destination;
    GsCells cells;
    target->addCells(box, cells);
    if (!m_targets.holds(*target, cells) && !m_targets.makeCurrent(*target, cells, error))
        return false;
    const Scratch *copy = scratch(target->width * scale, target->height * scale, error);
    if (!copy)
        return false;
    SDL_GPUTexture *before = copy->texture;
    const auto keep = [&](const GsRegion &region) {
        m_stream.copy({target->texture, before, region.x0 * scale, region.y0 * scale, region.x0 * scale,
                       region.y0 * scale, region.width() * scale, region.height() * scale});
    };
    keep(box);
    if (source == target)
        keep(map->source);
    if (!m_targets.prepareDraw(*target, cells, box, {}, error))
        return false;

    GsGpuStream::Pass pass{};
    pass.pipeline = pipeline;
    pass.target = target->texture;
    pass.viewport = {0, 0, int(target->width * scale), int(target->height * scale)};
    pass.scissor = {int(box.x0 * scale), int(box.y0 * scale), int(box.width() * scale), int(box.height() * scale)};
    pass.textures = {source == target ? before : source->texture, before, map->texture};
    pass.uniforms = {scale, box.x0, box.y0};
    pass.uniformBytes = 16u;
    m_stream.pass(pass);
    ++m_stats.gpuLocalCopies;
    return true;
}

GsDrawRecorder::CopyMap *GsDrawRecorder::copyMap(const GSTransferCommand &command, const GsSurface &from,
                                                 const GsSurface &to, std::string &error) {
    const GsRect source = GsTransferEngine::sourceOf(command), destination = GsTransferEngine::destinationOf(command);
    const std::array<uint32_t, 12> key{source.base,      source.bufferWidth,
                                       source.x | (source.y << 16u),
                                       destination.base, destination.bufferWidth,
                                       destination.x | (destination.y << 16u),
                                       destination.width | (destination.height << 16u),
                                       destination.psm,  from.base,
                                       from.bufferWidth, to.base,
                                       to.bufferWidth};
    for (CopyMap &map : m_copyMaps)
        if (map.key == key) {
            map.lastUsed = ++m_copyMapUses;
            return &map;
        }

    const uint32_t psm = source.psm;
    const GsBlockLayout &layout = gsBlockLayout(psm);
    const uint32_t bytesPerPixel = psm == GS_PSM_CT24 ? 3u : gsBitsPerPixel(psm) / 8u;
    const auto addressOf = [&](const GsRect &rect, uint32_t x, uint32_t y) {
        x += rect.x;
        y += rect.y;
        const uint32_t cell = y / layout.pageHeight() * layout.pagesPerRow(rect.bufferWidth) + x / layout.pageWidth();
        const uint32_t inCell =
            layout.place[y / layout.height % layout.rows * layout.columns + x / layout.width % layout.columns];
        const GsPixelPlace place = gsPixelPlace(psm, x % layout.width, y % layout.height);
        return (rect.base + cell * kGsBlocksPerPage + inCell) % kGsBlockCount * kGsBlockBytes + place.word * 4u +
               place.shift / 8u;
    };
    struct Pixel {
        uint32_t x, y;
    };
    const auto pixelOf = [](const GsSurface &surface, uint32_t address, Pixel &pixel) {
        uint32_t row = 0u, column = 0u;
        if (!surface.cellOf(address / kGsPageBytes, row, column))
            return false;
        const uint16_t inPage = wordPixels()[address % kGsPageBytes / 4u];
        pixel = {column * 64u + (inPage & 0xffu), row * 32u + (inPage >> 8u)};
        return true;
    };
    const auto extend = [](GsRegion &region, Pixel pixel) {
        region.merge({pixel.x, pixel.y, pixel.x + 1u, pixel.y + 1u});
    };

    struct Byte {
        Pixel to;
        uint32_t byte, code;
    };
    std::vector<Byte> bytes;
    std::vector<uint32_t> read, written;
    bytes.reserve(size_t(source.width) * source.height * bytesPerPixel);
    CopyMap map{};
    map.key = key;
    map.lastUsed = ++m_copyMapUses;
    bool possible = true;
    for (uint32_t y = 0u; y < source.height && possible; ++y) {
        for (uint32_t x = 0u; x < source.width && possible; ++x) {
            const uint32_t sourceAddress = addressOf(source, x, y), targetAddress = addressOf(destination, x, y);
            for (uint32_t i = 0u; i < bytesPerPixel && possible; ++i) {
                const uint32_t sourceByte = sourceAddress + i, targetByte = targetAddress + i;
                Pixel sourcePixel{}, targetPixel{};
                possible = pixelOf(from, sourceByte, sourcePixel) && pixelOf(to, targetByte, targetPixel);
                bytes.push_back({targetPixel, targetByte & 3u,
                                 0x80000000u | ((sourceByte & 3u) << 24u) | (sourcePixel.y << 12u) | sourcePixel.x});
                read.push_back(sourceByte);
                written.push_back(targetByte);
                extend(map.source, sourcePixel);
                extend(map.destination, targetPixel);
            }
        }
    }
    // Overlapping ranges depend on the GS's scan order; the CPU follows it.
    std::sort(read.begin(), read.end());
    possible = possible && std::none_of(written.begin(), written.end(), [&](uint32_t address) {
        return std::binary_search(read.begin(), read.end(), address);
    });

    if (possible) {
        const uint32_t width = map.destination.width() * 4u, height = map.destination.height();
        std::vector<uint32_t> codes(size_t(width) * height);
        for (const Byte &byte : bytes)
            codes[size_t(byte.to.y - map.destination.y0) * width + (byte.to.x - map.destination.x0) * 4u + byte.byte] =
                byte.code;
        map.texture = m_device.createTexture(width, height, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER, error);
        const GsGpuStream::Staging staging =
            map.texture ? m_stream.upload(map.texture, 0u, 0u, width, height, true, error) : GsGpuStream::Staging{};
        if (!staging.data) {
            m_stream.retire(map.texture);
            return nullptr;
        }
        for (uint32_t y = 0u; y < height; ++y)
            std::memcpy(staging.data + size_t(y) * staging.rowBytes, codes.data() + size_t(y) * width,
                        size_t(width) * 4u);
    }
    if (m_copyMaps.size() >= kCopyMapLimit) {
        const auto oldest = std::min_element(m_copyMaps.begin(), m_copyMaps.end(),
                                             [](const CopyMap &a, const CopyMap &b) { return a.lastUsed < b.lastUsed; });
        m_stream.retire(oldest->texture);
        *oldest = map;
        return &*oldest;
    }
    m_copyMaps.push_back(map);
    return &m_copyMaps.back();
}

} // namespace dq8::gfx
