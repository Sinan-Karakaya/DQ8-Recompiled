// Guest addresses the DQ8 runtime hooks, per disc version. Select the PAL
// table with DQ8_GAME_PAL (CMake: DQ8_GAME_VERSION=SLES_539.74).
#ifndef DQ8_GAME_ADDRESSES_H
#define DQ8_GAME_ADDRESSES_H

#include <cstdint>

namespace dq8::addr
{
#if defined(DQ8_GAME_PAL)
// SLES_539.74. Located from the NTSC-U addresses by matching the run of
// function sizes around each one, then checked in the PAL disassembly.
inline constexpr const char *kGameVersion = "SLES_539.74";
inline constexpr uint32_t kSetScreenSize = 0x001680A0u;   // sb a0,-0x6F08(gp)
inline constexpr uint32_t kApplyScreenSize = 0x00168040u; // lb a0,-0x6F08(gp); 0.75 / 0.5625
inline constexpr int32_t kScreenSizeOffset = -0x6F08;
inline constexpr uint32_t kVuBoundsComparisons[3] = {0x0013DFA0u, 0x0013DFF0u, 0x0013E040u};
// The real-time shadows (shadows.cpp): the stage's begin and end, and what the
// game draws in between.
inline constexpr uint32_t kBeginShadows = 0x001481E0u;
inline constexpr uint32_t kEndShadows = 0x001472B0u;
inline constexpr uint32_t kShadowDraws[5] = {0x0016C7E0u, 0x0016C940u, 0x0016CAC0u, 0x001787D0u, 0x00288330u};
// No PAL counterpart of the NTSC-U debug-printf wrapper was found; 0 = none.
inline constexpr uint32_t kDebugPrintfWrapper = 0u;
inline constexpr uint32_t kBattleLogWrapper = 0x003292F0u;
// Overlay arena from the PAL ELF's zero-filesz PT_LOADs (config/SLES_539.74/overlays.toml).
inline constexpr uint32_t kOverlayArenaStart = 0x0045EC80u;
inline constexpr uint32_t kOverlayArenaEnd = 0x00486C80u;
inline constexpr uint32_t kOverlayPathTable = 0x003A1440u;
inline constexpr bool kHasViewerOverlay = false;
// crt0 runs SetupThread(stack 0x01F60000, size 0xA0000) and SetupHeap(_end, -1),
// so on hardware the heap may grow to 0x01F60000. Loading a save needs more
// than the runtime's default 0x01F00000 cap. The runtime also carves its
// 16 KiB invocation stacks down from 0x02000000 to this limit, so only 64 KiB more.
inline constexpr uint32_t kGuestHeapHardLimit = 0x01F10000u;
#else
// SLUS_212.07.
inline constexpr const char *kGameVersion = "SLUS_212.07";
inline constexpr uint32_t kSetScreenSize = 0x00168FF0u;
inline constexpr uint32_t kApplyScreenSize = 0x00168F90u;
inline constexpr int32_t kScreenSizeOffset = -0x7014;
inline constexpr uint32_t kVuBoundsComparisons[3] = {0x0013F660u, 0x0013F6B0u, 0x0013F700u};
inline constexpr uint32_t kBeginShadows = 0u; // not located on this disc: no shadows option
inline constexpr uint32_t kEndShadows = 0u;
inline constexpr uint32_t kShadowDraws[5] = {};
inline constexpr uint32_t kDebugPrintfWrapper = 0x00146E20u;
inline constexpr uint32_t kBattleLogWrapper = 0x00321620u;
inline constexpr uint32_t kOverlayArenaStart = 0x00461C80u;
inline constexpr uint32_t kOverlayArenaEnd = 0x00489A80u;
inline constexpr uint32_t kOverlayPathTable = 0x003950F0u;
inline constexpr bool kHasViewerOverlay = true;
inline constexpr uint32_t kGuestHeapHardLimit = 0u; // 0 = runtime default
#endif
// Same code and addresses on both discs.
inline constexpr uint32_t kOverlayImageLoadedHook = 0x00100320u;
inline constexpr uint32_t kOverlayLoader = 0x00100330u;
inline constexpr uint32_t kDefaultEntryPoint = 0x0010008Cu; // crt0_start
} // namespace dq8::addr

#endif
