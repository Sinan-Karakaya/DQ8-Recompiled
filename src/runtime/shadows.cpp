#include "shadows.h"

#include "game_addresses.h"
#include "ps2_runtime.h"
#include "runtime/ps2_save_state.h"

#include <atomic>
#include <cstring>
#include <iterator>
#include <utility>

namespace dq8 {
namespace {
// The game draws the shadows of a picture in one stage: kBeginShadows points
// the drawing at a buffer of its own, the objects draw their shadow volumes
// into it, and kEndShadows blurs the buffer and darkens the picture with it.
// kEndShadows does nothing when no stage was begun, so leaving the stage out
// takes no more than not beginning it and skipping the draws up to the end.
constexpr uint32_t kBlurOffset = 0x100u; // of kBeginShadows's second argument: 0 = no blur
constexpr size_t kDrawCount = std::size(addr::kShadowDraws);

std::atomic<ShadowMode> g_mode{ShadowMode::Full};
// Executor thread only: in a stage that was left out.
bool g_skipping = false;
const ps2x::save::Section g_saveSection("dq8.shadows", 1u, [](ps2x::save::Archive &ar) { ar(g_skipping); });

PS2Runtime::RecompiledFunction g_begin = nullptr;
PS2Runtime::RecompiledFunction g_end = nullptr;
PS2Runtime::RecompiledFunction g_draws[kDrawCount] = {};

void returnToCaller(R5900Context *ctx) {
    setReturnU32(ctx, 0u);
    ctx->pc = getRegU32(ctx, 31);
}

void beginShadows(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const ShadowMode mode = g_mode.load(std::memory_order_relaxed);
    g_skipping = mode == ShadowMode::Off;
    if (g_skipping) {
        returnToCaller(ctx);
        return;
    }
    if (mode == ShadowMode::Simple) {
        const uint32_t blur = (getRegU32(ctx, 5) + kBlurOffset) & 0x1FFFFFFFu;
        if (blur + 4u <= PS2_RAM_SIZE)
            std::memset(rdram + blur, 0, 4u);
    }
    g_begin(rdram, ctx, runtime);
}

void endShadows(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    g_skipping = false;
    g_end(rdram, ctx, runtime);
}

template <size_t Index>
void drawShadow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    if (g_skipping)
        returnToCaller(ctx);
    else
        g_draws[Index](rdram, ctx, runtime);
}

template <size_t... Index>
bool replaceDraws(PS2Runtime &runtime, std::index_sequence<Index...>) {
    return ((g_draws[Index] = runtime.lookupFunction(addr::kShadowDraws[Index]),
             runtime.replaceFunction(addr::kShadowDraws[Index], &drawShadow<Index>)) &&
            ...);
}
} // namespace

ShadowMode shadowModeOf(const std::string &value) {
    return value == "off" ? ShadowMode::Off : value == "simple" ? ShadowMode::Simple : ShadowMode::Full;
}

bool shadowOptionKnown() { return addr::kBeginShadows != 0u; }

bool installShadowOption(PS2Runtime &runtime) {
    if (g_begin)
        return true;
    if (!shadowOptionKnown() || !runtime.hasFunction(addr::kBeginShadows) || !runtime.hasFunction(addr::kEndShadows))
        return false;
    for (const uint32_t address : addr::kShadowDraws)
        if (!runtime.hasFunction(address))
            return false;
    g_begin = runtime.lookupFunction(addr::kBeginShadows);
    g_end = runtime.lookupFunction(addr::kEndShadows);
    return replaceDraws(runtime, std::make_index_sequence<kDrawCount>{}) &&
           runtime.replaceFunction(addr::kBeginShadows, &beginShadows) &&
           runtime.replaceFunction(addr::kEndShadows, &endShadows);
}

void setShadowMode(ShadowMode mode) { g_mode.store(mode, std::memory_order_relaxed); }

} // namespace dq8
