#ifndef PS2_FLOAT_H
#define PS2_FLOAT_H

#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define PS2_FLOAT_INLINE static inline __attribute__((always_inline))
#define PS2_FLOAT_RARE __attribute__((noinline, cold, const))
#elif defined(_MSC_VER)
#define PS2_FLOAT_INLINE static __forceinline
#define PS2_FLOAT_RARE __declspec(noinline)
#else
#define PS2_FLOAT_INLINE static inline
#define PS2_FLOAT_RARE
#endif

// PS2 FPU / VU float semantics: there is no Inf or NaN. Results past the
// largest finite value clamp to +/-FLT_MAX, denormals flush to signed zero,
// x/0 yields +/-FLT_MAX (sign = sign(x) ^ sign(0)), and SQRT/RSQRT use |x|.
// Plain IEEE math lets a single Inf/NaN poison later results (e.g. camera
// matrices), so arithmetic results are normalized back into PS2 range.
static inline float Ps2FloatClamp(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = bits & 0x7F800000u;
    if (exponent == 0x7F800000u)
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    else if (exponent == 0u)
        bits &= 0x80000000u;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline float Ps2FloatSignedMax(uint32_t signBit)
{
    const uint32_t bits = (signBit & 0x80000000u) | 0x7F7FFFFFu;
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline uint32_t Ps2FloatSign(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits & 0x80000000u;
}

static inline __m128 Ps2VuClamp(__m128 value)
{
    const __m128i bits = _mm_castps_si128(value);
    const __m128i exponent = _mm_and_si128(bits, _mm_set1_epi32(0x7F800000));
    const __m128i isSpecial = _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0x7F800000));
    const __m128i isDenormal = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
    const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u)));
    const __m128i maxed = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
    __m128i out = _mm_or_si128(_mm_and_si128(isSpecial, maxed), _mm_andnot_si128(isSpecial, bits));
    out = _mm_or_si128(_mm_and_si128(isDenormal, sign), _mm_andnot_si128(isDenormal, out));
    return _mm_castsi128_ps(out);
}

// Guest code runs with the host's denormals off, which then does half of the
// above in hardware: denormal operands count as signed zeros (DAZ) and results
// become signed zeros (FTZ). For the thread that runs guest code.
struct Ps2FloatMode
{
    static constexpr unsigned int kDenormalsOff = 0x8040u; // MXCSR.FTZ | MXCSR.DAZ
    const unsigned int saved = _mm_getcsr();
    Ps2FloatMode() { _mm_setcsr(saved | kDenormalsOff); }
    ~Ps2FloatMode() { _mm_setcsr((_mm_getcsr() & ~kDenormalsOff) | (saved & kDenormalsOff)); }
    Ps2FloatMode(const Ps2FloatMode &) = delete;
    Ps2FloatMode &operator=(const Ps2FloatMode &) = delete;
};

// The other half is rare. An Inf or NaN operand (a big number to the PS2) makes
// the result of an add, a subtraction or a multiplication Inf or NaN, as an
// overflow does, so one look at the result tells whether the operands or the
// result need clamping: these redo the operation with all of it.
PS2_FLOAT_RARE inline float Ps2FloatAddClamped(float a, float b) noexcept { return Ps2FloatClamp(Ps2FloatClamp(a) + Ps2FloatClamp(b)); }
PS2_FLOAT_RARE inline float Ps2FloatSubClamped(float a, float b) noexcept { return Ps2FloatClamp(Ps2FloatClamp(a) - Ps2FloatClamp(b)); }
PS2_FLOAT_RARE inline float Ps2FloatMulClamped(float a, float b) noexcept { return Ps2FloatClamp(Ps2FloatClamp(a) * Ps2FloatClamp(b)); }
PS2_FLOAT_RARE inline float Ps2FloatDivClamped(float a, float b) noexcept
{
    a = Ps2FloatClamp(a);
    b = Ps2FloatClamp(b);
    if (b == 0.0f)
        return Ps2FloatSignedMax(Ps2FloatSign(a) ^ Ps2FloatSign(b));
    return Ps2FloatClamp(a / b);
}
PS2_FLOAT_RARE inline float Ps2FloatSqrtClamped(float a) noexcept { return sqrtf(fabsf(Ps2FloatClamp(a))); }
// R5900 RSQRT.S / VU RSQRT: fs / sqrt(|ft|).
PS2_FLOAT_RARE inline float Ps2FloatRsqrtClamped(float a, float b) noexcept
{
    a = Ps2FloatClamp(a);
    b = fabsf(Ps2FloatClamp(b));
    if (b == 0.0f)
        return Ps2FloatSignedMax(Ps2FloatSign(a));
    return Ps2FloatClamp(a / sqrtf(b));
}
PS2_FLOAT_RARE inline __m128 Ps2VuAddClamped(__m128 a, __m128 b) noexcept { return Ps2VuClamp(_mm_add_ps(Ps2VuClamp(a), Ps2VuClamp(b))); }
PS2_FLOAT_RARE inline __m128 Ps2VuSubClamped(__m128 a, __m128 b) noexcept { return Ps2VuClamp(_mm_sub_ps(Ps2VuClamp(a), Ps2VuClamp(b))); }
PS2_FLOAT_RARE inline __m128 Ps2VuMulClamped(__m128 a, __m128 b) noexcept { return Ps2VuClamp(_mm_mul_ps(Ps2VuClamp(a), Ps2VuClamp(b))); }

