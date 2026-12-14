// -----------------------------------------------------------------------------
// bkm_cli.cpp - command line of the BKM complex EML cell model (bkm_model.hpp)
//
//   fp32_model bkm selftest                             [params]
//   fp32_model bkm exp <re> <im>                        [params]  (trace + reference)
//   fp32_model bkm ln  <re> <im>                        [params]
//   fp32_model bkm eml <x re> <x im> <y re> <y im>      [params]
//   fp32_model bkm accuracy [--func=exp|ln|eml|all] [--n=N] [--seed=S]   [params]
//   fp32_model bkm sweep --param=P --from=A --to=B [--step=S] [--func=..] [--n=N]
//                        (sweeping fe also sets ne = fe, sweeping fl also sets nl = fl/2 + 2)
//   fp32_model bkm tree <file|expr> [--xs=lo:hi:step] [--y=v | --ys=lo:hi:step] [--verbose]
//
// params: --I --F --fe --ne --fl --nl --greedy --pk --fused --lfinal (see bkm_model.hpp)
// Reference: std::complex<long double> exp / log (principal branch) of the exact fixed-point
// inputs. Errors are absolute, in LSB = 2^-F, per real / imaginary part.
// -----------------------------------------------------------------------------
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "bkm_model.hpp"
#include "eml_tree.hpp"

namespace {

using Opts = std::map<std::string, std::string>;
using bkm::cld;
using bkm::Cfx;
using bkm::Fx;
using bkm::Model;
using bkm::Params;

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "ERROR: %s\n", msg.c_str());
    std::exit(2);
}

Params params_from(const Opts& opt, const std::vector<std::string>& skip) {
    Params p;
    for (const auto& [k, v] : opt) {
        bool s = false;
        for (const auto& x : skip) s |= (k == x);
        if (s) continue;
        if (!p.set(k, std::strtol(v.c_str(), nullptr, 0))) die("unknown option --" + k);
    }
    // stage counts follow the widths unless given explicitly
    if (opt.count("fe") && !opt.count("ne")) p.ne = p.fe;
    if (opt.count("fl") && !opt.count("nl")) p.nl = p.fl / 2 + 2;
    const std::string e = p.check();
    if (!e.empty()) die(e);
    return p;
}

// ---------------------------------------------------------------------------- accuracy bookkeeping
struct Acc {
    uint64_t    n = 0, cr = 0, faithful = 0, sat_ok = 0, sat_miss = 0, false_sat = 0;
    long double max_err = 0, sum_err = 0;
    cld         worst_in{0, 0}, worst_in2{0, 0};
    void        merge(const Acc& o) {
        n += o.n, cr += o.cr, faithful += o.faithful, sat_ok += o.sat_ok, sat_miss += o.sat_miss;
        false_sat += o.false_sat, sum_err += o.sum_err;
        if (o.max_err > max_err) max_err = o.max_err, worst_in = o.worst_in, worst_in2 = o.worst_in2;
    }
};

// one part: model m vs reference r
void check(const Model& M, const Fx& m, long double r, Acc& a, cld in, cld in2 = {0, 0}) {
    const int         F  = M.params().F;
    const long double rs = std::ldexp(r, F);
    const long double rr = std::floor(rs + 0.5L);
    ++a.n;
    if (std::isnan(r)) {   // not expected for finite inputs
        if (m.flag && m.v == 0) ++a.sat_ok;
        else ++a.sat_miss;
        return;
    }
    if (!std::isfinite(r) || rr > M.vmax() || rr < M.vmin()) {
        const bool pos = r > 0;
        if (m.flag && m.v == (pos ? M.vmax() : M.vmin())) ++a.sat_ok;
        else ++a.sat_miss;
        return;
    }
    if (m.flag) {
        ++a.false_sat;
        return;
    }
    const long double err = std::fabs(static_cast<long double>(m.v) - rs);
    a.sum_err += err;
    if (static_cast<long double>(m.v) == rr) ++a.cr;
    if (err < 1.0L) ++a.faithful;
    if (err > a.max_err) a.max_err = err, a.worst_in = in, a.worst_in2 = in2;
}

