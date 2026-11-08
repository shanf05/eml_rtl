// -----------------------------------------------------------------------------
// binary_cli.cpp - fp32_model commands for the binary blocks (--func=sub|eml)
//
//   fp32_model selftest  --func=sub|eml [--param=v ...]
//   fp32_model accuracy  --func=eml [--n=N] [--seed=S] [--threads=T]   (random sample vs exact)
//   fp32_model vectors <file> --func=sub|eml [--n=N] [--seed=S]
//   fp32_model eval <a> <b> --func=sub|eml
//
// eml takes the parameters of both models (names are disjoint), e.g. --domain=1,
// and --phase=1 for the phase-bit mode (vectors get a 4th column: hex flags
// bit0 = xp, bit1 = yp, bit2 = expected zp).
// -----------------------------------------------------------------------------
#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "fp32_binary_models.hpp"

using expfp32::bits2f;
using expfp32::f2bits;
using expfp32::is_nan;

namespace {

using Opts = std::map<std::string, std::string>;

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "ERROR: %s\n", msg.c_str());
    std::exit(2);
}

long opt_long(const Opts& o, const std::string& name, long def) {
    const auto it = o.find(name);
    return it == o.end() ? def : std::strtol(it->second.c_str(), nullptr, 0);
}

uint32_t parse_x(const std::string& s) {
    if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0)
        return static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 16));
    return f2bits(std::strtof(s.c_str(), nullptr));
}

struct Pair { uint32_t a, b; };

// -----------------------------------------------------------------------------
// test input generators
// -----------------------------------------------------------------------------
const std::vector<uint32_t>& special_values() {
    static const std::vector<uint32_t> v = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu, 0x00800000u,
        0x80800000u, 0x00800001u, 0x3F800000u, 0xBF800000u, 0x3F800001u, 0xBF800001u, 0x3F7FFFFFu,
        0x3FC00000u, 0xC0000000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F7FFFFEu, 0x7F800000u, 0xFF800000u,
        0x7FC00000u, 0xFFC00000u, 0x7F800001u, 0x402DF854u, 0x4B800000u,
    };
    return v;
}

uint32_t pack(uint32_t s, uint32_t e, uint32_t m) { return (s << 31) | (e << 23) | (m & 0x7FFFFFu); }

// mantissa with either full entropy or only a few set bits (provokes rounding ties)
uint32_t rand_mant(std::mt19937& rng) {
    switch (rng() % 3) {
        case 0:  return rng() & 0x7FFFFFu;
        case 1:  return (1u << (rng() % 23)) | (1u << (rng() % 23));
        default: return (rng() & 0x7FFFFFu) & ~((1u << (rng() % 23)) - 1);
    }
}

void sub_inputs(std::mt19937& rng, long n, std::vector<Pair>& v) {
    for (uint32_t a : special_values())
        for (uint32_t b : special_values()) v.push_back({a, b});
    for (long i = 0; i < n / 4; ++i) v.push_back({static_cast<uint32_t>(rng()), static_cast<uint32_t>(rng())});
    for (long i = 0; i < n / 4; ++i) {                       // every exponent difference 0..30 (+ beyond)
        const uint32_t d  = rng() % 32;
        const uint32_t ea = 1 + rng() % 254;
        const uint32_t eb = ea > d ? ea - d : 0;
        Pair p{pack(rng() & 1, ea, rand_mant(rng)), pack(rng() & 1, eb, rand_mant(rng))};
        if (rng() & 1) std::swap(p.a, p.b);
        v.push_back(p);
    }
    for (long i = 0; i < n / 4; ++i) {                       // cancellation: b close to a
        const uint32_t a = pack(rng() & 1, rng() % 255, rng());
        const int      k = static_cast<int>(rng() % 81) - 40;
        uint32_t       b = a + k;
        if (rng() % 4 == 0) b = (b & 0x807FFFFFu) | (((((a >> 23) & 0xFF) + (rng() & 1 ? 1 : -1)) & 0xFF) << 23);
        if ((b & 0x7F800000u) == 0x7F800000u) b = a;
        v.push_back({a, b});
    }
    for (long i = 0; i < n / 8; ++i)                         // subnormals / tiny normals
        v.push_back({pack(rng() & 1, rng() % 3, rng()), pack(rng() & 1, rng() % 3, rng())});
    for (long i = 0; v.size() < static_cast<size_t>(n) + special_values().size() * special_values().size(); ++i)
        v.push_back({pack(rng() & 1, 250 + rng() % 5, rng()), pack(rng() & 1, 250 + rng() % 5, rng())});   // overflow
}

