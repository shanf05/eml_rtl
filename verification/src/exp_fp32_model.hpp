// -----------------------------------------------------------------------------
// exp_fp32_model.hpp - bit-accurate model of the FP32 e^x datapath
//
// This model is the specification of the RTL: every truncation / rounding of
// the hardware is reproduced exactly, so RTL and model must match bit by bit
// (also the intermediate values in Trace, which map 1:1 to pipeline signals).
//
// Algorithm (table-based range reduction, cf. de Dinechin & Pasca, FPT 2010):
//   X  = x as signed fixed point (wix integer, wfx fraction bits)
//   k  = round(X / ln2)              (low-precision estimate, small multiplier)
//   R  = X - k*ln2                   (R in [-1/2, 1/2), wide ln2 constant)
//   R  = A + Z                       (A = a_bits MSBs, 0 <= Z < 2^-a_bits)
//   T  = e^A                         (ROM, 2^a_bits entries)
//   P  = Z + Z^2/2 + Z^3/6 ~ e^Z - 1 (1 small multiplier + tiny cube table)
//   E  = T + T*P = e^R               (one wide multiplier)
//   y  = round_rne(E * 2^k)          (normalize, subnormal shift, round)
// -----------------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace expfp32 {

constexpr uint32_t FP32_QNAN = 0x7FC00000u;   // canonical quiet NaN output
constexpr uint32_t FP32_PINF = 0x7F800000u;

struct Config {
    int  wix        = 7;    // integer bits of X: |x| >= 2^wix is decided as special case
    int  wfx        = 34;   // fraction bits of X
    int  k_xfrac    = 4;    // fraction bits of X used for the k estimate
    int  k_cfrac    = 12;   // fraction bits of the 1/ln2 constant for the k estimate
    int  wf_ln2     = 44;   // fraction bits of the ln2 constant in R = X - k*ln2
    int  wf_r       = 36;   // fraction bits of R (and Z, P)
    int  a_bits     = 9;    // e^A table address bits (512 x 36 = 1 BRAM18)
    int  wf_t       = 35;   // fraction bits of the e^A table entries
    int  zsq_bits   = 17;   // MSBs of Z used for Z^2
    int  zcube_bits = 6;    // MSBs of Z used as address of the Z^3/6 table
    int  t_mul_frac = 33;   // fraction bits of T entering the T*P multiplier
    int  p_mul_frac = 32;   // fraction bits of P entering the T*P multiplier
                            // (P must fit 24 bit unsigned: p_mul_frac <= 23 + a_bits)
    int  wf_e       = 35;   // fraction bits of E = e^R before final rounding
    bool subnormals = true; // false: flush subnormal results to +0 (FTZ)

    bool        set(const std::string& name, long value);  // false: unknown name
    std::string str() const;
    std::string validate() const;                          // empty: ok
};

// Intermediate values of one evaluation (fixed-point values as raw integers)
struct Trace {
    uint32_t x       = 0;
    bool     special = false;  // result decided by the special-case logic
    int64_t  X       = 0;      // wfx fraction bits
    int32_t  k       = 0;
    int64_t  R       = 0;      // wf_r fraction bits
    bool     r_ok    = true;   // R inside [-1/2, 1/2) (must hold for every input)
    uint32_t a_idx   = 0;      // table address (two's complement bits of A)
    uint64_t Z       = 0;      // wf_r fraction bits
    uint64_t T       = 0;      // wf_t fraction bits
    uint64_t P       = 0;      // wf_r fraction bits
    uint64_t E       = 0;      // wf_e fraction bits
    int32_t  be      = 0;      // biased exponent after normalization, before rounding
    uint32_t y       = 0;
};

class Model {
public:
    explicit Model(const Config& cfg = Config());

    uint32_t eval(uint32_t x, Trace* trace = nullptr) const;

    const Config&                cfg() const { return cfg_; }
    const std::vector<uint64_t>& exp_table() const { return t_tab_; }
    const std::vector<uint64_t>& cube_table() const { return c_tab_; }
    int64_t                      inv_ln2_const() const { return c_invln2_; }
    int64_t                      ln2_const() const { return c_ln2_; }

private:
    Config                cfg_;
    std::vector<uint64_t> t_tab_;   // e^A, index = A in two's complement
    std::vector<uint64_t> c_tab_;   // Z^3/6 at the midpoint of each Z segment
    int64_t               c_invln2_ = 0;
    int64_t               c_ln2_    = 0;
};

}  // namespace expfp32
