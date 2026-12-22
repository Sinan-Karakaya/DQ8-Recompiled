#include "screen_size.h"

#include "ps2_runtime.h"
#include "runtime/ps2_save_state.h"
#include "game_addresses.h"

#include <atomic>

namespace dq8 {
namespace {
// The option is a byte at gp+kScreenSizeOffset: kSetScreenSize stores it, and
// kApplyScreenSize turns it into the projection's 0.75 or 0.5625 (NTSC-U:
// 0x168FF0/0x168F90, gp-0x7014). Reading it before the original runs makes
// the entries enough: a call resumed after a yield needs no hook.
using addr::kSetScreenSize;
using addr::kApplyScreenSize;
using addr::kScreenSizeOffset;

// Written by the executor, read by the presenter; never guest memory itself.
std::atomic<int> g_screenSize{-1};
const ps2x::save::Section g_saveSection("dq8.screen size", 1u, [](ps2x::save::Archive &ar) { ar(g_screenSize); });
PS2Runtime::RecompiledFunction g_setScreenSize = nullptr;
PS2Runtime::RecompiledFunction g_applyScreenSize = nullptr;

void publish(int8_t value) { g_screenSize.store(value == 1 ? 1 : 0, std::memory_order_relaxed); }

void setScreenSize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    publish(static_cast<int8_t>(getRegU32(ctx, 4)));
    g_setScreenSize(rdram, ctx, runtime);
}

void applyScreenSize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint32_t address = (getRegU32(ctx, 28) + static_cast<uint32_t>(kScreenSizeOffset)) & 0x1FFFFFFFu;
    if (address < PS2_RAM_SIZE)
        publish(static_cast<int8_t>(rdram[address]));
    g_applyScreenSize(rdram, ctx, runtime);
}
} // namespace

bool installScreenSizeProbe(PS2Runtime &runtime) {
    if (g_setScreenSize)
        return true;
    if (!runtime.hasFunction(kSetScreenSize) || !runtime.hasFunction(kApplyScreenSize))
        return false;
    g_setScreenSize = runtime.lookupFunction(kSetScreenSize);
    g_applyScreenSize = runtime.lookupFunction(kApplyScreenSize);
    return runtime.replaceFunction(kSetScreenSize, &setScreenSize) &&
           runtime.replaceFunction(kApplyScreenSize, &applyScreenSize);
}

int gameScreenSize() { return g_screenSize.load(std::memory_order_relaxed); }

} // namespace dq8
