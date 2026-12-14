#include "vu_bounds.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

extern std::atomic<bool> g_gsFrontendTiming;
extern std::atomic<bool> g_cpuFineTiming;
std::atomic<uint64_t> g_dq8VuBoundsCalls{0};
std::atomic<uint64_t> g_dq8VuBoundsNanos{0};

namespace dq8 {
namespace {
using Function = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
std::array<Function, 3> originals{};

inline __m128 sseFlushDenormals(__m128 value) noexcept {
    const __m128i bits = _mm_castps_si128(value);
    const __m128i expMask = _mm_set1_epi32(0x7F800000);
    const __m128i exp = _mm_and_si128(bits, expMask);
    const __m128i isZeroExp = _mm_cmpeq_epi32(exp, _mm_setzero_si128());
    const __m128i signMask = _mm_set1_epi32(static_cast<int32_t>(0x80000000u));
    const __m128i cleanZero = _mm_and_si128(bits, signMask);
    const __m128i isMaxExp = _mm_cmpeq_epi32(exp, expMask);
    const __m128i clampedInf = _mm_or_si128(cleanZero, _mm_set1_epi32(0x7F7FFFFF));
    __m128i out = _mm_or_si128(_mm_and_si128(isZeroExp, cleanZero), _mm_andnot_si128(isZeroExp, bits));
    out = _mm_or_si128(_mm_and_si128(isMaxExp, clampedInf), _mm_andnot_si128(isMaxExp, out));
    return _mm_castsi128_ps(out);
}

inline bool sseSubXyzFlags(__m128 left, __m128 right, __m128 &outRes, uint32_t &outCur, uint32_t &outMac) noexcept {
    const __m128 l = sseFlushDenormals(left);
    const __m128 r = sseFlushDenormals(right);
    // Compute exact IEEE-754 double subtraction and truncate low 29 mantissa bits toward zero,
    // matching VU0 FMAC bit-for-bit without serializing _mm_setcsr pipeline flushes.
    const __m128d dL01 = _mm_cvtps_pd(l);
    const __m128d dR01 = _mm_cvtps_pd(r);
    const __m128d dExact01 = _mm_sub_pd(dL01, dR01);
    const __m128i truncMask = _mm_set1_epi64x(static_cast<int64_t>(~uint64_t(0x1FFFFFFFull)));
    const __m128d dTrunc01 = _mm_castsi128_pd(_mm_and_si128(_mm_castpd_si128(dExact01), truncMask));
    const __m128 f01 = _mm_cvtpd_ps(dTrunc01);

    const __m128 lHi = _mm_movehl_ps(l, l);
    const __m128 rHi = _mm_movehl_ps(r, r);
    const __m128d dExact2 = _mm_sub_sd(_mm_cvtps_pd(lHi), _mm_cvtps_pd(rHi));
    const __m128d dTrunc2 = _mm_castsi128_pd(_mm_and_si128(_mm_castpd_si128(dExact2), truncMask));
    const __m128 f2 = _mm_cvtsd_ss(_mm_setzero_ps(), dTrunc2);

    const __m128 res = _mm_movelh_ps(f01, f2);
    const __m128i magMask = _mm_set1_epi32(0x7FFFFFFF);
    const __m128i expMask = _mm_set1_epi32(0x7F800000);
    const __m128i zero = _mm_setzero_si128();
    const __m128i lExp = _mm_srli_epi32(_mm_and_si128(_mm_castps_si128(l), expMask), 23);
    const __m128i rExp = _mm_srli_epi32(_mm_and_si128(_mm_castps_si128(r), expMask), 23);
    const __m128i eitherZero = _mm_or_si128(_mm_cmpeq_epi32(lExp, zero), _mm_cmpeq_epi32(rExp, zero));
    const __m128i expDiff = _mm_sub_epi32(lExp, rExp);
    const __m128i closeExp = _mm_and_si128(
        _mm_cmpgt_epi32(expDiff, _mm_set1_epi32(-29)),
        _mm_cmplt_epi32(expDiff, _mm_set1_epi32(29)));
    const __m128i exactPair = _mm_or_si128(eitherZero, closeExp);

    const __m128i resBits = _mm_castps_si128(res);
    const __m128i mag = _mm_and_si128(resBits, magMask);
    const __m128i resZero = _mm_cmpeq_epi32(mag, zero);

    // Normal finite float strictly in [FLT_MIN, FLT_MAX) has exponent in [1, 254] and mag < 0x7F7FFFFF,
    // or exact zero with exactPair guarantees double(l) - double(r) had zero rounding error.
    const __m128i exactZero01 = _mm_castpd_si128(_mm_cmpeq_pd(dExact01, _mm_setzero_pd()));
    const __m128i exactZero2 = _mm_castpd_si128(_mm_cmpeq_sd(dExact2, _mm_setzero_pd()));
    const __m128i isExactZero = _mm_castps_si128(_mm_shuffle_ps(
        _mm_castsi128_ps(exactZero01), _mm_castsi128_ps(exactZero2), _MM_SHUFFLE(0, 0, 2, 0)));
    const __m128i normal = _mm_and_si128(
        _mm_cmpgt_epi32(mag, _mm_set1_epi32(0x007FFFFF)),
        _mm_cmplt_epi32(mag, _mm_set1_epi32(0x7F7FFFFF)));
    const __m128i safe = _mm_and_si128(exactPair,
        _mm_or_si128(normal, _mm_and_si128(resZero, isExactZero)));
    if ((_mm_movemask_ps(_mm_castsi128_ps(safe)) & 0x7) != 0x7)
        return false;

    outRes = res;
    const uint32_t zMask = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(resZero))) & 0x7u;
    const uint32_t sMask = static_cast<uint32_t>(_mm_movemask_ps(res)) & 0x7u;
    // Reverse 3-bit mask: lane 0 -> bit 3 (8), lane 1 -> bit 2 (4), lane 2 -> bit 1 (2).
    static constexpr uint8_t kMacNibble[8] = {0u, 8u, 4u, 12u, 2u, 10u, 6u, 14u};
    outMac = kMacNibble[zMask] | (static_cast<uint32_t>(kMacNibble[sMask]) << 4u);
    outCur = (zMask != 0u ? 1u : 0u) | (sMask != 0u ? 2u : 0u);
    return true;
}

