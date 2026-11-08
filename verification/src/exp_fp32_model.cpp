// -----------------------------------------------------------------------------
// exp_fp32_model.cpp - bit-accurate model of the FP32 e^x datapath
// -----------------------------------------------------------------------------
#include "exp_fp32_model.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace expfp32 {

namespace {

using u128 = unsigned __int128;
using i128 = __int128;

// Re-scale a non-negative fixed-point value from `from` to `to` fraction bits
// (truncation = floor, exactly like dropping LSBs in hardware).
inline u128 rescale(u128 v, int from, int to) {
    return to >= from ? (v << (to - from)) : (v >> (from - to));
}

struct Field {
    const char* name;
    int Config::*ptr;
};

constexpr Field kFields[] = {
    {"wix", &Config::wix},           {"wfx", &Config::wfx},
    {"k_xfrac", &Config::k_xfrac},   {"k_cfrac", &Config::k_cfrac},
    {"wf_ln2", &Config::wf_ln2},     {"wf_r", &Config::wf_r},
    {"a_bits", &Config::a_bits},     {"wf_t", &Config::wf_t},
    {"zsq_bits", &Config::zsq_bits}, {"zcube_bits", &Config::zcube_bits},
    {"t_mul_frac", &Config::t_mul_frac}, {"p_mul_frac", &Config::p_mul_frac},
    {"wf_e", &Config::wf_e},
};

}  // namespace

// -----------------------------------------------------------------------------
// Config
// -----------------------------------------------------------------------------
bool Config::set(const std::string& name, long value) {
    if (name == "subnormals") {
        subnormals = value != 0;
        return true;
    }
    for (const auto& f : kFields) {
        if (name == f.name) {
            this->*f.ptr = static_cast<int>(value);
            return true;
        }
    }
    return false;
}

std::string Config::str() const {
    std::ostringstream os;
    for (const auto& f : kFields) os << f.name << '=' << this->*f.ptr << ' ';
    os << "subnormals=" << subnormals;
    return os.str();
}

std::string Config::validate() const {
    const int wz = wf_r - a_bits;
    if (wix < 7 || wix > 8) return "wix must be 7 or 8 (|x| < 128 covers all finite results)";
    if (wfx < 24 || wfx > 50) return "wfx out of range [24, 50]";
    if (k_xfrac < 0 || k_xfrac > wfx) return "k_xfrac out of range [0, wfx]";
    if (k_cfrac < 1 || k_cfrac > 30) return "k_cfrac out of range [1, 30]";
    if (wf_ln2 < wfx || wf_ln2 > 60) return "wf_ln2 out of range [wfx, 60]";
    if (wf_r < 24 || wf_r > wf_ln2) return "wf_r out of range [24, wf_ln2]";
    if (a_bits < 4 || a_bits > 14 || a_bits >= wf_r) return "a_bits out of range [4, 14]";
    if (wf_t < 24 || wf_t > 60) return "wf_t out of range [24, 60]";
    if (zsq_bits < 1 || zsq_bits > wz) return "zsq_bits out of range [1, wf_r - a_bits]";
    if (zcube_bits < 0 || zcube_bits > wz || zcube_bits > 16) return "zcube_bits out of range [0, 16]";
    if (t_mul_frac < 1 || t_mul_frac > wf_t) return "t_mul_frac out of range [1, wf_t]";
    if (p_mul_frac < 1 || p_mul_frac > wf_r) return "p_mul_frac out of range [1, wf_r]";
    if (wf_e < 24 || wf_e > 60) return "wf_e out of range [24, 60]";
    return {};
}

// -----------------------------------------------------------------------------
// Model: constants and tables
// -----------------------------------------------------------------------------
Model::Model(const Config& cfg) : cfg_(cfg) {
    const std::string err = cfg_.validate();
    if (!err.empty()) throw std::invalid_argument("invalid config: " + err);

    const long double ln2 = logl(2.0L);
    c_invln2_ = llroundl(ldexpl(1.0L / ln2, cfg_.k_cfrac));
    c_ln2_    = llroundl(ldexpl(ln2, cfg_.wf_ln2));

    // e^A for A = i * 2^-a_bits, i in two's complement [-2^(a_bits-1), 2^(a_bits-1))
    const int n = 1 << cfg_.a_bits;
    t_tab_.resize(n);
    for (int i = 0; i < n; ++i) {
        const int a = i < n / 2 ? i : i - n;
        t_tab_[i] = static_cast<uint64_t>(llroundl(ldexpl(expl(ldexpl(a, -cfg_.a_bits)), cfg_.wf_t)));
    }

    // Z^3/6 evaluated at the midpoint of each segment of the top zcube_bits of Z
    const int nc = 1 << cfg_.zcube_bits;
    c_tab_.resize(nc);
    for (int j = 0; j < nc; ++j) {
        const long double zm = ldexpl(j + 0.5L, -(cfg_.a_bits + cfg_.zcube_bits));
        c_tab_[j] = cfg_.zcube_bits ? static_cast<uint64_t>(llroundl(ldexpl(zm * zm * zm / 6.0L, cfg_.wf_r))) : 0;
    }
}