void print_acc(const char* name, const Acc& a) {
    const uint64_t fin = a.n - a.sat_ok - a.sat_miss;
    std::printf("  %-14s n=%-8llu max %8.4Lf LSB  mean %7.4Lf  correctly rounded %8.4f %%  faithful %8.4f %%",
                name, static_cast<unsigned long long>(a.n), a.max_err, fin ? a.sum_err / fin : 0.0L,
                fin ? 100.0 * a.cr / fin : 0.0, fin ? 100.0 * a.faithful / fin : 0.0);
    std::printf("  sat ok %llu miss %llu false %llu\n", static_cast<unsigned long long>(a.sat_ok),
                static_cast<unsigned long long>(a.sat_miss), static_cast<unsigned long long>(a.false_sat));
    if (a.max_err > 1.0L)
        std::printf("  %-14s worst input (%.12Lg %+.12Lgi) (%.12Lg %+.12Lgi)\n", "", a.worst_in.real(),
                    a.worst_in.imag(), a.worst_in2.real(), a.worst_in2.imag());
}

// ---------------------------------------------------------------------------- input generators
struct Gen {
    std::mt19937_64 g;
    explicit Gen(uint64_t seed) : g(seed) {}
    long double u(long double lo, long double hi) {
        return lo + (hi - lo) * std::uniform_real_distribution<long double>(0, 1)(g);
    }
    cld exp_in() {   // a: underflow .. overflow region, b: small / medium / up to the full range
        const long double a = u(-26, 12), c = u(0, 1);
        const long double b = c < 0.15 ? 0 : c < 0.6 ? u(-4, 4) : c < 0.85 ? u(-100, 100) : u(-32767, 32767);
        return {a, b};
    }
    cld ln_in() {   // positive / negative reals, near 1, general (magnitude 2^-30 .. 2^14.9)
        const long double c = u(0, 1), ph = u(-M_PI, M_PI);
        const long double mag = std::exp2(u(-30, 14.9));
        if (c < 0.1) return {mag, 0};
        if (c < 0.2) return {-mag, 0};
        if (c < 0.35) return cld(1, 0) + std::polar(std::exp2(u(-30, -1)), ph);
        return std::polar(mag, ph);
    }
};

struct Result {
    Acc        re, im;
    Acc        exp_b[3];   // exp parts by |ref|: < 1, < 2^8, >= 2^8
    bkm::Stats st;
};

Result run_acc(const Model& M, const std::string& func, uint64_t n, uint64_t seed) {
    Gen    gen(seed);
    Result R;
    for (uint64_t i = 0; i < n; ++i) {
        if (func == "exp") {
            const Cfx x  = M.from_cld(gen.exp_in());
            const cld xv = M.to_cld(x), r = std::exp(xv);
            const Cfx z  = M.exp(x, &R.st);
            check(M, z.re, r.real(), R.re, xv);
            check(M, z.im, r.imag(), R.im, xv);
            for (int part = 0; part < 2; ++part) {
                const long double rv = part ? r.imag() : r.real();
                const long double av = std::fabs(rv);
                check(M, part ? z.im : z.re, rv, R.exp_b[av < 1 ? 0 : av < 256 ? 1 : 2], xv);
            }
        } else if (func == "ln") {
            const Cfx y  = M.from_cld(gen.ln_in());
            const cld yv = M.to_cld(y), r = std::log(yv);
            if (yv == cld(0, 0)) continue;
            const Cfx z = M.ln(y, &R.st);
            check(M, z.re, r.real(), R.re, yv);
            check(M, z.im, r.imag(), R.im, yv);
        } else {
            const Cfx x = M.from_cld(gen.exp_in()), y = M.from_cld(gen.ln_in());
            const cld xv = M.to_cld(x), yv = M.to_cld(y);
            if (yv == cld(0, 0)) continue;
            const cld r = std::exp(xv) - std::log(yv);
            const Cfx z = M.eml(x, y, &R.st);
            check(M, z.re, r.real(), R.re, xv, yv);
            check(M, z.im, r.imag(), R.im, xv, yv);
        }
    }
    return R;
}

