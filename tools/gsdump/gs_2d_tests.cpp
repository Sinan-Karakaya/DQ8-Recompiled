// gsSpriteMap on hand-built sprites: the texel rectangle a sprite reads and the
// sample offsets a 2D filter needs. Pure arithmetic, so no device is involved.
//
// Sprite corners are given in texel units (u = t * 16 on the wire). The
// texture is 64x64 and the scale is 4 unless a case says otherwise. Unless a
// case says otherwise the sprite is 0..22 x 0..16 on screen with the same
// texel range, so the Y axis is 1:1 and gives V 0..15 with deltaV 0.125.

#include "gfx/gs/gs_sprite_map.h"
#include "gfx/gs/gs_video_detect.h"
#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {

using dq8::gfx::GsSpriteMap;
using dq8::gfx::gsSpriteMap;

constexpr uint32_t kScale = 4u;

int g_failures = 0;

void check(bool ok, const char *name) {
    if (!ok) {
        std::printf("FAIL: %s\n", name);
        ++g_failures;
    }
}

void expectNear(const char *name, const char *field, float actual,
                float expected, float tol = 1e-5f) {
    if (std::fabs(actual - expected) > tol) {
        std::printf("FAIL: %s %s = %.6f, esperado %.6f\n",
                    name, field, actual, expected);
        ++g_failures;
    }
}

void expectEq(const char *name, const char *field, uint32_t actual,
              uint32_t expected) {
    if (actual != expected) {
        std::printf("FAIL: %s %s = %u, esperado %u\n",
                    name, field, actual, expected);
        ++g_failures;
    }
}

// Checks validity and every field of a valid mapping.
void expectMap(const GsSpriteMap &map, const char *name,
               float dU0, float dU1, float dV0, float dV1,
               uint32_t minU, uint32_t maxU, uint32_t minV, uint32_t maxV,
               float tol = 1e-5f) {
    if (!map.valid) {
        std::printf("FAIL: %s invalido, esperado valido\n", name);
        ++g_failures;
        return;
    }
    expectNear(name, "deltaU0", map.deltaU0, dU0, tol);
    expectNear(name, "deltaU1", map.deltaU1, dU1, tol);
    expectNear(name, "deltaV0", map.deltaV0, dV0, tol);
    expectNear(name, "deltaV1", map.deltaV1, dV1, tol);
    expectEq(name, "minU", map.minU, minU);
    expectEq(name, "maxU", map.maxU, maxU);
    expectEq(name, "minV", map.minV, minV);
    expectEq(name, "maxV", map.maxV, maxV);
}

void expectInvalid(const GSPrimitiveBatch &batch, uint32_t scale,
                   const char *name) {
    check(!gsSpriteMap(batch, scale).valid, name);
}

// A textured SPRITE from screen (x0,y0)-(x1,y1) to texel (t0u,t0v)-(t1u,t1v).
GSPrimitiveBatch makeSprite(float x0, float y0, float x1, float y1,
                            float t0u, float t0v, float t1u, float t1v) {
    GSPrimitiveBatch batch{};
    batch.vertexCount = 2;
    batch.state.prim.type = GS_PRIM_SPRITE;
    batch.state.prim.tme = true;
    batch.state.prim.fst = true;
    batch.state.textureWidth = 64;
    batch.state.textureHeight = 64;
    batch.state.context.scissor.x0 = 0;
    batch.state.context.scissor.x1 = 639;
    batch.state.context.scissor.y0 = 0;
    batch.state.context.scissor.y1 = 447;

    GSVertex &a = batch.vertices[0];
    a.x = x0;
    a.y = y0;
    a.u = static_cast<uint16_t>(t0u * 16.0f);
    a.v = static_cast<uint16_t>(t0v * 16.0f);

    GSVertex &b = batch.vertices[1];
    b.x = x1;
    b.y = y1;
    b.u = static_cast<uint16_t>(t1u * 16.0f);
    b.v = static_cast<uint16_t>(t1v * 16.0f);
    return batch;
}

// The 1:1 reference sprite (case a): every other case is compared to it.
GSPrimitiveBatch oneToOne() {
    return makeSprite(0, 0, 22, 16, 0, 0, 22, 16);
}