// mode: 0 = everything (vectors), 1 = generic random only, 2 = cancellation exp(x) ~ ln(y) only
void eml_inputs(std::mt19937& rng, long n, std::vector<Pair>& v, int mode = 0) {
    if (mode == 0)
        for (uint32_t a : special_values())
            for (uint32_t b : special_values()) v.push_back({a, b});
    const long n_gen = mode == 0 ? n * 3 / 4 : mode == 1 ? n : 0;
    const long n_can = mode == 0 ? n - n * 3 / 4 : mode == 2 ? n : 0;
    std::uniform_real_distribution<float> ux(-110.0f, 90.0f), sx(-5.0f, 5.0f), uy(0.01f, 100.0f);
    auto rx = [&]() -> uint32_t {
        switch (rng() % 3) {
            case 0:  return static_cast<uint32_t>(rng());
            case 1:  return f2bits(ux(rng));
            default: return f2bits(sx(rng));
        }
    };
    auto ry = [&]() -> uint32_t {
        switch (rng() % 3) {
            case 0:  return static_cast<uint32_t>(rng());
            case 1:  return pack(0, rng() % 255, rng());
            default: return f2bits(uy(rng));
        }
    };
    for (long i = 0; i < n_gen; ++i) v.push_back({rx(), ry()});
    for (long i = 0; i < n_can; ++i) {                       // cancellation: exp(x) ~ ln(y)
        const uint32_t y  = pack(0, 128 + rng() % 127, rng());
        const float    x  = static_cast<float>(logl(logl(static_cast<long double>(bits2f(y)))));
        v.push_back({f2bits(x) + static_cast<uint32_t>(static_cast<int>(rng() % 9) - 4), y});
    }
}

// -----------------------------------------------------------------------------
// reference for eml: exp(x) - ln(y) in long double (ln with domain substitution)
// -----------------------------------------------------------------------------
long double ref_eml(uint32_t x, uint32_t y, int domain) {
    const float fx = bits2f(x);
    const float fy = bits2f(lnfp32::Model::substitute(y, domain));
    if (std::isnan(fx) || std::isnan(fy) || fy < 0.0f) return NAN;
    const long double ly = fy == 0.0f ? -INFINITY : logl(static_cast<long double>(fy));
    return expl(static_cast<long double>(fx)) - ly;
}

long double fp32_ulp(long double v) {
    int ex = 0;
    frexpl(fabsl(v), &ex);
    return ldexpl(1.0L, std::max(ex - 1, -126) - 23);
}

struct EmlStats {
    uint64_t    n = 0, nan_ref = 0, nan_bad = 0, inf_ref = 0, inf_bad = 0, finite = 0, cr = 0, faithful = 0;
    uint64_t    bins[6] = {};   // ulp error of the result: <=0.5, <=1, <=2, <=4, <=16, >16
    long double max_res = 0, max_op = 0;   // max ulp error w.r.t. result / w.r.t. larger operand
    Pair        max_res_in{0, 0}, max_op_in{0, 0};

