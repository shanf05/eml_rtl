// -----------------------------------------------------------------------------
// bkm_model.hpp - bit-accurate model of a COMPLEX EML cell built on BKM
//
// Second, independent implementation next to the FP32 table-based cell
// (exp_fp32 / ln_fp32 / fp32_sub / eml_node), which is not touched by it.
// Pure shift-add datapath in fixed point (BKM: Bajard, Kla, Muller 1994).
//
// Number format of every real and imaginary part: QI.F two's complement
// (I integer bits INCLUDING the sign, F fraction bits) plus a saturation flag:
//     flag = 0               finite value v / 2^F
//     flag = 1, v = max      +inf  (overflow, or ln of an infinite value)
//     flag = 1, v = min      -inf  (e.g. ln 0)
//     flag = 1, v = 0        NaN   (inf - inf, exp of an infinite imaginary part)
//
// exp(a + ib): k = round(a / ln2), q = round(b / (pi/2)) (pk-bit constants),
//              BKM E-mode on (a - k ln2) + i (b - q pi/2) with fe fraction bits and
//              ne stages, result rotated by i^q (swap / negate) and shifted by 2^k
// ln(c + id) : quadrant rotation by i^-q to |arg| <= pi/4, normalization by 2^e to
//              Re in [0.625, 1.25), BKM L-mode (fl fraction bits, nl stages) drives E -> 1,
//              ln w = L + (E - 1) (lfinal), result e ln2 + ln w + i q pi/2
//              (normalization Re w in [0.625, 1.25): with [0.75, 1.5) the E - 1 selection fails
//               near |w| = 1.5, arg = +-26.6 deg, where two stage-1 digits tie)
// eml(x, y)  : exp(x) - ln(y); fused = 1: subtraction at the internal width W, ONE rounding
//
// One BKM stage (both modes): E += (d * E) >> n, L -= ln(1 + d 2^-n),
// d = dr + i di, dr, di in {-1, 0, 1}. Digit selection: stages 1..greedy try all 9 digits
// and keep the smallest remainder (max norm); later stages round the remainder * 2^n.
// Rounding everywhere: round half up (floor(x + 1/2)).
// -----------------------------------------------------------------------------
#pragma once

#include <array>
#include <complex>
#include <cstdint>
#include <string>
#include <vector>

namespace bkm {

using i128 = __int128;
using cld  = std::complex<long double>;

struct Params {
    int I      = 16;   // I/O format: integer bits incl. sign
    int F      = 32;   //             fraction bits
    int fe     = 56;   // E-mode (exp) core fraction bits
    int ne     = 56;   // E-mode stages
    int fl     = 40;   // L-mode (ln) core fraction bits
    int nl     = 22;   // L-mode stages
    int greedy = 4;    // stages with exhaustive digit selection
    int pk     = 24;   // fraction bits of 1/ln2 and 2/pi in the k / q estimate
    int fused  = 1;    // eml: one rounding (1) or exp, ln and subtraction rounded separately (0)
    int lfinal = 1;    // ln: add E - 1 after the last stage
    int lsel   = 0;    // ln greedy metric: 0 = max(|Re|, |Im|) of U = E - 1 (hardware),
                       // 1 = exact ln E (model-only reference)

    bool        set(const std::string& key, long v);
    std::string check() const;   // empty if valid
    std::string str() const;
};

struct Fx {   // one real or imaginary part
    int64_t v    = 0;
    bool    flag = false;
};
struct Cfx {
    Fx re, im;
};

// digit-selection statistics: margin = max(|Re|, |Im|) of the remainder * 2^n before stage n
// (rounding stages need <= 1.5), resid = final remainder * 2^stages, bits = max |E| in bits
struct Stats {
    std::vector<long double> e_margin, l_margin;
    long double              e_resid = 0, l_resid = 0;
    int                      e_bits = 0, l_bits = 0;
    void                     merge(const Stats& o);
};

struct Ext {   // internal value at W fraction bits, or a special
    enum Kind : uint8_t { FIN, PINF, NINF, NAN_ };
    Kind kind = FIN;
    i128 v    = 0;
};
struct CExt {
    Ext re, im;
};

class Model {
public:
    explicit Model(const Params& p);
    const Params& params() const { return p_; }
    int           W() const { return W_; }
    int64_t       vmax() const { return vmax_; }
    int64_t       vmin() const { return vmin_; }

    Cfx exp(const Cfx& x, Stats* st = nullptr, std::vector<std::string>* tr = nullptr) const;
    Cfx ln(const Cfx& y, Stats* st = nullptr, std::vector<std::string>* tr = nullptr) const;
    Cfx eml(const Cfx& x, const Cfx& y, Stats* st = nullptr, std::vector<std::string>* tr = nullptr) const;

    Fx          from_ld(long double v) const;   // round half up, saturate with flag
    long double to_ld(const Fx& f) const;       // flags -> +-inf / NaN
    Cfx         from_cld(cld z) const { return {from_ld(z.real()), from_ld(z.imag())}; }
    cld         to_cld(const Cfx& z) const { return {to_ld(z.re), to_ld(z.im)}; }
    std::string str(const Fx& f) const;

    // convergence probes (no range reduction): final remainder * 2^stages
    long double probe_e(cld L) const;   // E-mode started with L
    long double probe_l(cld w) const;   // L-mode started with E = w

private:
    struct Table {   // c[n][d] = round(ln(1 + d 2^-n) * 2^f), d index = (dr+1)*3 + (di+1)
        int                                             f = 0;
        std::vector<std::array<std::array<i128, 2>, 9>> c;
    };
    Params  p_;
    int     W_;
    int64_t vmax_, vmin_;
    Table   te_, tl_;
    i128    invln2_, invpi2_;          // pk fraction bits
    i128    ln2_e_, pi2_e_, ln2_l_, pi2_l_;   // fe + G / fl + G fraction bits

    static Table make_table(int f, int n);
    CExt         exp_ext(const Cfx& x, Stats* st, std::vector<std::string>* tr) const;
    CExt         ln_ext(const Cfx& y, Stats* st, std::vector<std::string>* tr) const;
    void         e_core(i128& er, i128& ei, i128 lr, i128 li, Stats* st, std::vector<std::string>* tr) const;
    void         l_core(i128& er, i128& ei, i128& lr, i128& li, Stats* st, std::vector<std::string>* tr) const;
    Fx           to_fx(const Ext& e, int scale) const;
    Ext          from_fx(const Fx& f) const;   // at scale F
};

Ext sub(const Ext& a, const Ext& b);

// reference constants with 124 fraction bits (series in integer arithmetic), rounded to P bits
i128 const_ln2(int P);
i128 const_pi2(int P);

}  // namespace bkm