PS2_FLOAT_INLINE bool Ps2FloatIsFinite(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return (~bits & 0x7F800000u) != 0u;
}

PS2_FLOAT_INLINE float Ps2FloatAdd(float a, float b)
{
    const float result = a + b;
    if (Ps2FloatIsFinite(result)) [[likely]]
        return result;
    return Ps2FloatAddClamped(a, b);
}

PS2_FLOAT_INLINE float Ps2FloatSub(float a, float b)
{
    const float result = a - b;
    if (Ps2FloatIsFinite(result)) [[likely]]
        return result;
    return Ps2FloatSubClamped(a, b);
}

PS2_FLOAT_INLINE float Ps2FloatMul(float a, float b)
{
    const float result = a * b;
    if (Ps2FloatIsFinite(result)) [[likely]]
        return result;
    return Ps2FloatMulClamped(a, b);
}

// x / Inf is 0, so a divisor needs its own look.
PS2_FLOAT_INLINE float Ps2FloatDiv(float a, float b)
{
    const float result = a / b;
    if (Ps2FloatIsFinite(result) && Ps2FloatIsFinite(b)) [[likely]]
        return result;
    return Ps2FloatDivClamped(a, b);
}

PS2_FLOAT_INLINE float Ps2FloatSqrt(float a)
{
    const float result = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(fabsf(a))));
    if (Ps2FloatIsFinite(result)) [[likely]]
        return result;
    return Ps2FloatSqrtClamped(a);
}

PS2_FLOAT_INLINE float Ps2FloatRsqrt(float a, float b)
{
    const float result = a / _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(fabsf(b))));
    if (Ps2FloatIsFinite(result) && Ps2FloatIsFinite(b)) [[likely]]
        return result;
    return Ps2FloatRsqrtClamped(a, b);
}

PS2_FLOAT_INLINE bool Ps2VuIsFinite(__m128 value)
{
    const __m128i exponent = _mm_set1_epi32(0x7F800000);
    return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(value), exponent), exponent)) == 0;
}

PS2_FLOAT_INLINE __m128 Ps2VuAdd(__m128 a, __m128 b)
{
    const __m128 result = _mm_add_ps(a, b);
    if (Ps2VuIsFinite(result)) [[likely]]
        return result;
    return Ps2VuAddClamped(a, b);
}

PS2_FLOAT_INLINE __m128 Ps2VuSub(__m128 a, __m128 b)
{
    const __m128 result = _mm_sub_ps(a, b);
    if (Ps2VuIsFinite(result)) [[likely]]
        return result;
    return Ps2VuSubClamped(a, b);
}

PS2_FLOAT_INLINE __m128 Ps2VuMul(__m128 a, __m128 b)
{
    const __m128 result = _mm_mul_ps(a, b);
    if (Ps2VuIsFinite(result)) [[likely]]
        return result;
    return Ps2VuMulClamped(a, b);
}

#endif // PS2_FLOAT_H