    void merge(const EmlStats& o) {
        n += o.n; nan_ref += o.nan_ref; nan_bad += o.nan_bad; inf_ref += o.inf_ref; inf_bad += o.inf_bad;
        finite += o.finite; cr += o.cr; faithful += o.faithful;
        for (int i = 0; i < 6; ++i) bins[i] += o.bins[i];
        if (o.max_res > max_res) { max_res = o.max_res; max_res_in = o.max_res_in; }
        if (o.max_op > max_op) { max_op = o.max_op; max_op_in = o.max_op_in; }
    }
};

void eml_accumulate(const fp32bin::EmlModel& m, int domain, Pair p, EmlStats& st) {
    uint32_t       e, l;
    const uint32_t r     = m.eval(p.a, p.b, &e, &l);
    const long double ex = ref_eml(p.a, p.b, domain);
    ++st.n;
    if (std::isnan(ex)) {
        ++st.nan_ref;
        if (!is_nan(r)) ++st.nan_bad;
        return;
    }
    const uint32_t rn = f2bits(static_cast<float>(ex));
    if (std::isinf(bits2f(rn))) {
        ++st.inf_ref;
        if (r != rn) ++st.inf_bad;
        return;
    }
    ++st.finite;
    if (r == rn) ++st.cr;
    const float       rf  = bits2f(r);
    const long double err = std::isfinite(rf) ? fabsl(static_cast<long double>(rf) - ex) : INFINITY;
    const long double eu  = ex == 0.0L ? (rf == 0.0f ? 0.0L : INFINITY) : err / fp32_ulp(ex);
    const long double ee  = expl(static_cast<long double>(bits2f(p.a)));
    const long double ll  = fabsl(ex - ee);   // |ln y|
    const long double eo  = err / fp32_ulp(std::max(fabsl(ee), ll));
    if (eu < 1.0L || r == rn) ++st.faithful;
    const int bin = r == rn ? 0 : eu <= 1 ? 1 : eu <= 2 ? 2 : eu <= 4 ? 3 : eu <= 16 ? 4 : 5;
    ++st.bins[bin];
    if (eu > st.max_res) { st.max_res = eu; st.max_res_in = p; }
    if (eo > st.max_op) { st.max_op = eo; st.max_op_in = p; }
}

// -----------------------------------------------------------------------------
// commands
// -----------------------------------------------------------------------------
struct Case { uint32_t a, b, y; const char* what; };

int selftest_sub() {
    const Case cases[] = {
        {0x7F800000u, 0x7F800000u, expfp32::FP32_QNAN, "inf - inf -> NaN"},
        {0x7F800000u, 0xFF800000u, 0x7F800000u, "inf - -inf -> inf"},
        {0x3F800000u, 0x7F800000u, 0xFF800000u, "1 - inf -> -inf"},
        {0x00000000u, 0x00000000u, 0x00000000u, "0 - 0 -> +0"},
        {0x80000000u, 0x00000000u, 0x80000000u, "-0 - 0 -> -0"},
        {0x80000000u, 0x80000000u, 0x00000000u, "-0 - -0 -> +0"},
        {0x3F800000u, 0x3F800000u, 0x00000000u, "1 - 1 -> +0"},
        {0x7F7FFFFFu, 0xFF7FFFFFu, 0x7F800000u, "max - -max -> inf"},
        {0x00800000u, 0x00000001u, 0x007FFFFFu, "minnorm - minsub"},
        {0x00000003u, 0x00000001u, 0x00000002u, "subnormal difference"},
        {0x3F800000u, 0x33800000u, 0x3F7FFFFFu, "1 - 2^-24"},
        {0x3F800000u, 0xB3800000u, 0x3F800000u, "1 + 2^-24 (tie -> even)"},
        {0x3F800000u, 0xB4400000u, 0x3F800002u, "1 + 1.5 ulp (tie -> even)"},
        {0x3F800001u, 0x3F800000u, 0x34000000u, "cancellation -> 2^-23"},
        {0x7FC00001u, 0x3F800000u, expfp32::FP32_QNAN, "NaN payload -> canonical"},
    };
    int fails = 0;
    for (const auto& c : cases) {
        const uint32_t y  = fp32bin::sub(c.a, c.b);
        const bool     ok = y == c.y;
        fails += !ok;
        std::printf("%-4s %-28s %08" PRIx32 " - %08" PRIx32 " = %08" PRIx32 " (exp %08" PRIx32 ")\n",
                    ok ? "ok" : "FAIL", c.what, c.a, c.b, y, c.y);
    }
    std::printf("SELFTEST %s\n", fails ? "FAILED" : "PASSED");
    return fails ? 1 : 0;
}