// -----------------------------------------------------------------------------
// Model: datapath
// -----------------------------------------------------------------------------
uint32_t Model::eval(uint32_t x, Trace* trace) const {
    const Config& c = cfg_;
    Trace t;
    t.x = x;

    auto done = [&](uint32_t y, bool special) {
        t.y       = y;
        t.special = special;
        if (trace) *trace = t;
        return y;
    };

    // --- 0. unpack + special cases -----------------------------------------
    const bool     s = x >> 31;
    const int      e = (x >> 23) & 0xFF;
    const uint32_t m = x & 0x7FFFFF;

    if (e == 0xFF) return done(m ? FP32_QNAN : (s ? 0u : FP32_PINF), true);  // NaN, +-inf
    if (e >= 127 + c.wix) return done(s ? 0u : FP32_PINF, true);             // |x| >= 2^wix

    // --- 1. to fixed point: X = (-1)^s * M * 2^(e-150), wfx fraction bits ----
    //        magnitude is truncated (toward zero), then negated
    const uint64_t M   = e ? (m | 0x800000u) : m;
    const int      sh  = std::max(e, 1) - 150 + c.wfx;
    const uint64_t mag = sh >= 0 ? (M << sh) : (-sh >= 24 ? 0 : (M >> -sh));
    const int64_t  X   = s ? -static_cast<int64_t>(mag) : static_cast<int64_t>(mag);
    t.X = X;

    // --- 2. k = round(X / ln2) from the MSBs of X ---------------------------
    const int64_t Xh   = X >> (c.wfx - c.k_xfrac);  // floor (arithmetic shift)
    const int     ksh  = c.k_xfrac + c.k_cfrac;
    const i128    kp   = static_cast<i128>(Xh) * c_invln2_ + (static_cast<i128>(1) << (ksh - 1));
    const int32_t k    = static_cast<int32_t>(kp >> ksh);
    t.k = k;

    // --- 3. R = X - k*ln2, truncated to wf_r fraction bits -------------------
    const i128    Rf = (static_cast<i128>(X) << (c.wf_ln2 - c.wfx)) - static_cast<i128>(k) * c_ln2_;
    const int64_t R  = static_cast<int64_t>(Rf >> (c.wf_ln2 - c.wf_r));
    const int64_t rh = static_cast<int64_t>(1) << (c.wf_r - 1);
    t.R    = R;
    t.r_ok = R >= -rh && R < rh;

    // --- 4. R = A + Z, T = e^A ------------------------------------------------
    const int      wz    = c.wf_r - c.a_bits;
    const uint32_t a_idx = static_cast<uint32_t>(static_cast<uint64_t>(R >> wz) & ((1u << c.a_bits) - 1));
    const uint64_t Z     = static_cast<uint64_t>(R) & ((static_cast<uint64_t>(1) << wz) - 1);
    const uint64_t T     = t_tab_[a_idx];
    t.a_idx = a_idx;
    t.Z     = Z;
    t.T     = T;

    // --- 5. P = Z + Z^2/2 + Z^3/6 (wf_r fraction bits) --------------------------
    const uint64_t zs  = Z >> (wz - c.zsq_bits);                   // a_bits+zsq_bits frac bits
    const u128     sq  = static_cast<u128>(zs) * zs;               // 2*(a_bits+zsq_bits) frac bits
    const uint64_t h2  = static_cast<uint64_t>(rescale(sq, 2 * (c.a_bits + c.zsq_bits) + 1, c.wf_r));
    const uint64_t h3  = c.zcube_bits ? c_tab_[Z >> (wz - c.zcube_bits)] : 0;
    const uint64_t P   = Z + h2 + h3;
    t.P = P;

    // --- 6. E = T + T*P ------------------------------------------------------
    const uint64_t Tm = T >> (c.wf_t - c.t_mul_frac);
    const uint64_t Pm = P >> (c.wf_r - c.p_mul_frac);
    const u128     tp = static_cast<u128>(Tm) * Pm;
    const uint64_t E  = static_cast<uint64_t>(rescale(T, c.wf_t, c.wf_e) +
                                              rescale(tp, c.t_mul_frac + c.p_mul_frac, c.wf_e));
    t.E = E;

    // --- 7. normalize (E in [0.6, 1.65) -> at most 1 bit), exponent ------------
    const uint64_t one = static_cast<uint64_t>(1) << c.wf_e;
    uint64_t       N   = E;
    int32_t        be  = k + 127;
    if (E < one) {
        N <<= 1;
        be -= 1;
    }
    t.be = be;

    if (be >= 255) return done(FP32_PINF, false);   // overflow
    if (be < 1 && !c.subnormals) return done(0u, false);

    // --- 8. round to nearest even (incl. denormalizing shift) ---------------
    // q includes the hidden bit at position 23; packing (be-1)<<23 + q lets a
    // rounding carry ripple into the exponent (-> next binade or +inf).
    const int shr = (c.wf_e - 23) + (be < 1 ? 1 - be : 0);
    uint64_t  q   = 0;
    if (shr <= c.wf_e + 1) {
        const uint64_t rem  = N & ((static_cast<uint64_t>(1) << shr) - 1);
        const uint64_t half = static_cast<uint64_t>(1) << (shr - 1);
        q = N >> shr;
        if (rem > half || (rem == half && (q & 1))) ++q;
    }  // else: value < 2^-150 -> rounds to +0

    const uint32_t y = static_cast<uint32_t>((static_cast<uint64_t>(std::max(be, 1) - 1) << 23) + q);
    return done(y, false);
}

}  // namespace expfp32
