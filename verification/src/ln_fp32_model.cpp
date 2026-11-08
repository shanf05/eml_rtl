// -----------------------------------------------------------------------------
// ln_fp32_model.cpp - bit-accurate model of the FP32 ln(y) datapath
// -----------------------------------------------------------------------------
#include "ln_fp32_model.hpp"

#include <cmath>
#include <sstream>
#include <stdexcept>

namespace lnfp32 {

namespace {

using i128 = __int128;

struct Field {
    const char* name;
    int Config::*ptr;
};

constexpr Field kFields[] = {
    {"a1", &Config::a1},           {"w1", &Config::w1},         {"b2", &Config::b2},
    {"i2_bits", &Config::i2_bits}, {"w2", &Config::w2},         {"z1t_frac", &Config::z1t_frac},
    {"wf_l1", &Config::wf_l1},     {"wf_l2", &Config::wf_l2},   {"wf_acc", &Config::wf_acc},
    {"zsq_frac", &Config::zsq_frac},
};

// floor(v * 2^(to-from)) for signed v
inline int64_t rescale(i128 v, int from, int to) {
    return static_cast<int64_t>(to >= from ? (v << (to - from)) : (v >> (from - to)));
}

}  // namespace

// -----------------------------------------------------------------------------
// Config
// -----------------------------------------------------------------------------
bool Config::set(const std::string& name, long value) {
    if (name == "domain") {
        domain = static_cast<int>(value);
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
    std::string s = os.str();
    s.pop_back();
    return s;
}

std::string Config::validate() const {
    if (a1 < 4 || a1 > 10) return "a1 out of range [4, 10]";
    if (w1 < a1 || w1 > 16) return "w1 out of range [a1, 16]";
    if (b2 <= a1 || b2 > 24) return "b2 out of range (a1, 24]";
    if (i2_bits < 2 || i2_bits > 12) return "i2_bits out of range [2, 12]";
    if (w2 < b2 || w2 > 30) return "w2 out of range [b2, 30]";
    if (z1t_frac < 1 || z1t_frac > 24 + w1) return "z1t_frac out of range [1, 24 + w1]";
    if (wf_acc < 30 || wf_acc > 56) return "wf_acc out of range [30, 56]";
    if (wf_l1 < 1 || wf_l1 > wf_acc) return "wf_l1 out of range [1, wf_acc]";
    if (wf_l2 < 1 || wf_l2 > wf_acc) return "wf_l2 out of range [1, wf_acc]";
    if (zsq_frac < 1 || zsq_frac > 24 + w1 + w2 || 2 * zsq_frac + 1 < wf_acc)
        return "zsq_frac out of range";
    if (domain < 0 || domain > 2) return "domain must be 0 (IEEE), 1 (ABS) or 2 (CLAMP)";
    return {};
}

// -----------------------------------------------------------------------------
// Model: constants and tables
// -----------------------------------------------------------------------------
Model::Model(const Config& cfg) : cfg_(cfg) {
    const std::string err = cfg_.validate();
    if (!err.empty()) throw std::invalid_argument("invalid config: " + err);
    const Config& c = cfg_;

    c_ln2_ = llroundl(ldexpl(logl(2.0L), c.wf_acc));

    // re-centering threshold: M >= (T + 1/2) * 2^-a1, T = round(sqrt(2) * 2^a1 - 1/2)
    const long double T = floorl(sqrtl(2.0L) * ldexpl(1.0L, c.a1));
    thr_   = static_cast<uint32_t>(2 * T + 1);
    i1_hi_ = static_cast<uint32_t>(T);
    i1_lo_ = static_cast<uint32_t>(floorl((T + 0.5L) / 2.0L + 0.5L));

    // ROM 1: indexed by i1 (a1 + 1 bits), entries outside [i1_lo, i1_hi] unused
    rom1_.assign(static_cast<size_t>(1) << (c.a1 + 1), Rom1Entry{0, 0});
    for (uint32_t i = i1_lo_; i <= i1_hi_; ++i) {
        const uint64_t a1 = static_cast<uint64_t>(llroundl(ldexpl(1.0L, c.w1 + c.a1) / i));
        rom1_[i] = {a1, llroundl(ldexpl(-logl(ldexpl(a1, -c.w1)), c.wf_l1))};
    }

    // ROM 2: indexed by i2 (two's complement, i2_bits)
    const int n2 = 1 << c.i2_bits;
    rom2_.resize(n2);
    for (int j = 0; j < n2; ++j) {
        const int     i2 = j < n2 / 2 ? j : j - n2;
        const int64_t a2 = llroundl(ldexpl(1.0L, c.w2 + c.b2) / (ldexpl(1.0L, c.b2) + i2));
        rom2_[j] = {a2 - (static_cast<int64_t>(1) << c.w2), llroundl(ldexpl(-logl(ldexpl(a2, -c.w2)), c.wf_l2))};
    }
}

uint32_t Model::substitute(uint32_t x, int domain) {
    const bool nan = (x & 0x7F800000u) == 0x7F800000u && (x & 0x7FFFFFu);
    if (nan) return x;
    if (domain == DOMAIN_ABS) return x & 0x7FFFFFFFu;
    if (domain == DOMAIN_CLAMP && ((x >> 31) || x == 0)) return 0x00000001u;
    return x;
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

    // --- 0. domain substitution + special cases -------------------------------
    const uint32_t xs = substitute(x, c.domain);
    t.xs = xs;
    const bool     s  = xs >> 31;
    const int      e  = (xs >> 23) & 0xFF;
    const uint32_t m  = xs & 0x7FFFFF;

    if (e == 0xFF && m) return done(FP32_QNAN, true);                 // NaN
    if (e == 0 && m == 0) return done(FP32_NINF, true);               // +-0 -> -inf
    if (s) return done(FP32_QNAN, true);                              // y < 0 (IEEE)
    if (e == 0xFF) return done(FP32_PINF, true);                      // +inf

    // --- 1. normalize: y = M24 * 2^(E-23), M24 in [2^23, 2^24) ------------------
    uint32_t M24;
    int32_t  E;
    if (e) {
        M24 = m | 0x800000u;
        E   = e - 127;
    } else {
        const int sh = __builtin_clz(m) - 8;                          // leading zeros in 24 bits
        M24 = m << sh;
        E   = -126 - sh;
    }

    // --- 2. re-center: M >= thr -> M/2, E+1; Mr24 has 24 fraction bits -------------
    const bool     rc   = (M24 >> (22 - c.a1)) >= thr_;
    const uint64_t Mr24 = rc ? M24 : static_cast<uint64_t>(M24) << 1;
    E += rc;
    t.E  = E;
    t.rc = rc;

    // --- 3. step 1: i1 = round(Mr * 2^a1), Y1 = Mr * A1 = 1 + Z1 ----------------------
    const uint32_t i1 = static_cast<uint32_t>((Mr24 + (1u << (23 - c.a1))) >> (24 - c.a1));
    if (i1 < i1_lo_ || i1 > i1_hi_) t.ok = false;
    const Rom1Entry& r1 = rom1_[i1 & ((1u << (c.a1 + 1)) - 1)];
    const int        f1 = 24 + c.w1;
    const int64_t    Z1 = static_cast<int64_t>(Mr24 * r1.a1) - (static_cast<int64_t>(1) << f1);
    t.i1 = i1;
    t.A1 = r1.a1;
    t.L1 = r1.l1;
    t.Z1 = Z1;

    // --- 4. step 2: i2 = round(Z1 * 2^b2), Z2 = Z1 + d2 + trunc(Z1) * d2 ----------------
    const int64_t i2 = (Z1 + (static_cast<int64_t>(1) << (f1 - c.b2 - 1))) >> (f1 - c.b2);
    if (i2 < -(1 << (c.i2_bits - 1)) || i2 >= (1 << (c.i2_bits - 1))) t.ok = false;
    const Rom2Entry& r2  = rom2_[static_cast<uint32_t>(i2) & ((1u << c.i2_bits) - 1)];
    const int        f2  = f1 + c.w2;
    const int64_t    Z1t = Z1 >> (f1 - c.z1t_frac);
    const i128       Z2  = (static_cast<i128>(Z1) << c.w2) + (static_cast<i128>(r2.d2) << f1) +
                           ((static_cast<i128>(Z1t) * r2.d2) << (f1 - c.z1t_frac));
    t.i2 = static_cast<int32_t>(i2);
    t.D2 = r2.d2;
    t.L2 = r2.l2;
    t.Z2 = static_cast<int64_t>(Z2);

    // --- 5. ln(1 + Z2) = Z2 - Z2^2/2, accumulate ----------------------------------------
    const int64_t zq = static_cast<int64_t>(Z2 >> (f2 - c.zsq_frac));
    const int64_t h2 = static_cast<int64_t>((static_cast<i128>(zq) * zq) >> (2 * c.zsq_frac + 1 - c.wf_acc));
    t.h2 = h2;

    const int64_t acc = static_cast<int64_t>(E) * c_ln2_ + rescale(r1.l1, c.wf_l1, c.wf_acc) +
                        rescale(r2.l2, c.wf_l2, c.wf_acc) + rescale(Z2, f2, c.wf_acc) - h2;
    t.acc = acc;
    if (acc == 0) return done(0u, false);                             // y = 1

    // --- 6. normalize + round to nearest even -------------------------------------------
    const bool     neg = acc < 0;
    const uint64_t mag = neg ? static_cast<uint64_t>(-acc) : static_cast<uint64_t>(acc);
    const int      p   = 63 - __builtin_clzll(mag);
    t.msb = p;
    if (p < min_msb()) t.ok = false;

    uint64_t q;
    if (p > 23) {
        const int      sh   = p - 23;
        const uint64_t rem  = mag & ((static_cast<uint64_t>(1) << sh) - 1);
        const uint64_t half = static_cast<uint64_t>(1) << (sh - 1);
        q = mag >> sh;
        if (rem > half || (rem == half && (q & 1))) ++q;
    } else {
        q = mag << (23 - p);
    }
    const int32_t  be = p - c.wf_acc + 127;
    const uint32_t y  = (static_cast<uint32_t>(neg) << 31) +
                        static_cast<uint32_t>((static_cast<uint64_t>(be - 1) << 23) + q);
    return done(y, false);
}

}  // namespace lnfp32
