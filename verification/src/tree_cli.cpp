// -----------------------------------------------------------------------------
// tree_cli.cpp - evaluate a pure EML expression tree (from eml_compiler_v4.py)
//
//   fp32_model tree <file|expr> [--xs=lo:hi:step] [--y=v] [--ys=lo:hi:step] [--domain=0..2]
//
// Expression grammar: EML[a, b] | 1 | x | y
// Every point is evaluated three ways:
//   hw      : bit-accurate FP32 EML model (= rtl/eml_node.vhd at every node)
//   real    : long double, extended reals (ln 0 = -inf, exp(-inf) = 0, ln(<0) = NaN)
//   complex : complex long double, principal branch (semantics of the EML paper)
//   hw+pi   : FP32 model extended by a 1-bit phase flag per value (Im = 0 or -pi):
//             ln side uses ln|v| and outputs flag = (v < 0), exp side negates the result
//             if its input carries the flag (exp(a +- i pi) = -e^a). Exact complex semantics
//             as long as no flagged value reaches an ln input (counted as "unsupported").
// and hw is compared against Re(complex) where Im(complex) ~ 0.
// -----------------------------------------------------------------------------
#include <cinttypes>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "fp32_binary_models.hpp"

using expfp32::bits2f;
using expfp32::f2bits;

namespace {

using Opts = std::map<std::string, std::string>;
using cld  = std::complex<long double>;

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "ERROR: %s\n", msg.c_str());
    std::exit(2);
}

struct Node {
    char                  kind;   // 'E' (EML), '1', 'x', 'y'
    std::unique_ptr<Node> l, r;
};

struct Parser {
    const std::string& s;
    size_t             p = 0;
    size_t             nodes = 0;

    void ws() { while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) ++p; }
    void expect(char c) {
        ws();
        if (p >= s.size() || s[p] != c) die(std::string("parse error: expected '") + c + "' at " + std::to_string(p));
        ++p;
    }
    std::unique_ptr<Node> parse() {
        ws();
        auto n = std::make_unique<Node>();
        if (s.compare(p, 3, "EML") == 0) {
            p += 3;
            expect('[');
            n->kind = 'E';
            n->l    = parse();
            expect(',');
            n->r    = parse();
            expect(']');
            ++nodes;
        } else if (p < s.size() && (s[p] == '1' || s[p] == 'x' || s[p] == 'y')) {
            n->kind = s[p++];
        } else {
            die("parse error at " + std::to_string(p));
        }
        return n;
    }
};

int depth(const Node& n) { return n.kind == 'E' ? 1 + std::max(depth(*n.l), depth(*n.r)) : 0; }

uint32_t eval_hw(const Node& n, const fp32bin::EmlModel& m, uint32_t x, uint32_t y) {
    switch (n.kind) {
        case 'E': return m.eval(eval_hw(*n.l, m, x, y), eval_hw(*n.r, m, x, y));
        case 'x': return x;
        case 'y': return y;
        default:  return 0x3F800000u;
    }
}

struct PiVal {
    uint32_t v;
    bool     pi;    // imaginary part is +-pi
    bool     bad;   // a flagged value reached an ln input -> general complex needed
};

// phase-bit evaluation with the bit-accurate phase model (= eml_node with G_PHASE)
PiVal eval_pi(const Node& n, const fp32bin::EmlModel& m, uint32_t x, uint32_t y) {
    switch (n.kind) {
        case 'E': {
            const PiVal             a = eval_pi(*n.l, m, x, y), b = eval_pi(*n.r, m, x, y);
            const fp32bin::PhaseVal z = m.eval_phase({a.v, a.pi}, {b.v, b.pi});
            return {z.v, z.p, a.bad || b.bad || b.pi};
        }
        case 'x': return {x, false, false};
        case 'y': return {y, false, false};
        default:  return {0x3F800000u, false, false};
    }
}

long double eval_real(const Node& n, long double x, long double y) {
    switch (n.kind) {
        case 'E': {
            const long double a = eval_real(*n.l, x, y), b = eval_real(*n.r, x, y);
            const long double lb = b == 0.0L ? -INFINITY : (b < 0.0L ? NAN : logl(b));
            return expl(a) - lb;
        }
        case 'x': return x;
        case 'y': return y;
        default:  return 1.0L;
    }
}

cld eval_cplx(const Node& n, cld x, cld y) {
    switch (n.kind) {
        case 'E': return std::exp(eval_cplx(*n.l, x, y)) - std::log(eval_cplx(*n.r, x, y));
        case 'x': return x;
        case 'y': return y;
        default:  return cld(1.0L, 0.0L);
    }
}

std::vector<long double> range(const std::string& spec) {
    long double lo, hi, st;
    if (std::sscanf(spec.c_str(), "%Lf:%Lf:%Lf", &lo, &hi, &st) != 3 || st <= 0) die("bad range " + spec);
    std::vector<long double> v;
    for (long double t = lo; t <= hi + st * 1e-9L; t += st) v.push_back(t);
    return v;
}

