// -----------------------------------------------------------------------------
// ln_fp32_model.hpp - bit-accurate model of the FP32 ln(y) datapath
//
// This model is the specification of the RTL (rtl/ln_fp32.vhd): every
// truncation / rounding of the hardware is reproduced exactly.
//
// Algorithm (multiplicative range reduction, cf. Detrey & de Dinechin 2007):
//   y   = 2^E * M,  M re-centered to [~0.71, ~1.42)       (only E = 0 gives |ln y| < 0.34)
//   i1  = round(M * 2^a1)          (centered bins: M close to 1 -> i1 = 2^a1)
//   A1  = 1/(i1 2^-a1), L1 = -ln(A1)   (ROM 1; A1 = 1, L1 = 0 exactly for the bin of 1)
//   Y1  = M * A1 = 1 + Z1          (exact, |Z1| < 2^-7)
//   i2  = round(Z1 * 2^b2)
//   A2  = 1 + d2 = 1/(1 + i2 2^-b2), L2 = -ln(A2)    (ROM 2; i2 = 0 -> d2 = 0, L2 = 0)
//   Z2  = Y1*A2 - 1 = Z1 + d2 + Z1*d2  (Z1 truncated in the product, |Z2| < 2^-14)
//   ln y = E*ln2 + L1 + L2 + Z2 - Z2^2/2      (wide fixed-point accumulator)
//   y'   = normalize (LZC) + round to nearest even
// For y close to 1, E = 0, L1 = L2 = d2 = 0 and Z2 = M - 1 exactly, so the small
// result keeps full relative precision in the wide accumulator.
// -----------------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lnfp32 {

constexpr uint32_t FP32_QNAN = 0x7FC00000u;
constexpr uint32_t FP32_PINF = 0x7F800000u;
constexpr uint32_t FP32_NINF = 0xFF800000u;

// Domain handling of y <= 0 (NaN inputs always give NaN)
enum Domain : int {
    DOMAIN_IEEE  = 0,   // y < 0 -> NaN, +-0 -> -inf
    DOMAIN_ABS   = 1,   // ln|y|, +-0 -> -inf
    DOMAIN_CLAMP = 2,   // y <= 0 (incl. -inf) is treated as the smallest subnormal 2^-149
};

struct Config {
    int a1       = 7;    // step 1: index = round(M * 2^a1)
    int w1       = 9;    // step 1: fraction bits of A1
    int b2       = 14;   // step 2: index = round(Z1 * 2^b2)
    int i2_bits  = 8;    // step 2: index width (two's complement)
    int w2       = 18;   // step 2: fraction bits of A2 (d2)
    int z1t_frac = 31;   // fraction bits of Z1 in the Z1*d2 product
    int wf_l1    = 54;   // fraction bits of the L1 table
    int wf_l2    = 54;   // fraction bits of the L2 table
    int wf_acc   = 54;   // fraction bits of the accumulator
    int zsq_frac = 31;   // fraction bits of Z2 in the Z2^2 product (18 bit signed: 1 DSP)
    int domain   = DOMAIN_IEEE;

    bool        set(const std::string& name, long value);   // false: unknown name
    std::string str() const;                                // without domain (not a table parameter)
    std::string validate() const;                           // empty: ok
};

struct Trace {
    uint32_t x       = 0;
    bool     special = false;
    uint32_t xs      = 0;       // input after domain substitution
    int32_t  E       = 0;       // exponent after re-centering
    bool     rc      = false;   // re-centered (M halved)
    uint32_t i1      = 0;
    uint64_t A1      = 0;       // w1 fraction bits
    int64_t  L1      = 0;       // wf_l1 fraction bits
    int64_t  Z1      = 0;       // 24 + w1 fraction bits
    int32_t  i2      = 0;
    int64_t  D2      = 0;       // w2 fraction bits
    int64_t  L2      = 0;       // wf_l2 fraction bits
    int64_t  Z2      = 0;       // 24 + w1 + w2 fraction bits
    int64_t  h2      = 0;       // Z2^2/2, wf_acc fraction bits
    int64_t  acc     = 0;       // wf_acc fraction bits
    int32_t  msb     = 0;       // position of the leading one of |acc|
    bool     ok      = true;    // all range assumptions of the RTL hold
    uint32_t y       = 0;
};

struct Rom1Entry { uint64_t a1; int64_t l1; };
struct Rom2Entry { int64_t d2; int64_t l2; };

class Model {
public:
    explicit Model(const Config& cfg = Config());

    uint32_t eval(uint32_t x, Trace* trace = nullptr) const;

    const Config&                  cfg() const { return cfg_; }
    const std::vector<Rom1Entry>&  rom1() const { return rom1_; }
    const std::vector<Rom2Entry>&  rom2() const { return rom2_; }
    int64_t                        ln2_const() const { return c_ln2_; }
    uint32_t                       thr() const { return thr_; }       // re-center if M24 >> (22-a1) >= thr
    uint32_t                       i1_lo() const { return i1_lo_; }
    uint32_t                       i1_hi() const { return i1_hi_; }
    int                            min_msb() const { return cfg_.wf_acc - 24; }   // RTL LZC range

    // substitution of the input according to the domain mode (ABS / CLAMP)
    static uint32_t substitute(uint32_t x, int domain);

private:
    Config                 cfg_;
    std::vector<Rom1Entry> rom1_;
    std::vector<Rom2Entry> rom2_;
    int64_t                c_ln2_ = 0;
    uint32_t               thr_   = 0;
    uint32_t               i1_lo_ = 0, i1_hi_ = 0;
};

}  // namespace lnfp32