void print_stats(const bkm::Stats& st) {
    auto row = [](const char* name, const std::vector<long double>& m) {
        if (m.size() < 2) return;
        long double worst = 0;
        int         wn    = 0;
        std::printf("  %s margin per stage (max |rem| * 2^n, rounding stages need <= 1.5):\n   ", name);
        for (size_t n = 1; n < m.size(); ++n) {
            std::printf(" %5.2Lf", m[n]);
            if (n % 16 == 0 && n + 1 < m.size()) std::printf("\n   ");
            if (m[n] > worst) worst = m[n], wn = static_cast<int>(n);
        }
        std::printf("\n    worst %.3Lf at stage %d\n", worst, wn);
    };
    row("E-mode", st.e_margin);
    row("L-mode", st.l_margin);
    std::printf("  final remainder * 2^stages: E-mode %.3Lf, L-mode %.3Lf;  max |E| integer bits: E %d, L %d\n",
                st.e_resid, st.l_resid, st.e_bits, st.l_bits);
}

// ---------------------------------------------------------------------------- single evaluations
long double num(const std::string& s) {
    if (s == "pi") return acosl(-1.0L);
    if (s == "-pi") return -acosl(-1.0L);
    char*             end;
    const long double v = std::strtold(s.c_str(), &end);
    if (*end) die("bad number " + s);
    return v;
}

void show(const Model& M, const char* what, const Cfx& z, cld ref) {
    const int F = M.params().F;
    std::printf("  %-6s model     %s %s%si\n", what, M.str(z.re).c_str(), z.im.flag ? "" : (z.im.v >= 0 ? "+" : ""),
                M.str(z.im).c_str());
    std::printf("  %-6s reference %.12Lf %+.12Lfi\n", what, ref.real(), ref.imag());
    auto e = [&](const Fx& m, long double r) {
        return m.flag || !std::isfinite(r) ? NAN : std::fabs(std::ldexp(r, F) - static_cast<long double>(m.v));
    };
    std::printf("  %-6s error     %.4Lf LSB (re)  %.4Lf LSB (im)\n", what, e(z.re, ref.real()), e(z.im, ref.imag()));
}

int cmd_eval(const std::string& f, const std::vector<std::string>& pos, const Model& M) {
    std::vector<std::string> tr;
    if (f == "exp" || f == "ln") {
        if (pos.size() != 3) die("usage: fp32_model bkm " + f + " <re> <im>");
        const Cfx x  = M.from_cld({num(pos[1]), num(pos[2])});
        const cld xv = M.to_cld(x);
        const Cfx z  = f == "exp" ? M.exp(x, nullptr, &tr) : M.ln(x, nullptr, &tr);
        std::printf("%s(%.12Lf %+.12Lfi)   [%s]\n", f.c_str(), xv.real(), xv.imag(), M.params().str().c_str());
        for (const auto& l : tr) std::printf("%s\n", l.c_str());
        show(M, f.c_str(), z, f == "exp" ? std::exp(xv) : std::log(xv));
        return 0;
    }
    if (pos.size() != 5) die("usage: fp32_model bkm eml <x re> <x im> <y re> <y im>");
    const Cfx x  = M.from_cld({num(pos[1]), num(pos[2])}), y = M.from_cld({num(pos[3]), num(pos[4])});
    const cld xv = M.to_cld(x), yv = M.to_cld(y);
    const Cfx z  = M.eml(x, y, nullptr, &tr);
    std::printf("eml(%.12Lf %+.12Lfi, %.12Lf %+.12Lfi)   [%s]\n", xv.real(), xv.imag(), yv.real(), yv.imag(),
                M.params().str().c_str());
    for (const auto& l : tr) std::printf("%s\n", l.c_str());
    show(M, "eml", z, std::exp(xv) - std::log(yv));
    return 0;
}