int accuracy_eml_mode(const fp32bin::EmlModel& m, int domain, long n, uint32_t seed, unsigned threads, int mode) {
    std::vector<EmlStats>    part(threads);
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back([&, t] {
            std::mt19937      rng(seed * 7919u + t);
            std::vector<Pair> v;
            eml_inputs(rng, n / threads, v, mode);
            for (const Pair& p : v) eml_accumulate(m, domain, p, part[t]);
        });
    }
    for (auto& th : pool) th.join();
    EmlStats st;
    for (const auto& p : part) st.merge(p);
    auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * a / b : 100.0; };
    std::printf("== %s\n", mode == 1 ? "generic random inputs" : "cancellation inputs exp(x) ~ ln(y)");
    std::printf("inputs              : %" PRIu64 "\n", st.n);
    std::printf("NaN expected        : %" PRIu64 " (wrong: %" PRIu64 ")\n", st.nan_ref, st.nan_bad);
    std::printf("+-inf expected      : %" PRIu64 " (wrong: %" PRIu64 ")\n", st.inf_ref, st.inf_bad);
    std::printf("finite results      : %" PRIu64 "\n", st.finite);
    std::printf("correctly rounded   : %.4f %%\n", pct(st.cr, st.finite));
    std::printf("faithful (< 1 ulp)  : %.4f %%\n", pct(st.faithful, st.finite));
    const char* names[] = {"exact RN", "<= 1 ulp", "<= 2 ulp", "<= 4 ulp", "<= 16 ulp", "> 16 ulp"};
    for (int i = 0; i < 6; ++i) std::printf("  %-10s %14" PRIu64 "\n", names[i], st.bins[i]);
    std::printf("max err / ulp(result)  : %.3Lg at x=%08" PRIx32 " y=%08" PRIx32 "\n", st.max_res,
                st.max_res_in.a, st.max_res_in.b);
    std::printf("max err / ulp(operand) : %.4Lf at x=%08" PRIx32 " y=%08" PRIx32 "  (bounded by exp + ln + sub rounding)\n",
                st.max_op, st.max_op_in.a, st.max_op_in.b);
    return st.nan_bad || st.inf_bad ? 1 : 0;
}

int accuracy_eml(const fp32bin::EmlModel& m, int domain, long n, uint32_t seed, unsigned threads) {
    const int r1 = accuracy_eml_mode(m, domain, n, seed, threads, 1);
    std::printf("\n");
    const int r2 = accuracy_eml_mode(m, domain, n / 4, seed + 1, threads, 2);
    return r1 | r2;
}