void testOneToOne() {
    const GsSpriteMap map = gsSpriteMap(oneToOne(), kScale);
    expectMap(map, "1:1", 0.125f, 0.125f, 0.125f, 0.125f, 0, 21, 0, 15);
}

void testSourceWiderThanSprite() {
    // 22 screen pixels reading 23 texels: the last texel is never sampled.
    const GSPrimitiveBatch batch = makeSprite(0, 0, 22, 16, 0, 0, 23, 16);
    expectMap(gsSpriteMap(batch, kScale), "fonte",
              0.125f, -0.875f, 0.125f, 0.125f, 0, 21, 0, 15);
}

void testHalfTexelOffset() {
    const GSPrimitiveBatch batch = makeSprite(0, 0, 22, 16, 0.5f, 0, 22.5f, 16);
    expectMap(gsSpriteMap(batch, kScale), "meio texel",
              -0.375f, -0.375f, 0.125f, 0.125f, 0, 21, 0, 15);
}

void testQuarterTexelSubpixel() {
    // Screen 0..16 reads texels 0.75..4.75: a slow step, not consecutive.
    const GSPrimitiveBatch batch = makeSprite(0, 0, 16, 16, 0.75f, 0, 4.75f, 16);
    expectMap(gsSpriteMap(batch, kScale), "meio texel lento",
              0.03125f, 0.03125f, 0.125f, 0.125f, 0, 4, 0, 15);
}

void testScissorClipsStart() {
    GSPrimitiveBatch batch = oneToOne();
    batch.state.context.scissor.x0 = 10;
    expectMap(gsSpriteMap(batch, kScale), "scissor x0",
              0.125f, 0.125f, 0.125f, 0.125f, 10, 21, 0, 15);
}

void testMirroredIsValid() {
    // Screen 0..16 reads texels 16 down to 0: a negative step.
    const GSPrimitiveBatch batch = makeSprite(0, 0, 16, 16, 16, 0, 0, 16);
    expectMap(gsSpriteMap(batch, kScale), "espelhado",
              0.875f, 0.875f, 0.125f, 0.125f, 1, 16, 0, 15);
}

void testMirroredNotOneToOne() {
    // Screen 0..16 reads texels 16 down to 8: a mirrored slow step (m = -0.5).
    const GSPrimitiveBatch batch = makeSprite(0, 0, 16, 16, 16, 0, 8, 16);
    expectMap(gsSpriteMap(batch, kScale), "espelhado nao 1:1",
              0.4375f, 0.4375f, 0.125f, 0.125f, 8, 16, 0, 15);
}

void testOffsetAndVertexOrder() {
    {
        // XYOFFSET of 1024 pixels, with the vertices shifted by the same amount.
        GSPrimitiveBatch batch = makeSprite(1024, 1024, 1046, 1040, 0, 0, 22, 16);
        batch.state.context.xyoffset.ofx = 1024 * 16;
        batch.state.context.xyoffset.ofy = 1024 * 16;
        expectMap(gsSpriteMap(batch, kScale), "xyoffset",
                  0.125f, 0.125f, 0.125f, 0.125f, 0, 21, 0, 15);
    }
    {
        // Same 1:1 sprite with the vertices in reverse order.
        const GSPrimitiveBatch batch = makeSprite(22, 16, 0, 0, 22, 16, 0, 0);
        expectMap(gsSpriteMap(batch, kScale), "vertices invertidos",
                  0.125f, 0.125f, 0.125f, 0.125f, 0, 21, 0, 15);
    }
}

void testSubpixelStart() {
    // Screen 0.25..16.25 reading texels 0..16.
    const GSPrimitiveBatch batch = makeSprite(0.25f, 0, 16.25f, 16, 0, 0, 16, 16);
    expectMap(gsSpriteMap(batch, kScale), "inicio subpixel",
              -0.625f, -0.625f, 0.125f, 0.125f, 0, 15, 0, 15);
}

void testScale2() {
    expectMap(gsSpriteMap(oneToOne(), 2u), "escala 2",
              0.25f, 0.25f, 0.25f, 0.25f, 0, 21, 0, 15);
}

