// -----------------------------------------------------------------------------
// fp32_binary_models.hpp - bit-accurate models of the binary blocks
//
//   sub : IEEE-754 binary32 subtraction a - b, round to nearest even, gradual
//         underflow. The host FPU (SSE, no FTZ/DAZ) is exact by definition, the
//         only deviation is the canonical NaN output 0x7FC00000 (no payloads),
//         matching rtl/fp32_sub.vhd.
//   eml : eml(x, y) = sub(exp(x), ln(y)) with the exp / ln models, i.e. exactly
//         what rtl/eml_node.vhd computes.
//
// Phase mode (rtl/eml_node.vhd, G_PHASE = true): every value carries a flag p,
// value = v + i*pi*p (p = 1 means imaginary part +-pi; the sign is irrelevant
// because exp(a +- i*pi) = -e^a). With real leaves this is EXACT complex EML
// semantics (principal branch) as long as no flagged value reaches an ln input:
//   exp side : exp(x + i*pi*xp)   = (-1)^xp * e^x
//   ln side  : ln(y)              = ln|y| + i*pi*[y < 0]           (yp = 0)
//              ln(y +- i*pi)      -> general complex: not representable -> NaN
//   result   : z = (-1)^xp e^x - ln|y|,  zp = [y < 0]
// -----------------------------------------------------------------------------
#pragma once

#include <cstdint>

#include "exp_fp32_model.hpp"
#include "fp32_ref.hpp"
#include "ln_fp32_model.hpp"

namespace fp32bin {

inline uint32_t sub(uint32_t a, uint32_t b) {
    volatile float fa = expfp32::bits2f(a);   // volatile: no constant folding / reassociation
    volatile float fb = expfp32::bits2f(b);
    const uint32_t y  = expfp32::f2bits(fa - fb);
    return expfp32::is_nan(y) ? expfp32::FP32_QNAN : y;
}

// strictly negative, not NaN (-0 has no phase: ln(-0) = -inf is taken as real)
inline bool is_negative(uint32_t v) { return (v >> 31) && (v & 0x7FFFFFFFu) && !expfp32::is_nan(v); }

struct PhaseVal {
    uint32_t v;
    bool     p;
};

class EmlModel {
public:
    EmlModel(const expfp32::Config& ce, const lnfp32::Config& cl) : exp_(ce), ln_(cl), ln_abs_(abs_cfg(cl)) {}

    uint32_t eval(uint32_t x, uint32_t y, uint32_t* ex = nullptr, uint32_t* ly = nullptr) const {
        const uint32_t e = exp_.eval(x);
        const uint32_t l = ln_.eval(y);
        if (ex) *ex = e;
        if (ly) *ly = l;
        return sub(e, l);
    }

    // phase mode (G_PHASE): ln always in ABS domain, flags as described above
    PhaseVal eval_phase(PhaseVal x, PhaseVal y) const {
        uint32_t e = exp_.eval(x.v);
        if (x.p) e ^= 0x80000000u;
        const uint32_t l = ln_abs_.eval(y.p ? expfp32::FP32_QNAN : y.v);
        return {sub(e, l), !y.p && is_negative(y.v)};
    }

    const expfp32::Model& exp_model() const { return exp_; }
    const lnfp32::Model&  ln_model() const { return ln_; }

private:
    static lnfp32::Config abs_cfg(lnfp32::Config c) {
        c.domain = lnfp32::DOMAIN_ABS;
        return c;
    }

    expfp32::Model exp_;
    lnfp32::Model  ln_;
    lnfp32::Model  ln_abs_;
};

}  // namespace fp32bin