// ---------------------------------------------------------------------------- selftest
int cmd_selftest(const Model& M) {
    int  fails = 0;
    auto ok    = [&](bool c, const std::string& what) {
        std::printf("  %s  %s\n", c ? "ok  " : "FAIL", what.c_str());
        fails += !c;
    };
    // constants vs long double (64-bit mantissa)
    const long double l2 = std::ldexp(static_cast<long double>(bkm::const_ln2(63)), -63);
    const long double p2 = std::ldexp(static_cast<long double>(bkm::const_pi2(62)), -62);
    ok(fabsl(l2 - logl(2.0L)) < 2e-19L, "ln2 constant (series) matches long double");
    ok(fabsl(p2 - acosl(-1.0L) / 2) < 4e-19L, "pi/2 constant (Machin) matches long double");

    auto close = [&](const Cfx& z, cld r, long double tol_lsb) {
        auto e = [&](const Fx& m, long double rv) {
            return !m.flag && std::fabs(std::ldexp(rv, M.params().F) - static_cast<long double>(m.v)) <= tol_lsb;
        };
        return e(z.re, r.real()) && e(z.im, r.imag());
    };
    const Cfx one = M.from_cld({1, 0}), zero = M.from_cld({0, 0});
    ok(M.exp(zero).re.v == (int64_t{1} << M.params().F) && M.exp(zero).im.v == 0, "exp(0) = 1 exactly");
    ok(M.ln(one).re.v == 0 && M.ln(one).im.v == 0, "ln(1) = 0 exactly");
    ok(close(M.exp(one), {expl(1.0L), 0}, 0.5L), "exp(1) = e (<= 0.5 LSB)");
    ok(close(M.eml(one, one), {expl(1.0L), 0}, 0.5L), "eml(1, 1) = e");
    ok(close(M.ln(M.from_cld({-1, 0})), {0, acosl(-1.0L)}, 0.5L), "ln(-1) = i pi (principal branch)");
    ok(close(M.ln(M.from_cld({0, 1})), {0, acosl(-1.0L) / 2}, 0.5L), "ln(i) = i pi/2");
    const Cfx l0 = M.ln(zero);
    ok(l0.re.flag && l0.re.v == M.vmin() && !l0.im.flag && l0.im.v == 0, "ln(0) = -inf (flag) + 0i");
    const Cfx en = M.exp(Cfx{Fx{M.vmin(), true}, Fx{}});
    ok(!en.re.flag && en.re.v == 0 && en.im.v == 0, "exp(-inf) = 0");
    const Cfx big = M.exp(M.from_cld({12, 0}));
    ok(big.re.flag && big.re.v == M.vmax() && big.im.v == 0 && !big.im.flag, "exp(12) = +inf (flag), Im 0");
    const Cfx ninf = M.eml(Cfx{Fx{M.vmax(), true}, Fx{}}, M.from_cld({1, 0}));
    ok(ninf.re.flag && ninf.re.v == M.vmax(), "eml(+inf, 1) = +inf");
    const Cfx inan = M.eml(M.from_cld({12, 0}), zero);   // +inf - (-inf) = +inf
    ok(inan.re.flag && inan.re.v == M.vmax(), "eml(12, 0) = +inf - (-inf) = +inf");

    // real inputs stay real: Im exactly 0
    bool real_ok = true;
    for (long double v : {-20.0L, -3.5L, -0.1L, 0.0L, 0.3L, 2.0L, 7.0L}) real_ok &= M.exp(M.from_cld({v, 0})).im.v == 0;
    for (long double v : {1e-6L, 0.25L, 1.0L, 3.0L, 3e4L}) real_ok &= M.ln(M.from_cld({v, 0})).im.v == 0;
    ok(real_ok, "exp(real), ln(positive real): Im exactly 0");

    // x - y tree: EML[EML[1,EML[EML[1,x],1]],EML[y,1]]
    bool sub_ok = true;
    for (auto [xv, yv] : {std::pair{3.0L, 1.0L}, {0.75L, 0.25L}, {1.5L, 4.0L}, {-2.0L, 0.5L}}) {
        const Cfx x = M.from_cld({xv, 0}), y = M.from_cld({yv, 0});
        const Cfx t = M.eml(one, M.eml(M.eml(one, x), one));   // ln x (complex for x < 0)
        const Cfx z = M.eml(t, M.eml(y, one));
        sub_ok &= close(z, {xv - yv, 0}, 4.0L);
    }
    ok(sub_ok, "x - y tree (5 nodes) within 4 LSB, also for x < 0");

    const Result r = run_acc(M, "eml", 20000, 7);
    ok(r.re.max_err <= 1.0L && r.im.max_err <= 1.0L && r.re.sat_miss + r.im.sat_miss == 0 &&
           r.re.false_sat + r.im.false_sat == 0,
       "20000 random eml: <= 1 LSB, saturation consistent");
    std::printf("%s (%d failures)\n", fails ? "SELFTEST FAILED" : "SELFTEST PASSED", fails);
    return fails ? 1 : 0;
}