void testTextureHeight16() {
    {
        // Valid: last V texel is 15 on a 16-texel texture.
        GSPrimitiveBatch batch = makeSprite(0, 0, 22, 16, 0.5f, 0, 22.5f, 16);
        batch.state.textureHeight = 16;
        expectMap(gsSpriteMap(batch, kScale), "textura 16 alta",
                  -0.375f, -0.375f, 0.125f, 0.125f, 0, 21, 0, 15);
    }
    {
        // Invalid: V 0..17 over 17 rows reads texel 16, which is out of range.
        GSPrimitiveBatch batch = makeSprite(0, 0, 22, 17, 0, 0, 22, 17);
        batch.state.textureHeight = 16;
        expectInvalid(batch, kScale, "textura 16 alta, V ate 17 invalido");
    }
}

void testScissorLimits() {
    {
        GSPrimitiveBatch batch = oneToOne();
        batch.state.context.scissor.x1 = 9;
        expectMap(gsSpriteMap(batch, kScale), "scissor x1",
                  0.125f, 0.125f, 0.125f, 0.125f, 0, 9, 0, 15);
    }
    {
        GSPrimitiveBatch batch = oneToOne();
        batch.state.context.scissor.y0 = 3;
        batch.state.context.scissor.y1 = 10;
        expectMap(gsSpriteMap(batch, kScale), "scissor y",
                  0.125f, 0.125f, 0.125f, 0.125f, 0, 21, 3, 10);
    }
}

void testSlopeLimit() {
    {
        // Step of 1.2 texels per pixel is inside the 1.25 bound.
        const GSPrimitiveBatch batch = makeSprite(0, 0, 20, 16, 0, 0, 24, 16);
        expectMap(gsSpriteMap(batch, kScale), "m=1.2",
                  0.15f, 0.15f, 0.125f, 0.125f, 0, 22, 0, 15, 1e-4f);
    }
    {
        // Step of 1.3 texels per pixel is beyond the bound.
        const GSPrimitiveBatch batch = makeSprite(0, 0, 20, 16, 0, 0, 26, 16);
        expectInvalid(batch, kScale, "m=1.3 invalido");
    }
}

void testWideTextureScissorStart() {
    // 512-texel texture, screen 0..300 reads texels 0..299, scissor starts at 1.
    GSPrimitiveBatch batch = makeSprite(0, 0, 300, 16, 0, 0, 299, 16);
    batch.state.textureWidth = 512;
    batch.state.context.scissor.x0 = 1;
    const GsSpriteMap map = gsSpriteMap(batch, kScale);
    check(map.valid, "textura 512 escissor x0=1 valida");
    if (map.valid) {
        expectEq("textura 512 escissor x0=1", "minU", map.minU, 1);
    }
}

void testInvalid() {
    {
        GSPrimitiveBatch batch = oneToOne();
        batch.state.prim.type = GS_PRIM_TRIANGLE;
        expectInvalid(batch, kScale, "triangulo invalido");
    }
    {
        GSPrimitiveBatch batch = oneToOne();
        batch.state.prim.fst = false;
        expectInvalid(batch, kScale, "!fst invalido");
    }
    {
        GSPrimitiveBatch batch = oneToOne();
        batch.state.prim.tme = false;
        expectInvalid(batch, kScale, "!tme invalido");
    }
    {
        GSPrimitiveBatch batch = oneToOne();
        batch.state.linearFilter = true;
        expectInvalid(batch, kScale, "linear invalido");
    }
    {
        // Step of 2 texels per pixel is beyond the 1.25 bound.
        const GSPrimitiveBatch batch = makeSprite(0, 0, 16, 16, 0, 0, 32, 16);
        expectInvalid(batch, kScale, "m=2 invalido");
    }
    {
        // Texels 60..75 do not fit in a 64-texel texture.
        const GSPrimitiveBatch batch = makeSprite(0, 0, 16, 16, 60, 0, 76, 16);
        expectInvalid(batch, kScale, "fora da textura invalido");
    }
    {
        // Zero width on screen.
        const GSPrimitiveBatch batch = makeSprite(5, 0, 5, 16, 0, 0, 16, 16);
        expectInvalid(batch, kScale, "largura zero invalida");
    }
    {
        expectInvalid(oneToOne(), 0u, "escala zero invalida");
    }
}

