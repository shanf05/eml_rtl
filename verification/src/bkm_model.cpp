// -----------------------------------------------------------------------------
// bkm_model.cpp - bit-accurate model of the BKM complex EML cell (see bkm_model.hpp)
// -----------------------------------------------------------------------------
#include "bkm_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>

namespace bkm {
namespace {

using u128 = unsigned __int128;

constexpr int CB = 124;   // fraction bits of the reference constants
constexpr int G  = 24;    // guard bits of the k ln2 / q pi/2 products

i128 shl(i128 v, int s) { return v * (static_cast<i128>(1) << s); }   // 0 <= s <= 125
i128 sar(i128 v, int s) { return s >= 127 ? (v < 0 ? -1 : 0) : v >> s; }   // floor
i128 rnd(i128 v, int s) {   // round half up of v / 2^s (s may be negative: exact left shift)
    if (s <= 0) return shl(v, -s);
    if (s >= 126) return 0;
    return (v + (static_cast<i128>(1) << (s - 1))) >> s;
}
i128 iabs(i128 v) { return v < 0 ? -v : v; }
int  bitlen(i128 v) {
    u128 u = static_cast<u128>(iabs(v));
    int  n = 0;
    for (; u; u >>= 1) ++n;
    return n;
}
int clamp1(i128 v) { return v > 1 ? 1 : v < -1 ? -1 : static_cast<int>(v); }
// round(v * 2^(n - f)) for the digit selection
i128 sel_round(i128 v, int n, int f) { return rnd(v, f - n); }

long double ld(i128 v, int f) { return std::ldexp(static_cast<long double>(v), -f); }

i128 ln2_ref() {   // sum 2^-k / k
    static const i128 c = [] {
        u128 s = 0;
        for (int k = 1; k <= CB; ++k) s += ((static_cast<u128>(1) << CB) >> k) / static_cast<u128>(k);
        return static_cast<i128>(s);
    }();
    return c;
}
i128 atan_inv(unsigned m) {   // atan(1/m), Gregory series
    u128       p  = (static_cast<u128>(1) << CB) / m;
    const u128 m2 = static_cast<u128>(m) * m;
    i128       s  = 0;
    for (unsigned j = 0; p != 0; ++j, p /= m2) {
        const i128 t = static_cast<i128>(p / (2 * j + 1));
        s += (j & 1) ? -t : t;
    }
    return s;
}
i128 pi2_ref() {   // pi/2 = 8 atan(1/5) - 2 atan(1/239)  (Machin)
    static const i128 c = 8 * atan_inv(5) - 2 * atan_inv(239);
    return c;
}

constexpr int DIDX0 = 4;   // index of d = 0
inline int    didx(int dr, int di) { return (dr + 1) * 3 + (di + 1); }
inline int    d_re(int idx) { return idx / 3 - 1; }
inline int    d_im(int idx) { return idx % 3 - 1; }

// E <- E (1 + d 2^-n), truncating shift
inline void e_step(i128& er, i128& ei, int n, int dr, int di) {
    const i128 tr = dr * er - di * ei;
    const i128 ti = dr * ei + di * er;
    er += tr >> n;
    ei += ti >> n;
}

void note(std::vector<std::string>* tr, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void note(std::vector<std::string>* tr, const char* fmt, ...) {
    if (!tr) return;
    char    buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    tr->emplace_back(buf);
}

std::string digits_str(const std::vector<int>& d) {
    std::string s;
    for (int idx : d) {
        const int dr = d_re(idx), di = d_im(idx);
        s += dr < 0 ? '-' : dr > 0 ? '+' : '0';
        s += di < 0 ? '-' : di > 0 ? '+' : '0';
        s += ' ';
    }
    return s;
}

}  // namespace

i128 const_ln2(int P) { return rnd(ln2_ref(), CB - P); }
i128 const_pi2(int P) { return rnd(pi2_ref(), CB - P); }

// ---------------------------------------------------------------------------- Params
bool Params::set(const std::string& k, long v) {
    int* f = k == "I" ? &I : k == "F" ? &F : k == "fe" ? &fe : k == "ne" ? &ne : k == "fl" ? &fl
           : k == "nl" ? &nl : k == "greedy" ? &greedy : k == "pk" ? &pk : k == "fused" ? &fused
           : k == "lfinal" ? &lfinal : k == "lsel" ? &lsel : nullptr;
    if (!f) return false;
    *f = static_cast<int>(v);
    return true;
}

std::string Params::check() const {
    if (I < 2 || F < 1 || I + F > 62) return "need I >= 2, F >= 1, I + F <= 62";
    if (fe < F || fe > 60 || fl < F || fl > 60) return "need F <= fe, fl <= 60";
    if (ne < 1 || ne > 64 || nl < 1 || nl > 64) return "need 1 <= ne, nl <= 64";
    if (greedy < 0 || pk < 8 || pk > 40) return "need greedy >= 0, 8 <= pk <= 40";
    if (lsel < 0 || lsel > 1) return "need lsel in 0..1";
    return "";
}

std::string Params::str() const {
    char b[200];
    std::snprintf(b, sizeof b, "Q%d.%d, exp: fe=%d ne=%d, ln: fl=%d nl=%d lfinal=%d lsel=%d, greedy=%d, pk=%d, fused=%d",
                  I, F, fe, ne, fl, nl, lfinal, lsel, greedy, pk, fused);
    return b;
}

void Stats::merge(const Stats& o) {
    auto mx = [](std::vector<long double>& a, const std::vector<long double>& b) {
        if (a.size() < b.size()) a.resize(b.size(), 0);
        for (size_t i = 0; i < b.size(); ++i) a[i] = std::max(a[i], b[i]);
    };
    mx(e_margin, o.e_margin);
    mx(l_margin, o.l_margin);
    e_resid = std::max(e_resid, o.e_resid);
    l_resid = std::max(l_resid, o.l_resid);
    e_bits  = std::max(e_bits, o.e_bits);
    l_bits  = std::max(l_bits, o.l_bits);
}

// ---------------------------------------------------------------------------- Model
Model::Table Model::make_table(int f, int n) {
    Table t;
    t.f = f;
    t.c.resize(n + 1);
    for (int s = 1; s <= n; ++s) {
        const long double h = std::ldexp(1.0L, -s);
        for (int dr = -1; dr <= 1; ++dr)
            for (int di = -1; di <= 1; ++di) {
                const long double re = 0.5L * log1pl(2 * dr * h + (dr * dr + di * di) * h * h);   // ln|1 + d h|
                const long double im = atan2l(di * h, 1 + dr * h);                               // arg(1 + d h)
                t.c[s][didx(dr, di)] = {static_cast<i128>(llroundl(std::ldexp(re, f))),
                                        static_cast<i128>(llroundl(std::ldexp(im, f)))};
            }
    }
    return t;
}

Model::Model(const Params& p) : p_(p) {
    W_     = std::max(p.fe, p.fl);
    vmax_  = (static_cast<int64_t>(1) << (p.I - 1 + p.F)) - 1;
    vmin_  = -(static_cast<int64_t>(1) << (p.I - 1 + p.F));
    te_    = make_table(p.fe, p.ne);
    tl_    = make_table(p.fl, p.nl);
    invln2_ = static_cast<i128>(llroundl(std::ldexp(1.0L / logl(2.0L), p.pk)));
    invpi2_ = static_cast<i128>(llroundl(std::ldexp(2.0L / acosl(-1.0L), p.pk)));
    ln2_e_  = const_ln2(p.fe + G);
    pi2_e_  = const_pi2(p.fe + G);
    ln2_l_  = const_ln2(p.fl + G);
    pi2_l_  = const_pi2(p.fl + G);
}

// E-mode: E = (1, 0), L = (lr, li) -> E ~ exp(L)
void Model::e_core(i128& er, i128& ei, i128 lr, i128 li, Stats* st, std::vector<std::string>* tr) const {
    const int f = p_.fe, N = p_.ne;
    er = static_cast<i128>(1) << f;
    ei = 0;
    if (st && static_cast<int>(st->e_margin.size()) < N + 1) st->e_margin.resize(N + 1, 0);
    std::vector<int> dig;
    for (int n = 1; n <= N; ++n) {
        if (st) st->e_margin[n] = std::max(st->e_margin[n], ld(std::max(iabs(lr), iabs(li)), f - n));
        int d = DIDX0;
        if (n <= p_.greedy) {
            i128 best = -1;
            for (int j = 0; j < 9; ++j) {
                const int  idx = (j + DIDX0) % 9;   // d = 0 first, ties keep the first
                const i128 m   = std::max(iabs(lr - te_.c[n][idx][0]), iabs(li - te_.c[n][idx][1]));
                if (best < 0 || m < best) best = m, d = idx;
            }
        } else {
            d = didx(clamp1(sel_round(lr, n, f)), clamp1(sel_round(li, n, f)));
        }
        e_step(er, ei, n, d_re(d), d_im(d));
        lr -= te_.c[n][d][0];
        li -= te_.c[n][d][1];
        if (st) st->e_bits = std::max({st->e_bits, bitlen(er) - f, bitlen(ei) - f});
        if (tr) dig.push_back(d);
    }
    if (st) st->e_resid = std::max(st->e_resid, ld(std::max(iabs(lr), iabs(li)), f - N));
    note(tr, "  E-mode digits (re im): %s", digits_str(dig).c_str());
    note(tr, "  E-mode end: E = %.15Lf %+.15Lfi, remainder L = %.3Le %+.3Lei", ld(er, f), ld(ei, f), ld(lr, f),
         ld(li, f));
}

// L-mode: E = w, L = 0 -> E ~ 1, L ~ ln w - ln E
void Model::l_core(i128& er, i128& ei, i128& lr, i128& li, Stats* st, std::vector<std::string>* tr) const {
    const int  f = p_.fl, N = p_.nl;
    const i128 one = static_cast<i128>(1) << f;
    lr = li = 0;
    if (st && static_cast<int>(st->l_margin.size()) < N + 1) st->l_margin.resize(N + 1, 0);
    std::vector<int> dig;
    for (int n = 1; n <= N; ++n) {
        if (st) st->l_margin[n] = std::max(st->l_margin[n], ld(std::max(iabs(er - one), iabs(ei)), f - n));
        int d = DIDX0;
        if (n <= p_.greedy) {
            i128 best = -1;
            for (int j = 0; j < 9; ++j) {
                const int idx = (j + DIDX0) % 9;
                i128      cr = er, ci = ei;
                e_step(cr, ci, n, d_re(idx), d_im(idx));
                const i128 ur = cr - one, ui = ci;
                i128       m;
                if (p_.lsel == 0) {
                    m = std::max(iabs(ur), iabs(ui));
                } else {
                    const cld lz = std::log(cld(ld(cr, f), ld(ci, f)));
                    m = static_cast<i128>(std::ldexp(std::max(fabsl(lz.real()), fabsl(lz.imag())), f));
                }
                if (best < 0 || m < best) best = m, d = idx;
            }
        } else {
            d = didx(clamp1(sel_round(one - er, n, f)), clamp1(sel_round(-ei, n, f)));
        }
        e_step(er, ei, n, d_re(d), d_im(d));
        lr -= tl_.c[n][d][0];
        li -= tl_.c[n][d][1];
        if (st) st->l_bits = std::max({st->l_bits, bitlen(er) - f, bitlen(ei) - f});
        if (tr) dig.push_back(d);
    }
    if (st) st->l_resid = std::max(st->l_resid, ld(std::max(iabs(er - one), iabs(ei)), f - N));
    note(tr, "  L-mode digits (re im): %s", digits_str(dig).c_str());
    note(tr, "  L-mode end: E - 1 = %.3Le %+.3Lei, L = %.15Lf %+.15Lfi", ld(er - one, f), ld(ei, f), ld(lr, f),
         ld(li, f));
    if (p_.lfinal) {
        lr += er - one;
        li += ei;
    }
}

CExt Model::exp_ext(const Cfx& x, Stats* st, std::vector<std::string>* tr) const {
    const Ext a = from_fx(x.re), b = from_fx(x.im);
    const Ext nan{Ext::NAN_, 0};
    if (a.kind == Ext::NAN_ || b.kind != Ext::FIN) return {nan, nan};
    if (a.kind == Ext::NINF) return {Ext{}, Ext{}};   // exp(-inf + ib) = 0

    const int  F = p_.F, fe = p_.fe, pk = p_.pk;
    const i128 av = a.kind == Ext::PINF ? 0 : a.v;   // +inf: only the direction (cos b, sin b) is needed
    const i128 k  = (av * invln2_ + (static_cast<i128>(1) << (F + pk - 1))) >> (F + pk);
    const i128 q  = (b.v * invpi2_ + (static_cast<i128>(1) << (F + pk - 1))) >> (F + pk);
    const i128 r  = shl(av, fe - F) - rnd(k * ln2_e_, G);
    const i128 s  = shl(b.v, fe - F) - rnd(q * pi2_e_, G);
    note(tr, "  exp: k = %lld, q = %lld, r = %.15Lf, s = %.15Lf", static_cast<long long>(k),
         static_cast<long long>(q), ld(r, fe), ld(s, fe));

    i128 er, ei;
    e_core(er, ei, r, s, st, tr);
    i128 zr, zi;   // multiply by i^q
    switch (static_cast<int>(q & 3)) {
        case 0: zr = er, zi = ei; break;
        case 1: zr = -ei, zi = er; break;
        case 2: zr = -er, zi = -ei; break;
        default: zr = ei, zi = -er; break;
    }
    if (a.kind == Ext::PINF) {
        auto dir = [](i128 v) { return v > 0 ? Ext{Ext::PINF, 0} : v < 0 ? Ext{Ext::NINF, 0} : Ext{}; };
        return {dir(zr), dir(zi)};
    }
    const long long sh    = static_cast<long long>(k) + W_ - fe;
    auto            scale = [&](i128 v) -> Ext {
        if (v == 0) return {};
        if (sh >= 0) {
            if (bitlen(v) + sh > 120) return {v > 0 ? Ext::PINF : Ext::NINF, 0};
            return {Ext::FIN, shl(v, static_cast<int>(sh))};
        }
        return {Ext::FIN, sar(v, static_cast<int>(std::min(-sh, 127LL)))};
    };
    return {scale(zr), scale(zi)};
}

CExt Model::ln_ext(const Cfx& y, Stats* st, std::vector<std::string>* tr) const {
    const Ext c = from_fx(y.re), d = from_fx(y.im);
    const Ext nan{Ext::NAN_, 0};
    if (c.kind == Ext::NAN_ || d.kind == Ext::NAN_) return {nan, nan};
    const int W = W_;
    if (c.kind != Ext::FIN || d.kind != Ext::FIN) {   // |y| = inf: Re = +inf, Im = arg (C99 rules)
        // pi/2, pi, pi/4, 3pi/4 at W fraction bits (pi * 2^W = (pi/2) * 2^(W+1))
        const i128 pi2 = const_pi2(W), pi_w = const_pi2(W + 1), pi4 = const_pi2(W - 1);
        const i128 pi34 = rnd(3 * const_pi2(W + 1), 2);
        i128       arg = 0;
        const bool dneg = d.kind == Ext::NINF || (d.kind == Ext::FIN && d.v < 0);
        if (d.kind == Ext::FIN) arg = c.kind == Ext::PINF ? 0 : (dneg ? -pi_w : pi_w);
        else if (c.kind == Ext::FIN) arg = dneg ? -pi2 : pi2;
        else arg = c.kind == Ext::PINF ? (dneg ? -pi4 : pi4) : (dneg ? -pi34 : pi34);
        return {Ext{Ext::PINF, 0}, Ext{Ext::FIN, arg}};
    }
    if (c.v == 0 && d.v == 0) return {Ext{Ext::NINF, 0}, Ext{}};   // ln 0 = -inf + 0i

    // quadrant rotation: w' = y * i^-q with Re w' > 0, |Im w'| <= Re w'
    i128 wr, wi;
    int  q;
    if (iabs(c.v) >= iabs(d.v)) {
        if (c.v > 0) q = 0, wr = c.v, wi = d.v;
        else q = d.v >= 0 ? 2 : -2, wr = -c.v, wi = -d.v;
    } else if (d.v > 0) {
        q = 1, wr = d.v, wi = -c.v;
    } else {
        q = -1, wr = -d.v, wi = c.v;
    }
    // normalization: Re w = wr * 2^-e in [0.625, 1.25): leading one at bit p, halve if 1.01b or more
    const int  F = p_.F, fl = p_.fl;
    const int  p = bitlen(wr) - 1;
    const bool ge125 = p >= 2 && ((wr >> (p - 2)) & 3) != 0;
    const int  e = p - F + (ge125 ? 1 : 0);
    const int sw = fl - F - e;
    i128      er = sw >= 0 ? shl(wr, sw) : sar(wr, -sw);
    i128      ei = sw >= 0 ? shl(wi, sw) : sar(wi, -sw);
    note(tr, "  ln: q = %d, e = %d, w = %.15Lf %+.15Lfi", q, e, ld(er, fl), ld(ei, fl));

    i128 lr, li;
    l_core(er, ei, lr, li, st, tr);
    const i128 zr = rnd(e * ln2_l_, G) + lr;
    const i128 zi = rnd(q * pi2_l_, G) + li;
    return {Ext{Ext::FIN, shl(zr, W - fl)}, Ext{Ext::FIN, shl(zi, W - fl)}};
}

Ext sub(const Ext& a, const Ext& b) {
    if (a.kind == Ext::NAN_ || b.kind == Ext::NAN_) return {Ext::NAN_, 0};
    if (a.kind != Ext::FIN) return (b.kind == a.kind) ? Ext{Ext::NAN_, 0} : a;   // inf - inf (same sign) = NaN
    if (b.kind == Ext::PINF) return {Ext::NINF, 0};
    if (b.kind == Ext::NINF) return {Ext::PINF, 0};
    return {Ext::FIN, a.v - b.v};
}

Fx Model::to_fx(const Ext& e, int scale) const {
    switch (e.kind) {
        case Ext::NAN_: return {0, true};
        case Ext::PINF: return {vmax_, true};
        case Ext::NINF: return {vmin_, true};
        default: break;
    }
    const i128 r = rnd(e.v, scale - p_.F);
    if (r > vmax_) return {vmax_, true};
    if (r < vmin_) return {vmin_, true};
    return {static_cast<int64_t>(r), false};
}

Ext Model::from_fx(const Fx& f) const {
    if (!f.flag) return {Ext::FIN, f.v};
    if (f.v == 0) return {Ext::NAN_, 0};
    return {f.v > 0 ? Ext::PINF : Ext::NINF, 0};
}

Cfx Model::exp(const Cfx& x, Stats* st, std::vector<std::string>* tr) const {
    const CExt e = exp_ext(x, st, tr);
    return {to_fx(e.re, W_), to_fx(e.im, W_)};
}

Cfx Model::ln(const Cfx& y, Stats* st, std::vector<std::string>* tr) const {
    const CExt l = ln_ext(y, st, tr);
    return {to_fx(l.re, W_), to_fx(l.im, W_)};
}

Cfx Model::eml(const Cfx& x, const Cfx& y, Stats* st, std::vector<std::string>* tr) const {
    const CExt e = exp_ext(x, st, tr), l = ln_ext(y, st, tr);
    if (p_.fused) return {to_fx(sub(e.re, l.re), W_), to_fx(sub(e.im, l.im), W_)};
    // separate roundings: exp and ln rounded to QI.F, then a saturating subtraction
    const Fx er = to_fx(e.re, W_), ei = to_fx(e.im, W_), lr = to_fx(l.re, W_), li = to_fx(l.im, W_);
    return {to_fx(sub(from_fx(er), from_fx(lr)), p_.F), to_fx(sub(from_fx(ei), from_fx(li)), p_.F)};
}

Fx Model::from_ld(long double v) const {
    if (std::isnan(v)) return {0, true};
    const long double r = std::floor(std::ldexp(v, p_.F) + 0.5L);
    if (r > static_cast<long double>(vmax_)) return {vmax_, true};
    if (r < static_cast<long double>(vmin_)) return {vmin_, true};
    return {static_cast<int64_t>(r), false};
}

long double Model::to_ld(const Fx& f) const {
    if (f.flag) {
        if (f.v == 0) return NAN;
        return f.v > 0 ? INFINITY : -INFINITY;
    }
    return std::ldexp(static_cast<long double>(f.v), -p_.F);
}

long double Model::probe_e(cld L) const {
    Stats st;
    i128  er, ei;
    e_core(er, ei, static_cast<i128>(std::ldexp(L.real(), p_.fe)), static_cast<i128>(std::ldexp(L.imag(), p_.fe)), &st,
           nullptr);
    return st.e_resid;
}

long double Model::probe_l(cld w) const {
    Stats st;
    i128  er = static_cast<i128>(std::ldexp(w.real(), p_.fl)), ei = static_cast<i128>(std::ldexp(w.imag(), p_.fl));
    i128  lr, li;
    l_core(er, ei, lr, li, &st, nullptr);
    return st.l_resid;
}

std::string Model::str(const Fx& f) const {
    char b[64];
    if (f.flag) return f.v == 0 ? "NaN" : f.v > 0 ? "+inf" : "-inf";
    std::snprintf(b, sizeof b, "%.12Lf", to_ld(f));
    return b;
}

}  // namespace bkm