// ---------------------------------------------------------------------------- accuracy / sweep
void report(const Model& M, const std::string& f, const Result& R) {
    std::printf("%s:\n", f.c_str());
    print_acc("re", R.re);
    print_acc("im", R.im);
    if (f == "exp") {
        print_acc("|z| < 1", R.exp_b[0]);
        print_acc("|z| < 2^8", R.exp_b[1]);
        print_acc("|z| >= 2^8", R.exp_b[2]);
    }
    (void)M;
}

int cmd_accuracy(const Model& M, const Opts& opt) {
    const std::string func = opt.count("func") ? opt.at("func") : "all";
    const uint64_t    n    = std::strtoull(opt.count("n") ? opt.at("n").c_str() : "200000", nullptr, 0);
    const uint64_t    seed = std::strtoull(opt.count("seed") ? opt.at("seed").c_str() : "1", nullptr, 0);
    std::printf("BKM accuracy [%s], %llu samples per function, seed %llu\n", M.params().str().c_str(),
                static_cast<unsigned long long>(n), static_cast<unsigned long long>(seed));
    bkm::Stats st;
    for (const char* f : {"exp", "ln", "eml"}) {
        if (func != "all" && func != f) continue;
        const Result R = run_acc(M, f, n, seed);
        report(M, f, R);
        st.merge(R.st);
    }
    print_stats(st);
    return 0;
}

int cmd_sweep(const Opts& opt) {
    const std::string param = opt.count("param") ? opt.at("param") : "";
    if (param.empty() || !opt.count("from") || !opt.count("to")) die("usage: bkm sweep --param=P --from=A --to=B");
    const long        from = std::strtol(opt.at("from").c_str(), nullptr, 0), to = std::strtol(opt.at("to").c_str(), nullptr, 0);
    const long        step = opt.count("step") ? std::strtol(opt.at("step").c_str(), nullptr, 0) : 1;
    const std::string func = opt.count("func") ? opt.at("func") : (param == "fl" || param == "nl" ? "ln" : "exp");
    const uint64_t    n    = std::strtoull(opt.count("n") ? opt.at("n").c_str() : "100000", nullptr, 0);
    Opts              base = opt;
    for (const char* k : {"param", "from", "to", "step", "func", "n", "seed"}) base.erase(k);
    std::printf("sweep %s = %ld .. %ld (%s, %llu samples)\n", param.c_str(), from, to, func.c_str(),
                static_cast<unsigned long long>(n));
    std::printf("  %-6s %-32s %10s %10s %9s %9s %8s %8s\n", param.c_str(), "params", "max re", "max im", "CR %",
                "faithf %", "sat err", "margin");
    for (long v = from; v <= to; v += step) {
        Opts o   = base;
        o[param] = std::to_string(v);
        const Params p = params_from(o, {});
        const Model  M(p);
        const Result R = run_acc(M, func, n, 1);
        long double  worst = 0;
        for (const auto* m : {&R.st.e_margin, &R.st.l_margin})
            for (size_t i = static_cast<size_t>(p.greedy) + 1; i < m->size(); ++i) worst = std::max(worst, (*m)[i]);
        const uint64_t fin = R.re.n - R.re.sat_ok - R.re.sat_miss + R.im.n - R.im.sat_ok - R.im.sat_miss;
        char           desc[64];
        std::snprintf(desc, sizeof desc, "fe=%d ne=%d fl=%d nl=%d g=%d", p.fe, p.ne, p.fl, p.nl, p.greedy);
        std::printf("  %-6ld %-32s %10.4Lf %10.4Lf %9.4f %9.4f %8llu %8.3Lf\n", v, desc, R.re.max_err, R.im.max_err,
                    fin ? 100.0 * (R.re.cr + R.im.cr) / fin : 0.0, fin ? 100.0 * (R.re.faithful + R.im.faithful) / fin : 0.0,
                    static_cast<unsigned long long>(R.re.sat_miss + R.im.sat_miss + R.re.false_sat + R.im.false_sat),
                    worst);
    }
    return 0;
}

