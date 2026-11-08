// -----------------------------------------------------------------------------
// fp32_binary_models.hpp - bit-accurate models of the binary blocks
//
//   sub : IEEE-754 binary32 subtraction a - b, round to nearest even, gradual
//         underflow. The host FPU (SSE, no FTZ/DAZ) is exact by definition, the
//         only deviation is the canonical NaN output 0x7FC00000 (no payloads),
//         matching rtl/fp32_sub.vhd.
//   eml : eml(x, y) = sub(exp(x), ln(y)) with the exp / ln models, i.e. exactly
//         what rtl/eml_node.vhd computes.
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

class EmlModel {
public:
    EmlModel(const expfp32::Config& ce, const lnfp32::Config& cl) : exp_(ce), ln_(cl) {}

    uint32_t eval(uint32_t x, uint32_t y, uint32_t* ex = nullptr, uint32_t* ly = nullptr) const {
        const uint32_t e = exp_.eval(x);
        const uint32_t l = ln_.eval(y);
        if (ex) *ex = e;
        if (ly) *ly = l;
        return sub(e, l);
    }

    const expfp32::Model& exp_model() const { return exp_; }
    const lnfp32::Model&  ln_model() const { return ln_; }

private:
    expfp32::Model exp_;
    lnfp32::Model  ln_;
};

}  // namespace fp32bin