std::string read_expr(const std::string& arg) {
    std::ifstream f(arg);
    if (!f) return arg;
    std::stringstream ss;
    ss << f.rdbuf();
    std::string s = ss.str();
    const auto  i = s.find("EML");
    return i == std::string::npos ? s : s.substr(i);
}

}  // namespace

int run_tree(const std::vector<std::string>& pos, const Opts& opt) {
    if (pos.size() != 1) die("usage: fp32_model tree <file|expr> [--xs=lo:hi:step] [--y=v | --ys=lo:hi:step]");
    expfp32::Config ce;
    lnfp32::Config  cl;
    for (const auto& [k, v] : opt) {
        if (k == "func" || k == "xs" || k == "ys" || k == "y" || k == "verbose") continue;
        if (!ce.set(k, std::strtol(v.c_str(), nullptr, 0)) && !cl.set(k, std::strtol(v.c_str(), nullptr, 0)))
            die("unknown option --" + k);
    }
    const fp32bin::EmlModel m(ce, cl);

    const std::string expr = read_expr(pos[0]);
    Parser            ps{expr};
    const auto        root = ps.parse();
    const bool        verbose = opt.count("verbose");

    const auto xs = range(opt.count("xs") ? opt.at("xs") : "-4:4:0.25");
    std::vector<long double> ys;
    if (opt.count("ys")) ys = range(opt.at("ys"));
    else ys.push_back(opt.count("y") ? std::strtold(opt.at("y").c_str(), nullptr) : 1.0L);

    std::printf("tree: %zu EML nodes, depth %d, domain %d\n", ps.nodes, depth(*root), cl.domain);
    uint64_t    pts = 0, real_dom = 0, hw_finite = 0, hw_ok4 = 0, hw_nan = 0, real_nan = 0;
    uint64_t    pi_ok4 = 0, pi_bad = 0;
    long double max_rel = 0;
    long double max_x = 0, max_y = 0;
    for (long double xv : xs) {
        for (long double yv : ys) {
            const float    xf = static_cast<float>(xv), yf = static_cast<float>(yv);
            const uint32_t h  = eval_hw(*root, m, f2bits(xf), f2bits(yf));
            const long double r = eval_real(*root, xf, yf);
            const cld         c = eval_cplx(*root, cld(xf, 0.0L), cld(yf, 0.0L));
            ++pts;
            const bool in_domain = std::isfinite(c.real()) && fabsl(c.imag()) < 1e-9L * (1.0L + fabsl(c.real()));
            const float hf = bits2f(h);
            const PiVal pv = eval_pi(*root, m, f2bits(xf), f2bits(yf));
            if (std::isnan(r)) ++real_nan;
            if (std::isnan(hf)) ++hw_nan;
            if (in_domain) {
                ++real_dom;
                if (std::isfinite(hf)) {
                    ++hw_finite;
                    const long double rel = fabsl(hf - c.real()) / std::max(fabsl(c.real()), 1e-30L);
                    if (rel < 1e-4L) ++hw_ok4;
                    if (rel > max_rel) { max_rel = rel; max_x = xf; max_y = yf; }
                }
                const float pf = bits2f(pv.v);
                if (pv.bad) ++pi_bad;
                else if (std::isfinite(pf) && (fabsl(pf - c.real()) <= 1e-4L * fabsl(c.real()) ||
                                               fabsl(pf - c.real()) < 1e-6L))
                    ++pi_ok4;
            }
            if (verbose)
                std::printf("x=%-10.6g y=%-10.6g hw=%-15.8g hw+pi=%-15.8g%s real=%-15.8Lg complex=%.10Lg%+.3Lgi\n", xf,
                            yf, hf, bits2f(pv.v), pv.bad ? "(unsup)" : (pv.pi ? "(-ipi)" : ""), r, c.real(), c.imag());
        }
    }
    auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * a / b : 0.0; };
    std::printf("points                    : %" PRIu64 "\n", pts);
    std::printf("real-valued (complex ref) : %" PRIu64 "\n", real_dom);
    std::printf("hw finite there           : %" PRIu64 " (%.1f %%)\n", hw_finite, pct(hw_finite, real_dom));
    std::printf("hw rel err < 1e-4 there   : %" PRIu64 " (%.1f %%)\n", hw_ok4, pct(hw_ok4, real_dom));
    std::printf("hw NaN / real-ld NaN      : %" PRIu64 " / %" PRIu64 "\n", hw_nan, real_nan);
    std::printf("hw+pi correct there       : %" PRIu64 " (%.1f %%), unsupported (ln of flagged value): %" PRIu64 "\n",
                pi_ok4, pct(pi_ok4, real_dom), pi_bad);
    std::printf("max hw rel err            : %.3Lg at x=%.6Lg y=%.6Lg\n", max_rel, max_x, max_y);
    return 0;
}