int write_vectors(const std::string& func, const fp32bin::EmlModel& m, const std::string& file, long n, uint32_t seed,
                  bool phase) {
    std::mt19937      rng(seed);
    std::vector<Pair> v;
    if (func == "sub") sub_inputs(rng, n, v); else eml_inputs(rng, n, v);
    FILE* f = std::fopen(file.c_str(), "w");
    if (!f) die("cannot open " + file);
    if (phase) {   // every flag combination for each input pair (cycled), 25 % yp
        size_t k = 0;
        for (const Pair& p : v) {
            const bool             xp = (k & 1) != 0, yp = (k & 6) == 6;
            const fp32bin::PhaseVal z  = m.eval_phase({p.a, xp}, {p.b, yp});
            std::fprintf(f, "%08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %x\n", p.a, p.b, z.v,
                         (xp ? 1 : 0) | (yp ? 2 : 0) | (z.p ? 4 : 0));
            ++k;
        }
        std::fclose(f);
        std::printf("wrote %zu phase vectors to %s\n", v.size(), file.c_str());
        return 0;
    }
    for (const Pair& p : v)
        std::fprintf(f, "%08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n", p.a, p.b,
                     func == "sub" ? fp32bin::sub(p.a, p.b) : m.eval(p.a, p.b));
    std::fclose(f);
    std::printf("wrote %zu vectors to %s\n", v.size(), file.c_str());
    return 0;
}

}  // namespace

int run_binary(const std::string& cmd, const std::vector<std::string>& pos, const Opts& opt) {
    const std::string func = opt.at("func");
    expfp32::Config   ce;
    lnfp32::Config    cl;
    for (const auto& [k, v] : opt) {
        if (k == "func" || k == "threads" || k == "n" || k == "seed" || k == "phase") continue;
        if (k == "ftz") { ce.subnormals = false; continue; }
        const long val = std::strtol(v.c_str(), nullptr, 0);
        if (!ce.set(k, val) && !cl.set(k, val)) die("unknown option --" + k);
    }
    fp32bin::EmlModel* m = nullptr;
    try {
        m = new fp32bin::EmlModel(ce, cl);
    } catch (const std::exception& e) {
        die(e.what());
    }

    if (cmd == "selftest") {
        if (func == "sub") return selftest_sub();
        const long hw = static_cast<long>(std::max(1u, std::thread::hardware_concurrency()));
        return accuracy_eml(*m, cl.domain, 2000000, 1, static_cast<unsigned>(hw));
    }
    if (cmd == "accuracy") {
        if (func != "eml") die("accuracy is only defined for --func=eml (sub is exact IEEE by construction)");
        const long hw = static_cast<long>(std::max(1u, std::thread::hardware_concurrency()));
        return accuracy_eml(*m, cl.domain, opt_long(opt, "n", 100000000), static_cast<uint32_t>(opt_long(opt, "seed", 1)),
                            static_cast<unsigned>(opt_long(opt, "threads", hw)));
    }
    if (cmd == "vectors") {
        if (pos.size() != 1) die("usage: fp32_model vectors <file> --func=sub|eml [--n=N] [--seed=S]");
        const bool phase = opt_long(opt, "phase", 0) != 0;
        if (phase && func != "eml") die("--phase only applies to --func=eml");
        return write_vectors(func, *m, pos[0], opt_long(opt, "n", 100000), static_cast<uint32_t>(opt_long(opt, "seed", 1)),
                             phase);
    }
    if (cmd == "eval") {
        if (pos.size() != 2) die("usage: fp32_model eval <a> <b> --func=sub|eml");
        const uint32_t a = parse_x(pos[0]), b = parse_x(pos[1]);
        if (func == "sub") {
            const uint32_t y = fp32bin::sub(a, b);
            std::printf("%08" PRIx32 " (%.9g) - %08" PRIx32 " (%.9g) = %08" PRIx32 " (%.9g)\n", a, bits2f(a), b,
                        bits2f(b), y, bits2f(y));
        } else {
            uint32_t       e, l;
            const uint32_t r  = m->eval(a, b, &e, &l);
            const long double ex = ref_eml(a, b, cl.domain);
            std::printf("exp(x) = %08" PRIx32 " (%.9g)\nln(y)  = %08" PRIx32 " (%.9g)\neml    = %08" PRIx32 " (%.9g)\n", e,
                        bits2f(e), l, bits2f(l), r, bits2f(r));
            std::printf("exact  = %.12Lg\n", ex);
        }
        return 0;
    }
    die("command '" + cmd + "' not available for --func=" + func);
}