// --- GsVideoDetector -------------------------------------------------------

using dq8::gfx::GsVideoDetector;

// Video frame: 512x448 pixels as 32x28 blocks at dbp 0x2a00, dbw 8.
constexpr uint32_t kVideoBase = 0x2a00u;
constexpr uint32_t kVideoBw = 8u;
constexpr uint32_t kClutBase = 0x3f00u;

// A transfer of rrw x rrh CT32 pixels at (dsax,dsay) into dbp/dbw.
GSTransferCommand makeTransfer(uint32_t dbp, uint32_t dbw, uint32_t direction,
                               uint32_t dsax, uint32_t dsay,
                               uint32_t rrw, uint32_t rrh) {
    GSTransferCommand c{};
    c.bitbltbuf.dbp = dbp;
    c.bitbltbuf.dbw = static_cast<uint8_t>(dbw);
    c.bitbltbuf.dpsm = static_cast<uint8_t>(GS_PSM_CT32);
    c.trxpos.dsax = static_cast<uint16_t>(dsax);
    c.trxpos.dsay = static_cast<uint16_t>(dsay);
    c.trxreg.rrw = static_cast<uint16_t>(rrw);
    c.trxreg.rrh = static_cast<uint16_t>(rrh);
    c.direction = direction;
    return c;
}

// Block i of a cols-wide grid of 16x16 blocks, sent row by row.
void sendBlock(GsVideoDetector &det, uint32_t dbp, uint32_t dbw,
               uint32_t i, uint32_t cols) {
    det.noteTransfer(makeTransfer(dbp, dbw, 0u, (i % cols) * 16u,
                                  (i / cols) * 16u, 16u, 16u));
}

// The first count blocks of the 512x448 video frame.
void sendVideoBlocks(GsVideoDetector &det, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i)
        sendBlock(det, kVideoBase, kVideoBw, i, 32u);
}

void expectVideo(const GsVideoDetector &det, uint32_t tbp0, uint32_t tbw,
                 uint32_t width, uint32_t height, const char *name) {
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint64_t gen = 0u;
    const bool ok = det.match(tbp0, tbw, GS_PSM_CT32, w, h, gen);
    check(ok, name);
    if (ok) {
        expectEq(name, "width", w, width);
        expectEq(name, "height", h, height);
    }
}

void expectNoVideo(const GsVideoDetector &det, uint32_t tbp0, uint32_t tbw,
                   const char *name) {
    uint32_t w = 1u;
    uint32_t h = 1u;
    uint64_t gen = 1u;
    check(!det.match(tbp0, tbw, GS_PSM_CT32, w, h, gen), name);
    expectEq(name, "width zerada", w, 0u);
    expectEq(name, "height zerada", h, 0u);
    check(gen == 0u, "generation zerada em falha");
}

// The generation the video reports, or zero when it does not match.
uint64_t videoGeneration(const GsVideoDetector &det, uint32_t tbp0, uint32_t tbw) {
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint64_t gen = 0u;
    det.match(tbp0, tbw, GS_PSM_CT32, w, h, gen);
    return gen;
}

void testVideoBlocksMatch() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    expectVideo(det, kVideoBase, kVideoBw, 512u, 448u, "896 blocos casam 512x448");
}

void testVideoTileCountBoundary() {
    // After 255 blocks the bounding box is already 512x128, so only the tile
    // count can keep it from matching.
    GsVideoDetector det;
    sendVideoBlocks(det, 255);
    expectNoVideo(det, kVideoBase, kVideoBw, "255 blocos nao casam");
    sendBlock(det, kVideoBase, kVideoBw, 255u, 32u);
    expectVideo(det, kVideoBase, kVideoBw, 512u, 128u, "256 blocos casam");
}

void testUploadOverVideoClears() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 0u, 0u, 0u, 512u, 512u));
    expectNoVideo(det, kVideoBase, kVideoBw, "upload 512x512 no mesmo dbp zera");
}