float operand(float value) {
    auto bits = std::bit_cast<uint32_t>(value);
    const auto exponent = bits & 0x7f800000u;
    if (exponent == 0u) bits &= 0x80000000u;
    else if (exponent == 0x7f800000u) bits = (bits & 0x80000000u) | 0x7f7fffffu;
    return std::bit_cast<float>(bits);
}

struct Flags { uint32_t current = 0, mac = 0; };
struct VuRoundGuard {
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__)
    unsigned int prevCsr = _mm_getcsr();
    bool changed = (prevCsr & 0x6000u) != 0x6000u;
    VuRoundGuard() noexcept {
        if (changed) _mm_setcsr(prevCsr | 0x6000u);
    }
    ~VuRoundGuard() noexcept {
        if (changed) _mm_setcsr((_mm_getcsr() & ~0x6000u) | (prevCsr & 0x6000u));
    }
#else
    int prevMode = std::fegetround();
    bool changed = (prevMode != FE_TOWARDZERO) && (std::fesetround(FE_TOWARDZERO) == 0);
    ~VuRoundGuard() noexcept {
        if (changed && prevMode != -1) std::fesetround(prevMode);
    }
#endif
};

Flags subtract(float (&result)[4], const float (&left)[4], const float (&right)[4]) {
    VuRoundGuard roundGuard;
    Flags flags;
    for (unsigned lane = 0; lane < 3; ++lane) {
        const float l = operand(left[lane]);
        const float r = operand(right[lane]);
        const float raw = l - r;
        const uint32_t rawBits = std::bit_cast<uint32_t>(raw);
        const uint32_t rawMag = rawBits & 0x7FFFFFFFu;
        uint32_t current = 0u;
        if (rawMag >= 0x00800000u && rawMag < 0x7F7FFFFFu) {
            result[lane] = raw;
            current = (rawBits >> 30u) & 2u;
        } else {
            const long double exact = static_cast<long double>(l) - static_cast<long double>(r);
            const long double magnitude = std::fabs(exact);
            const uint32_t sign = std::signbit(exact) ? 0x80000000u : 0u;
            current = sign ? 2u : 0u;
            if (magnitude == 0.0L) {
                current |= 1u;
                result[lane] = std::bit_cast<float>(sign);
            } else if (magnitude < static_cast<long double>(std::numeric_limits<float>::min())) {
                current |= 5u;
                result[lane] = std::bit_cast<float>(sign);
            } else if (magnitude > static_cast<long double>(std::numeric_limits<float>::max())) {
                current |= 8u;
                result[lane] = std::bit_cast<float>(sign | 0x7F7FFFFFu);
            } else {
                result[lane] = raw;
            }
        }
        flags.current |= current;
        for (unsigned bit = 0; bit < 4; ++bit)
            if (current & (1u << bit)) flags.mac |= (8u >> lane) << (bit * 4u);
    }
    return flags;
}

