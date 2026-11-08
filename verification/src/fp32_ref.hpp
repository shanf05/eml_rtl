// -----------------------------------------------------------------------------
// fp32_ref.hpp - reference e^x and ulp error metrics
//
// Reference: x87 long double expl() (64-bit mantissa, error << 2^-60 rel.).
// Converting it to float gives the correctly rounded FP32 result except for
// inputs whose exact e^x lies within ~2^-62 of a rounding midpoint, which is
// irrelevant for the statistics gathered here.
// -----------------------------------------------------------------------------
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace expfp32 {

inline float    bits2f(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
inline uint32_t f2bits(float f)    { uint32_t u; std::memcpy(&u, &f, 4); return u; }
inline bool     is_nan(uint32_t u) { return (u & 0x7F800000u) == 0x7F800000u && (u & 0x7FFFFFu); }

inline long double ref_exp(uint32_t x) { return expl(static_cast<long double>(bits2f(x))); }

// Correctly rounded FP32 result (single rounding of the long double reference)
inline uint32_t ref_exp_rn(uint32_t x) { return f2bits(static_cast<float>(ref_exp(x))); }

// ulp of the FP32 format at magnitude v (> 0), saturating at the subnormal ulp
inline long double fp32_ulp(long double v) {
    int ex = 0;
    frexpl(v, &ex);                       // v = f * 2^ex, f in [0.5, 1)
    return ldexpl(1.0L, std::max(ex - 1, -126) - 23);
}

// |y - exact| in ulps of the exact value; overflow to inf is exact when the
// correctly rounded result is inf as well (caller handles that case).
inline long double ulp_error(uint32_t y, long double exact) {
    const float yf = bits2f(y);
    if (std::isinf(yf)) return INFINITY;
    if (exact == 0.0L) return yf == 0.0f ? 0.0L : INFINITY;
    return fabsl(static_cast<long double>(yf) - exact) / fp32_ulp(exact);
}

}  // namespace expfp32