void testDistantTransferKeepsVideo() {
    // Pages of dbp 0x0000 do not overlap the video pages (336..447).
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    det.noteTransfer(makeTransfer(0x0000u, kVideoBw, 0u, 0u, 0u, 64u, 64u));
    expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                "transferencia distante nao zera");
}

void testOtherTargetDoesNotMatch() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    expectNoVideo(det, kVideoBase + 0x20u, kVideoBw, "outro tbp0 nao casa");
    expectNoVideo(det, kVideoBase, kVideoBw + 1u, "outro tbw nao casa");
}

void testUnalignedBlocksNotCounted() {
    for (const uint32_t offset : {8u, 0u}) {
        GsVideoDetector det;
        for (uint32_t i = 0; i < 300u; ++i) {
            const uint32_t dsax = (i % 32u) * 16u + (offset == 8u ? 8u : 0u);
            const uint32_t dsay = (i / 32u) * 16u + (offset == 0u ? 8u : 0u);
            det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 0u, dsax, dsay,
                                          16u, 16u));
        }
        expectNoVideo(det, kVideoBase, kVideoBw,
                      offset == 8u ? "dsax nao multiplo de 16 nao conta"
                                   : "dsay nao multiplo de 16 nao conta");
        // Only the 256 aligned blocks count, so the generation is exactly 256.
        sendVideoBlocks(det, 256u);
        check(videoGeneration(det, kVideoBase, kVideoBw) == 256u,
              "bloco nao alinhado nao avanca generation");
    }
}

void testNonZeroDirectionNotBlock() {
    {
        // Local to local: writes memory, but is not a host block.
        GsVideoDetector det;
        for (uint32_t i = 0; i < 896u; ++i) {
            det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 2u,
                                          (i % 32u) * 16u, (i / 32u) * 16u, 16u, 16u));
        }
        expectNoVideo(det, kVideoBase, kVideoBw, "direcao 2 nao conta como bloco");
        // The 896 copies were not blocks, so 256 real blocks give generation 256.
        sendVideoBlocks(det, 256u);
        check(videoGeneration(det, kVideoBase, kVideoBw) == 256u,
              "direcao 2 nao avanca generation");
    }
    {
        // Local to host reads memory, so it neither counts nor clears.
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        const uint64_t before = videoGeneration(det, kVideoBase, kVideoBw);
        for (uint32_t i = 0; i < 896u; ++i) {
            det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 1u,
                                          (i % 32u) * 16u, (i / 32u) * 16u, 16u, 16u));
        }
        expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                    "direcao 1 nao zera nem conta");
        check(videoGeneration(det, kVideoBase, kVideoBw) == before,
              "direcao 1 nao avanca generation");
    }
}

void testResetClearsEverything() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    check(videoGeneration(det, kVideoBase, kVideoBw) > 0u, "generation avanca antes do reset");
    det.reset();
    expectNoVideo(det, kVideoBase, kVideoBw, "reset zera os slots");
}

void testGenerationCountsAcceptedBlocks() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    check(videoGeneration(det, kVideoBase, kVideoBw) == 896u,
          "generation cresce a cada bloco");

    det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 0u, 0u, 0u, 512u, 512u));
    expectNoVideo(det, kVideoBase, kVideoBw, "upload zera o video");

    // The upload did not advance the counter, so these 256 blocks take 897..1152.
    sendVideoBlocks(det, 256u);
    check(videoGeneration(det, kVideoBase, kVideoBw) == 1152u,
          "upload nao avanca generation");
}

void testVideoSurvivesClutBlocks() {
    // CLUT blocks interleave with the frame's blocks. They never match and
    // never disturb the video's slot.
    GsVideoDetector det;
    for (uint32_t i = 0; i < 896u; ++i) {
        sendBlock(det, kVideoBase, kVideoBw, i, 32u);
        det.noteTransfer(makeTransfer(kClutBase, 1u, 0u, 0u, 0u, 16u, 16u));
    }
    expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                "video sobrevive a blocos de CLUT");
    expectNoVideo(det, kClutBase, 1u, "blocos de CLUT nao casam");
}