// ---------------------------------------------------------------------------- trees
std::string read_expr(const std::string& arg) {
    std::ifstream f(arg);
    if (!f) return arg;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string s = ss.str();
    const auto        i = s.find("EML");
    return i == std::string::npos ? s : s.substr(i);
}

std::vector<long double> range(const std::string& spec) {
    long double lo, hi, st;
    if (std::sscanf(spec.c_str(), "%Lf:%Lf:%Lf", &lo, &hi, &st) != 3 || st <= 0) die("bad range " + spec);
    std::vector<long double> v;
    for (long double t = lo; t <= hi + st * 1e-9L; t += st) v.push_back(t);
    return v;
}

Cfx eval_bkm(const emltree::Node& n, const Model& M, const Cfx& x, const Cfx& y, const Cfx& one) {
    if (n.kind == 'E') return M.eml(eval_bkm(*n.l, M, x, y, one), eval_bkm(*n.r, M, x, y, one));
    return n.kind == 'x' ? x : n.kind == 'y' ? y : one;
}
cld eval_ref(const emltree::Node& n, cld x, cld y) {
    if (n.kind == 'E') return std::exp(eval_ref(*n.l, x, y)) - std::log(eval_ref(*n.r, x, y));
    return n.kind == 'x' ? x : n.kind == 'y' ? y : cld(1, 0);
}

int cmd_tree(const std::vector<std::string>& pos, const Model& M, const Opts& opt) {
    if (pos.size() != 2) die("usage: fp32_model bkm tree <file|expr> [--xs=lo:hi:step] [--y=v | --ys=lo:hi:step]");
    const std::string expr = read_expr(pos[1]);
    emltree::Parser   ps(expr);
    std::unique_ptr<emltree::Node> root;
    try {
        root = ps.parse();
    } catch (const std::exception& e) {
        die(e.what());
    }
    const auto               xs = range(opt.count("xs") ? opt.at("xs") : "-4:4:0.5");
    std::vector<long double> ys;
    if (opt.count("ys")) ys = range(opt.at("ys"));
    else ys.push_back(opt.count("y") ? num(opt.at("y")) : 1.0L);
    const bool verbose = opt.count("verbose");
    const int  F       = M.params().F;
    std::printf("tree: %zu EML nodes, depth %d  [%s]\n", ps.nodes, emltree::depth(*root), M.params().str().c_str());
    const Cfx   one = M.from_cld({1, 0});
    uint64_t    pts = 0, ok1 = 0, ok16 = 0, flagged = 0, ref_bad = 0;
    long double max_err = 0, wx = 0, wy = 0;
    for (long double xv : xs)
        for (long double yv : ys) {
            const Cfx x = M.from_cld({xv, 0}), y = M.from_cld({yv, 0});
            const Cfx z = eval_bkm(*root, M, x, y, one);
            const cld r = eval_ref(*root, M.to_cld(x), M.to_cld(y));
            ++pts;
            if (!std::isfinite(r.real()) || !std::isfinite(r.imag()) || fabsl(r.real()) >= std::ldexp(1.0L, M.params().I - 1)) {
                ++ref_bad;
                if (verbose) std::printf("  x=%-8.4Lg y=%-8.4Lg ref %Lg %+Lgi (out of range)\n", xv, yv, r.real(), r.imag());
                continue;
            }
            if (z.re.flag || z.im.flag) {
                ++flagged;
                if (verbose) std::printf("  x=%-8.4Lg y=%-8.4Lg model %s %s  ref %.10Lf %+.10Lfi\n", xv, yv,
                                         M.str(z.re).c_str(), M.str(z.im).c_str(), r.real(), r.imag());
                continue;
            }
            const long double e = std::max(fabsl(std::ldexp(r.real(), F) - z.re.v), fabsl(std::ldexp(r.imag(), F) - z.im.v));
            ok1 += e <= 1, ok16 += e <= 65536;
            if (e > max_err) max_err = e, wx = xv, wy = yv;
            if (verbose)
                std::printf("  x=%-8.4Lg y=%-8.4Lg model %s %+.10Lfi  ref %.10Lf %+.10Lfi  err %.2Lf LSB\n", xv, yv,
                            M.str(z.re).c_str(), M.to_ld(z.im), r.real(), r.imag(), e);
        }
    std::printf("points %llu: <= 1 LSB %llu, <= 2^16 LSB (~1.5e-5) %llu, flagged %llu, reference out of range %llu\n",
                static_cast<unsigned long long>(pts), static_cast<unsigned long long>(ok1),
                static_cast<unsigned long long>(ok16), static_cast<unsigned long long>(flagged),
                static_cast<unsigned long long>(ref_bad));
    std::printf("max error %.3Lf LSB (%.3Le absolute) at x=%Lg y=%Lg\n", max_err, std::ldexp(max_err, -F), wx, wy);
    return 0;
}

