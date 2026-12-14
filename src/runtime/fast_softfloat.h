#pragma once

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

namespace dq8 {

namespace fast_softfloat_detail {

using Function = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
inline std::array<Function, 16> g_originals{};

inline bool isNormalOrZeroBits64(uint64_t bits) noexcept {
    const uint64_t exp = bits & 0x7FF0000000000000ull;
    if (exp == 0x7FF0000000000000ull)
        return false; // Inf or NaN
    if (exp != 0ull)
        return true;  // Normal double
    return (bits & 0x7FFFFFFFFFFFFFFFull) == 0ull; // True +-0.0; reject subnormals
}

inline bool isNormalOrZeroBits32(uint32_t bits) noexcept {
    const uint32_t exp = bits & 0x7F800000u;
    if (exp == 0x7F800000u)
        return false; // Inf or NaN
    if (exp != 0u)
        return true;  // Normal float
    return (bits & 0x7FFFFFFFu) == 0u; // True +-0.0; reject subnormals
}

inline int32_t dpcmpExact(uint64_t aBits, uint64_t bBits) noexcept {
    const double a = std::bit_cast<double>(aBits);
    const double b = std::bit_cast<double>(bBits);
    if (std::isnan(a) || std::isnan(b))
        return 1;
    return (a < b) ? -1 : (a > b ? 1 : 0);
}

// 0: fptodp (0x0013bfc0) - input $f12 -> output $v0 (64-bit IEEE double)
inline void fast_fptodp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const float f = ctx->f[12];
    const uint32_t fBits = std::bit_cast<uint32_t>(f);
    if (isNormalOrZeroBits32(fBits)) {
        const double d = static_cast<double>(f);
        SET_GPR_U64(ctx, 2, std::bit_cast<uint64_t>(d));
        ctx->pc = GPR_U32(ctx, 31);
        return;
    }
    g_originals[0](rdram, ctx, runtime);
}

// 1: dptofp (0x0013cb78) - input $a0 (64-bit double) -> output $f0
inline void fast_dptofp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    if (isNormalOrZeroBits64(aBits)) {
        const float f = static_cast<float>(std::bit_cast<double>(aBits));
        if (isNormalOrZeroBits32(std::bit_cast<uint32_t>(f))) {
            ctx->f[0] = f;
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
    }
    g_originals[1](rdram, ctx, runtime);
}

// 2: dpadd (0x0013c3f8)
inline void fast_dpadd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    const uint64_t bBits = GPR_U64(ctx, 5);
    if (isNormalOrZeroBits64(aBits) && isNormalOrZeroBits64(bBits)) {
        const double r = std::bit_cast<double>(aBits) + std::bit_cast<double>(bBits);
        const uint64_t rBits = std::bit_cast<uint64_t>(r);
        if (isNormalOrZeroBits64(rBits)) {
            SET_GPR_U64(ctx, 2, rBits);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
    }
    g_originals[2](rdram, ctx, runtime);
}

// 3: dpsub (0x0013c450)
inline void fast_dpsub(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    const uint64_t bBits = GPR_U64(ctx, 5);
    if (isNormalOrZeroBits64(aBits) && isNormalOrZeroBits64(bBits)) {
        const double r = std::bit_cast<double>(aBits) - std::bit_cast<double>(bBits);
        const uint64_t rBits = std::bit_cast<uint64_t>(r);
        if (isNormalOrZeroBits64(rBits)) {
            SET_GPR_U64(ctx, 2, rBits);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
    }
    g_originals[3](rdram, ctx, runtime);
}

// 4: dpmul (0x0013c4b8)
inline void fast_dpmul(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    const uint64_t bBits = GPR_U64(ctx, 5);
    if (isNormalOrZeroBits64(aBits) && isNormalOrZeroBits64(bBits)) {
        const double r = std::bit_cast<double>(aBits) * std::bit_cast<double>(bBits);
        const uint64_t rBits = std::bit_cast<uint64_t>(r);
        if (isNormalOrZeroBits64(rBits)) {
            SET_GPR_U64(ctx, 2, rBits);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
    }
    g_originals[4](rdram, ctx, runtime);
}

// 5: dpdiv (0x0013c740)
inline void fast_dpdiv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    const uint64_t bBits = GPR_U64(ctx, 5);
    if (isNormalOrZeroBits64(aBits) && isNormalOrZeroBits64(bBits)) {
        const double b = std::bit_cast<double>(bBits);
        if (b != 0.0) {
            const double r = std::bit_cast<double>(aBits) / b;
            const uint64_t rBits = std::bit_cast<uint64_t>(r);
            if (isNormalOrZeroBits64(rBits)) {
                SET_GPR_U64(ctx, 2, rBits);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
    }
    g_originals[5](rdram, ctx, runtime);
}

// 6: dpcmp (0x0013c9a0)
inline void fast_dpcmp(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_S32(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)));
    ctx->pc = GPR_U32(ctx, 31);
}

// 7: litodp (0x0013c9f0)
inline void fast_litodp(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    const double d = static_cast<double>(GPR_S32(ctx, 4));
    SET_GPR_U64(ctx, 2, std::bit_cast<uint64_t>(d));
    ctx->pc = GPR_U32(ctx, 31);
}

// 8: dptoli (0x0013caa8)
inline void fast_dptoli(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    if (isNormalOrZeroBits64(aBits)) {
        const double d = std::bit_cast<double>(aBits);
        if (d >= -2147483648.0 && d <= 2147483647.0) {
            SET_GPR_S32(ctx, 2, static_cast<int32_t>(d));
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
    }
    g_originals[8](rdram, ctx, runtime);
}

// 9: dptoul (0x0013cbd0)
inline void fast_dptoul(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const uint64_t aBits = GPR_U64(ctx, 4);
    if (isNormalOrZeroBits64(aBits)) {
        const double d = std::bit_cast<double>(aBits);
        if (d >= 0.0 && d < 4294967296.0) {
            SET_GPR_S32(ctx, 2, static_cast<int32_t>(static_cast<uint32_t>(d)));
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
    }
    g_originals[9](rdram, ctx, runtime);
}

// 10..15: _dpfge, _dpfgt, _dpfle, _dpflt, _dpfne, _dpfeq
inline void fast_dpfge(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_U64(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)) >= 0 ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

inline void fast_dpfgt(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_U64(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)) > 0 ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

inline void fast_dpfle(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_U64(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)) <= 0 ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

inline void fast_dpflt(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_U64(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)) < 0 ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

inline void fast_dpfne(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_U64(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)) != 0 ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

inline void fast_dpfeq(uint8_t *, R5900Context *ctx, PS2Runtime *) {
    SET_GPR_U64(ctx, 2, dpcmpExact(GPR_U64(ctx, 4), GPR_U64(ctx, 5)) == 0 ? 1u : 0u);
    ctx->pc = GPR_U32(ctx, 31);
}

} // namespace fast_softfloat_detail

inline bool installFastSoftFloat(PS2Runtime &runtime) {
    struct Entry {
        uint32_t addr;
        fast_softfloat_detail::Function fn;
    };
    constexpr Entry kTable[16] = {
        {0x0013bfc0u, fast_softfloat_detail::fast_fptodp},
        {0x0013cb78u, fast_softfloat_detail::fast_dptofp},
        {0x0013c3f8u, fast_softfloat_detail::fast_dpadd},
        {0x0013c450u, fast_softfloat_detail::fast_dpsub},
        {0x0013c4b8u, fast_softfloat_detail::fast_dpmul},
        {0x0013c740u, fast_softfloat_detail::fast_dpdiv},
        {0x0013c9a0u, fast_softfloat_detail::fast_dpcmp},
        {0x0013c9f0u, fast_softfloat_detail::fast_litodp},
        {0x0013caa8u, fast_softfloat_detail::fast_dptoli},
        {0x0013cbd0u, fast_softfloat_detail::fast_dptoul},
        {0x00100230u, fast_softfloat_detail::fast_dpfge},
        {0x00100260u, fast_softfloat_detail::fast_dpfgt},
        {0x00100280u, fast_softfloat_detail::fast_dpfle},
        {0x001002b0u, fast_softfloat_detail::fast_dpflt},
        {0x001002d0u, fast_softfloat_detail::fast_dpfne},
        {0x001002f0u, fast_softfloat_detail::fast_dpfeq},
    };
    for (size_t i = 0; i < 16u; ++i) {
        fast_softfloat_detail::g_originals[i] = runtime.lookupFunctionOrNull(kTable[i].addr);
        if (!fast_softfloat_detail::g_originals[i])
            return false;
    }
    for (size_t i = 0; i < 16u; ++i) {
        if (!runtime.replaceFunction(kTable[i].addr, kTable[i].fn))
            return false;
    }
    return true;
}

} // namespace dq8