void testEvictsLeastRecentlyUsed() {
    // Eight slots: the video plus seven single-block destinations.
    {
        // The video was used longest ago, so a ninth destination evicts it.
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        for (uint32_t k = 0; k < 7u; ++k)
            det.noteTransfer(makeTransfer(0x1000u + 0x100u * k, 1u, 0u, 0u, 0u, 16u, 16u));
        expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                    "oito slots nao despejam o video");
        det.noteTransfer(makeTransfer(0x1000u + 0x700u, 1u, 0u, 0u, 0u, 16u, 16u));
        expectNoVideo(det, kVideoBase, kVideoBw,
                      "nono destino despeja o usado ha mais tempo (video)");
    }
    {
        // A video block just before the ninth destination makes the video the
        // most recent, so the oldest single-block slot goes instead.
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        for (uint32_t k = 0; k < 7u; ++k)
            det.noteTransfer(makeTransfer(0x1000u + 0x100u * k, 1u, 0u, 0u, 0u, 16u, 16u));
        sendBlock(det, kVideoBase, kVideoBw, 0u, 32u);
        det.noteTransfer(makeTransfer(0x1000u + 0x700u, 1u, 0u, 0u, 0u, 16u, 16u));
        expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                    "video recente sobrevive ao despejo");
    }
}

void testNonBlockUploadInsideVideoClears() {
    // 0x2b00 is page 344, inside the video's pages 336..447.
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    det.noteTransfer(makeTransfer(0x2b00u, kVideoBw, 0u, 0u, 0u, 64u, 64u));
    expectNoVideo(det, kVideoBase, kVideoBw, "upload 64x64 dentro da faixa zera");
}

void testLocalCopyOverVideoClears() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 2u, 0u, 0u, 512u, 448u));
    expectNoVideo(det, kVideoBase, kVideoBw, "copia local->local sobre o video zera");
}

void testSmallBlocksOverVideoClear() {
    {
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        det.noteTransfer(makeTransfer(kVideoBase, 1u, 0u, 0u, 0u, 16u, 16u));
        expectNoVideo(det, kVideoBase, kVideoBw,
                      "bloco 16x16 em (0x2a00, dbw 1) zera o video");
    }
    {
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        det.noteTransfer(makeTransfer(kVideoBase + 0x20u, 1u, 0u, 0u, 0u, 16u, 16u));
        expectNoVideo(det, kVideoBase, kVideoBw,
                      "bloco 16x16 em (0x2a20, dbw 1) zera o video");
    }
}

void testOtherPsmDoesNotMatch() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    uint32_t w = 1u;
    uint32_t h = 1u;
    uint64_t gen = 1u;
    check(!det.match(kVideoBase, kVideoBw, GS_PSM_CT16, w, h, gen),
          "video com psm CT16 nao casa");
    expectEq("video com psm CT16", "width zerada", w, 0u);
    expectEq("video com psm CT16", "height zerada", h, 0u);
    check(gen == 0u, "video com psm CT16 generation zerada");
}

void testWrongShapeDoesNotMatch() {
    {
        // 256 blocks as 128x512: too narrow.
        GsVideoDetector det;
        for (uint32_t i = 0; i < 256u; ++i)
            sendBlock(det, kVideoBase, kVideoBw, i, 8u);
        expectNoVideo(det, kVideoBase, kVideoBw, "256 blocos 128x512 nao casam");
    }
    {
        // 256 blocks as 1024x64: too short.
        GsVideoDetector det;
        for (uint32_t i = 0; i < 256u; ++i)
            sendBlock(det, kVideoBase, 16u, i, 64u);
        expectNoVideo(det, kVideoBase, 16u, "256 blocos 1024x64 nao casam");
    }
}

void testNonCt32BlocksDoNotCount() {
    // 896 blocks of 16x16 in CT16 never match at the video's destination.
    GsVideoDetector det;
    for (uint32_t i = 0; i < 896u; ++i) {
        GSTransferCommand c = makeTransfer(kVideoBase, kVideoBw, 0u,
                                           (i % 32u) * 16u, (i / 32u) * 16u, 16u, 16u);
        c.bitbltbuf.dpsm = static_cast<uint8_t>(GS_PSM_CT16);
        det.noteTransfer(c);
    }
    expectNoVideo(det, kVideoBase, kVideoBw, "896 blocos 16x16 nao CT32 nao casam");
}