template <unsigned comparison>
void compare(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
    const bool timed = g_cpuFineTiming.load(std::memory_order_relaxed);
    const bool statsEnabled = timed || g_gsFrontendTiming.load(std::memory_order_relaxed);
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint32_t a0 = GPR_U32(ctx, 4);
    const uint32_t a1 = GPR_U32(ctx, 5);
    const uint32_t a2 = GPR_U32(ctx, 6);
    const uint32_t a3 = (comparison < 2) ? GPR_U32(ctx, 7) : 0u;
    auto isFastRam128 = [](uint32_t addr) noexcept {
        return !PS2Runtime::isSpecialAddress(addr) && (addr & 0x1FFFFFFFu) <= (PS2_RAM_SIZE - 16u);
    };
    if (isFastRam128(a0) && isFastRam128(a1) && isFastRam128(a2) && (comparison == 2 || isFastRam128(a3))) {
        if constexpr (comparison < 2) {
            ctx->vu0_vf[10] = _mm_castsi128_ps(FAST_READ128(a0));
            ctx->vu0_vf[11] = _mm_castsi128_ps(FAST_READ128(a1));
            ctx->vu0_vf[1] = _mm_castsi128_ps(FAST_READ128(a2));
            ctx->vu0_vf[2] = _mm_castsi128_ps(FAST_READ128(a3));
        } else {
            ctx->vu0_vf[1] = _mm_castsi128_ps(FAST_READ128(a0));
            ctx->vu0_vf[10] = _mm_castsi128_ps(FAST_READ128(a1));
            ctx->vu0_vf[11] = _mm_castsi128_ps(FAST_READ128(a2));
        }
        repairVuBoundsFlags(*ctx, comparison);
        ctx->pc = GPR_U32(ctx, 31);
    } else {
        originals[comparison](rdram, ctx, runtime);
        repairVuBoundsFlags(*ctx, comparison);
    }
    if (statsEnabled) {
        static uint32_t s_vuBoundsBatch = 0u;
        if (timed) {
            g_dq8VuBoundsCalls.fetch_add(1u, std::memory_order_relaxed);
            g_dq8VuBoundsNanos.fetch_add(
                static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count()),
                std::memory_order_relaxed);
        } else if ((++s_vuBoundsBatch & 63u) == 0u) {
            g_dq8VuBoundsCalls.fetch_add(64u, std::memory_order_relaxed);
        }
    }
    static const bool trace = std::getenv("DQ8_TRACE_VU_BOUNDS") != nullptr;
    if (trace) {
        static uint64_t calls = 0, rejected = 0;
        ++calls;
        rejected += getRegU32(ctx, 2) == 0u;
        if (calls <= 8 || (calls & (calls - 1u)) == 0u)
            std::fprintf(stderr, "[vu-bounds %u] calls=%llu rejected=%llu ra=%08x\n", comparison,
                         static_cast<unsigned long long>(calls), static_cast<unsigned long long>(rejected),
                         getRegU32(ctx, 31));
    }
}
}

void repairVuBoundsFlags(R5900Context &ctx, unsigned comparison) {
    // These leaf comparisons read STATUS after five NOPs. Their generated SUBs
    // already update VF25 but omit MAC/STATUS, making the result always true.
    constexpr unsigned sources[3][4] = {{1, 10, 11, 2}, {10, 2, 1, 11}, {10, 1, 1, 11}};

    __m128 firstRes, secondRes;
    uint32_t firstCur = 0u, firstMac = 0u;
    uint32_t secondCur = 0u, secondMac = 0u;
    const bool ok1 = sseSubXyzFlags(ctx.vu0_vf[sources[comparison][0]], ctx.vu0_vf[sources[comparison][1]],
                                    firstRes, firstCur, firstMac);
    const bool ok2 = ok1 && sseSubXyzFlags(ctx.vu0_vf[sources[comparison][2]], ctx.vu0_vf[sources[comparison][3]],
                                           secondRes, secondCur, secondMac);
    if (ok2) {
        ctx.vu0_vf[25] = _mm_blend_ps(secondRes, ctx.vu0_vf[25], 0x8);
        ctx.vu0_mac_flags = secondMac;
        ctx.vu0_status = secondCur | ((firstCur | secondCur) << 6u);
        SET_GPR_U64(&ctx, 2, (ctx.vu0_status & 0x80u) == 0u ? 1u : 0u);
        return;
    }

    float vectors[4][4];
    for (unsigned i = 0; i < 4; ++i)
        _mm_storeu_ps(vectors[i], ctx.vu0_vf[sources[comparison][i]]);
    float result[4];
    _mm_storeu_ps(result, ctx.vu0_vf[25]);
    const auto first = subtract(result, vectors[0], vectors[1]);
    const auto second = subtract(result, vectors[2], vectors[3]);
    ctx.vu0_vf[25] = _mm_loadu_ps(result);
    ctx.vu0_mac_flags = second.mac;
    ctx.vu0_status = second.current | ((first.current | second.current) << 6u);
    SET_GPR_U64(&ctx, 2, (ctx.vu0_status & 0x80u) == 0u ? 1u : 0u);
}

bool installVuBoundsComparisons(PS2Runtime &runtime) {
    constexpr uint32_t addresses[] = {0x0013f660u, 0x0013f6b0u, 0x0013f700u};
    constexpr Function wrappers[] = {compare<0>, compare<1>, compare<2>};
    for (unsigned i = 0; i < 3; ++i) {
        originals[i] = runtime.lookupFunction(addresses[i]);
        if (!originals[i]) return false;
    }
    for (unsigned i = 0; i < 3; ++i)
        if (!runtime.replaceFunction(addresses[i], wrappers[i])) return false;
    return true;
}
}