// convergence map: '#' converged (final remainder * 2^stages <= 2), '.' diverged
int cmd_domain(const Model& M, const Opts& opt) {
    const std::string mode = opt.count("mode") ? opt.at("mode") : "l";
    const bool        l    = mode == "l";
    const long double r0 = l ? 0.25L : -1.5L, r1 = l ? 2.25L : 1.0L, i1 = l ? 1.75L : 1.25L;
    const int         nx = 80, ny = 36;
    std::printf("%s-mode convergence map [%s]: x = Re %s %.2Lf .. %.2Lf, y = Im %s %.2Lf .. %.2Lf\n",
                l ? "L" : "E", M.params().str().c_str(), l ? "w" : "L", r0, r1, l ? "w" : "L", -i1, i1);
    uint64_t in = 0, tot = 0;
    for (int iy = ny; iy >= 0; --iy) {
        const long double im = -i1 + 2 * i1 * iy / ny;
        std::printf("  %6.3Lf |", im);
        for (int ix = 0; ix <= nx; ++ix) {
            const long double re  = r0 + (r1 - r0) * ix / nx;
            const long double res = l ? M.probe_l({re, im}) : M.probe_e({re, im});
            const bool        ok  = std::isfinite(res) && res <= 2;
            in += ok, ++tot;
            std::putchar(ok ? '#' : '.');
        }
        std::putchar('\n');
    }
    std::printf("  converged %llu / %llu grid points\n", static_cast<unsigned long long>(in),
                static_cast<unsigned long long>(tot));
    return 0;
}

}  // namespace

int run_bkm(const std::vector<std::string>& pos, const Opts& opt) {
    if (pos.empty()) die("usage: fp32_model bkm selftest|exp|ln|eml|accuracy|sweep|tree ...");
    const std::string& c = pos[0];
    if (c == "sweep") return cmd_sweep(opt);
    const Model M(params_from(opt, {"func", "n", "seed", "xs", "ys", "y", "verbose", "mode"}));
    if (c == "selftest") return cmd_selftest(M);
    if (c == "exp" || c == "ln" || c == "eml") return cmd_eval(c, pos, M);
    if (c == "accuracy") return cmd_accuracy(M, opt);
    if (c == "tree") return cmd_tree(pos, M, opt);
    if (c == "domain") return cmd_domain(M, opt);
    die("unknown bkm command " + c);
}