void testHostReadAndDeactivatedKeepVideo() {
    // Direction 1 (local to host) and 3 (deactivated) do not touch the video.
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 1u, 0u, 0u, 512u, 448u));
    det.noteTransfer(makeTransfer(kVideoBase, kVideoBw, 3u, 0u, 0u, 512u, 448u));
    expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                "direcao 1 e 3 sobre o video nao zeram");
}

void testGenerationTracksVideoOnly() {
    GsVideoDetector det;
    sendVideoBlocks(det, 896);
    const uint64_t first = videoGeneration(det, kVideoBase, kVideoBw);
    check(first > 0u, "video tem generation");

    // CLUT blocks at 0x3f78 and 0x3f7c (page 507) leave the video alone.
    det.noteTransfer(makeTransfer(0x3f78u, 1u, 0u, 0u, 0u, 16u, 16u));
    det.noteTransfer(makeTransfer(0x3f7cu, 1u, 0u, 0u, 0u, 16u, 16u));
    check(videoGeneration(det, kVideoBase, kVideoBw) == first,
          "blocos de CLUT nao mudam a generation do video");

    // A new block of the video advances its generation.
    sendBlock(det, kVideoBase, kVideoBw, 0u, 32u);
    const uint64_t second = videoGeneration(det, kVideoBase, kVideoBw);
    check(second > first, "bloco novo do video avanca a generation");

    // A video seen after reset is newer than the one before it.
    det.reset();
    sendVideoBlocks(det, 896);
    check(videoGeneration(det, kVideoBase, kVideoBw) > second,
          "video apos reset tem generation maior");
}

void testInvalidatePagesClearsOnlyOverlap() {
    {
        // Page 340 is inside the video's pages 336..447.
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        dq8::gfx::GsPageSet inside;
        inside.set(340u);
        det.invalidatePages(inside);
        expectNoVideo(det, kVideoBase, kVideoBw, "invalidatePages dentro da faixa zera");
    }
    {
        // Page 0 is outside the video's pages.
        GsVideoDetector det;
        sendVideoBlocks(det, 896);
        dq8::gfx::GsPageSet outside;
        outside.set(0u);
        det.invalidatePages(outside);
        expectVideo(det, kVideoBase, kVideoBw, 512u, 448u,
                    "invalidatePages fora da faixa nao zera");
    }
}

}  // namespace

int main() {
    testOneToOne();
    testSourceWiderThanSprite();
    testHalfTexelOffset();
    testQuarterTexelSubpixel();
    testScissorClipsStart();
    testMirroredIsValid();
    testMirroredNotOneToOne();
    testOffsetAndVertexOrder();
    testSubpixelStart();
    testScale2();
    testTextureHeight16();
    testWideTextureScissorStart();
    testScissorLimits();
    testSlopeLimit();
    testInvalid();
    testVideoBlocksMatch();
    testVideoTileCountBoundary();
    testUploadOverVideoClears();
    testDistantTransferKeepsVideo();
    testOtherTargetDoesNotMatch();
    testUnalignedBlocksNotCounted();
    testNonZeroDirectionNotBlock();
    testResetClearsEverything();
    testGenerationCountsAcceptedBlocks();
    testVideoSurvivesClutBlocks();
    testEvictsLeastRecentlyUsed();
    testNonBlockUploadInsideVideoClears();
    testLocalCopyOverVideoClears();
    testSmallBlocksOverVideoClear();
    testOtherPsmDoesNotMatch();
    testWrongShapeDoesNotMatch();
    testNonCt32BlocksDoNotCount();
    testHostReadAndDeactivatedKeepVideo();
    testGenerationTracksVideoOnly();
    testInvalidatePagesClearsOnlyOverlap();

    if (g_failures != 0) {
        std::printf("gs-2d: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs-2d: all cases passed\n");
    return 0;
}
