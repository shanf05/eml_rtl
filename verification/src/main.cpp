// -----------------------------------------------------------------------------
// exp_model - CLI around the bit-accurate FP32 e^x model
//
//   exp_model selftest   [--param=v ...]
//   exp_model exhaustive [--threads=N] [--param=v ...]
//   exp_model vectors <file> [--n=N] [--seed=S] [--param=v ...]
//   exp_model eval <x> [<x> ...]           x = decimal float or 0xHEX bits
//   exp_model tables <file>                 dump constants + ROM contents
//   exp_model vhdl <file>                   VHDL package with widths, constants, ROMs
//
// --param=v sets any Config field (see exp_fp32_model.hpp), e.g. --wf_r=34,
// --subnormals=0. --ftz is short for --subnormals=0.
// -----------------------------------------------------------------------------
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "exp_fp32_model.hpp"
#include "fp32_ref.hpp"

using namespace expfp32;

namespace {

struct Args {
    std::string              cmd;
    std::vector<std::string> pos;
    std::map<std::string, std::string> opt;
};

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "ERROR: %s\n", msg.c_str());
    std::exit(2);
}

Args parse(int argc, char** argv) {
    Args a;
    if (argc < 2) die("missing command (selftest | exhaustive | vectors | eval | tables)");
    a.cmd = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string s = argv[i];
        if (s.rfind("--", 0) == 0) {
            const auto eq = s.find('=');
            a.opt[s.substr(2, eq == std::string::npos ? std::string::npos : eq - 2)] =
                eq == std::string::npos ? "1" : s.substr(eq + 1);
        } else {
            a.pos.push_back(s);
        }
    }
    return a;
}

long opt_long(const Args& a, const std::string& name, long def) {
    const auto it = a.opt.find(name);
    return it == a.opt.end() ? def : std::strtol(it->second.c_str(), nullptr, 0);
}

Config make_config(const Args& a) {
    Config c;
    for (const auto& [k, v] : a.opt) {
        if (k == "threads" || k == "n" || k == "seed") continue;
        if (k == "ftz") { c.subnormals = false; continue; }
        if (!c.set(k, std::strtol(v.c_str(), nullptr, 0))) die("unknown option --" + k);
    }
    return c;
}

uint32_t parse_x(const std::string& s) {
    if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0)
        return static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 16));
    return f2bits(std::strtof(s.c_str(), nullptr));
}

// -----------------------------------------------------------------------------
// Accuracy statistics
// -----------------------------------------------------------------------------
struct Stats {
    static constexpr int kBins = 12;  // [0,.5] (.5,.6] ... (.9,1] (1,2] (2,inf)
    uint64_t total = 0, nan_in = 0, nan_bad = 0;
    uint64_t exact_rn = 0;            // bit-identical to correctly rounded result
    uint64_t faithful = 0;            // error < 1 ulp
    uint64_t r_violations = 0;        // R outside [-1/2, 1/2): range reduction broken
    uint64_t sub_total = 0, sub_rn = 0;   // inputs with subnormal correctly rounded result
    uint64_t ovf_total = 0, ovf_ok = 0;   // correctly rounded result is +inf
    uint64_t bins[kBins] = {};
    long double max_err = 0;
    uint32_t    max_err_x = 0;
    std::vector<uint32_t> bad;        // first non-faithful inputs

    void merge(const Stats& o) {
        total += o.total; nan_in += o.nan_in; nan_bad += o.nan_bad;
        exact_rn += o.exact_rn; faithful += o.faithful; r_violations += o.r_violations;
        sub_total += o.sub_total; sub_rn += o.sub_rn; ovf_total += o.ovf_total; ovf_ok += o.ovf_ok;
        for (int i = 0; i < kBins; ++i) bins[i] += o.bins[i];
        if (o.max_err > max_err) { max_err = o.max_err; max_err_x = o.max_err_x; }
        for (uint32_t x : o.bad) if (bad.size() < 16) bad.push_back(x);
    }
};

void accumulate(const Model& model, uint32_t x, Stats& st) {
    Trace t;
    const uint32_t y = model.eval(x, &t);
    ++st.total;
    if (!t.special && !t.r_ok) ++st.r_violations;

    if (is_nan(x)) {
        ++st.nan_in;
        if (!is_nan(y)) ++st.nan_bad;
        return;
    }
    const long double exact = ref_exp(x);
    const uint32_t    rn    = f2bits(static_cast<float>(exact));
    const bool        rn_ok = y == rn;
    const bool        is_sub = (rn & 0x7F800000u) == 0 && rn != 0;

    if (rn == FP32_PINF) {
        ++st.ovf_total;
        if (rn_ok) { ++st.ovf_ok; ++st.exact_rn; ++st.faithful; ++st.bins[0]; }
        else if (st.bad.size() < 16) st.bad.push_back(x);
        return;
    }
    if (is_sub) { ++st.sub_total; if (rn_ok) ++st.sub_rn; }
    if (rn_ok) ++st.exact_rn;

    const long double err = rn_ok ? std::min(ulp_error(y, exact), 0.5L) : ulp_error(y, exact);
    if (err < 1.0L) ++st.faithful;
    else if (st.bad.size() < 16) st.bad.push_back(x);
    if (err > st.max_err) { st.max_err = err; st.max_err_x = x; }

    int bin;
    if (err <= 0.5L)      bin = 0;
    else if (err <= 1.0L) bin = std::min(5, static_cast<int>((err - 0.5L) * 10.0L - 1e-12L) + 1);
    else if (err <= 2.0L) bin = 6;
    else                  bin = 7;
    ++st.bins[bin];
}

void print_trace(const Model& model, uint32_t x) {
    Trace t;
    const uint32_t y  = model.eval(x, &t);
    const uint32_t rn = ref_exp_rn(x);
    std::printf("x      = 0x%08" PRIx32 "  (%.9g)\n", x, bits2f(x));
    if (t.special) {
        std::printf("special case\n");
    } else {
        const Config& c = model.cfg();
        std::printf("X      = %" PRId64 "  (%.12Lg)\n", t.X, ldexpl(t.X, -c.wfx));
        std::printf("k      = %" PRId32 "\n", t.k);
        std::printf("R      = %" PRId64 "  (%.12Lg)%s\n", t.R, ldexpl(t.R, -c.wf_r), t.r_ok ? "" : "  OUT OF RANGE");
        std::printf("a_idx  = %" PRIu32 "\n", t.a_idx);
        std::printf("Z      = 0x%" PRIx64 "\n", t.Z);
        std::printf("T      = 0x%" PRIx64 "  (%.12Lg)\n", t.T, ldexpl(t.T, -c.wf_t));
        std::printf("P      = 0x%" PRIx64 "  (%.12Lg)\n", t.P, ldexpl(t.P, -c.wf_r));
        std::printf("E      = 0x%" PRIx64 "  (%.15Lg)\n", t.E, ldexpl(t.E, -c.wf_e));
        std::printf("be     = %" PRId32 "\n", t.be);
    }
    std::printf("y      = 0x%08" PRIx32 "  (%.9g)\n", y, bits2f(y));
    std::printf("ref_rn = 0x%08" PRIx32 "  (%.9g)  %s\n", rn, bits2f(rn), y == rn ? "MATCH" : "DIFF");
    if (!is_nan(x)) std::printf("error  = %.4Lf ulp\n", ulp_error(y, ref_exp(x)));
}

// -----------------------------------------------------------------------------
// Commands
// -----------------------------------------------------------------------------
int cmd_exhaustive(const Model& model, unsigned threads) {
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Stats>       part(threads);
    std::vector<std::thread> pool;
    constexpr uint64_t       kN = 1ull << 32;
    for (unsigned i = 0; i < threads; ++i) {
        pool.emplace_back([&, i] {
            const uint64_t lo = kN * i / threads, hi = kN * (i + 1) / threads;
            for (uint64_t x = lo; x < hi; ++x) accumulate(model, static_cast<uint32_t>(x), part[i]);
        });
    }
    for (auto& th : pool) th.join();
    Stats st;
    for (const auto& p : part) st.merge(p);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    const uint64_t num = st.total - st.nan_in;
    auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * a / b : 100.0; };
    std::printf("config           : %s\n", model.cfg().str().c_str());
    std::printf("inputs           : %" PRIu64 " (%.1f s, %u threads)\n", st.total, secs, threads);
    std::printf("NaN inputs       : %" PRIu64 " (wrong: %" PRIu64 ")\n", st.nan_in, st.nan_bad);
    std::printf("R range errors   : %" PRIu64 "\n", st.r_violations);
    std::printf("correctly rounded: %" PRIu64 " / %" PRIu64 " (%.6f %%)\n", st.exact_rn, num, pct(st.exact_rn, num));
    std::printf("faithful (<1 ulp): %" PRIu64 " / %" PRIu64 " (%.6f %%)\n", st.faithful, num, pct(st.faithful, num));
    std::printf("overflow -> inf  : %" PRIu64 " / %" PRIu64 " correct\n", st.ovf_ok, st.ovf_total);
    std::printf("subnormal results: %" PRIu64 " / %" PRIu64 " correctly rounded\n", st.sub_rn, st.sub_total);
    std::printf("max error        : %.6Lf ulp at x = 0x%08" PRIx32 " (%.9g)\n", st.max_err, st.max_err_x,
                bits2f(st.max_err_x));
    const char* names[] = {"<= 0.5", "(0.5,0.6]", "(0.6,0.7]", "(0.7,0.8]", "(0.8,0.9]", "(0.9,1.0]",
                           "(1,2]", "> 2"};
    std::printf("error histogram  :\n");
    for (int i = 0; i < 8; ++i) std::printf("  %-10s %14" PRIu64 "\n", names[i], st.bins[i]);
    if (!st.bad.empty()) {
        std::printf("first non-faithful inputs:");
        for (uint32_t x : st.bad) std::printf(" 0x%08" PRIx32, x);
        std::printf("\n");
    }
    const bool ok = st.nan_bad == 0 && st.r_violations == 0 &&
                    (st.faithful == num || !model.cfg().subnormals);
    std::printf("RESULT           : %s\n", ok ? "PASS (faithful everywhere)" : "FAIL");
    return ok ? 0 : 1;
}

int cmd_selftest(const Model& model) {
    constexpr uint32_t REF = 0xFFFFFFFFu;   // expected = correctly rounded reference
    struct Case { uint32_t x, y; const char* what; };
    const Case cases[] = {
        {0x00000000u, 0x3F800000u, "+0 -> 1"},
        {0x80000000u, 0x3F800000u, "-0 -> 1"},
        {0x7F800000u, FP32_PINF,   "+inf -> +inf"},
        {0xFF800000u, 0x00000000u, "-inf -> +0"},
        {0x7FC00000u, FP32_QNAN,   "qNaN -> qNaN"},
        {0x7F800001u, FP32_QNAN,   "sNaN -> qNaN"},
        {0xFFC00001u, FP32_QNAN,   "-NaN -> qNaN"},
        {0x00000001u, 0x3F800000u, "+denorm -> 1"},
        {0x42B17218u, FP32_PINF,   "88.72284 -> +inf"},
        {0x42B17217u, REF,         "88.72283 -> top binade"},
        {0xC2CFF1B5u, REF,         "-103.97 -> min subnorm"},
        {0xC2CFF1B6u, REF,         "-103.97 -> +0"},
        {0xC2AEAC50u, REF,         "-87.3365 -> min normal"},
        {0x3F800000u, 0x402DF854u, "1 -> e"},
        {0xBF800000u, 0x3EBC5AB2u, "-1 -> 1/e"},
        {0x7F7FFFFFu, FP32_PINF,   "FLT_MAX -> +inf"},
        {0xFF7FFFFFu, 0x00000000u, "-FLT_MAX -> +0"},
    };
    int fails = 0;
    for (const auto& tc : cases) {
        const uint32_t y   = model.eval(tc.x);
        const uint32_t exp = tc.y == REF ? ref_exp_rn(tc.x) : tc.y;
        const bool     ok  = is_nan(exp) ? is_nan(y) : y == exp;
        if (!ok) ++fails;
        std::printf("%-4s %-24s x=0x%08" PRIx32 " y=0x%08" PRIx32 " exp=0x%08" PRIx32 "\n",
                    ok ? "ok" : "FAIL", tc.what, tc.x, y, exp);
    }
    // random sample against the reference: must be faithful
    std::mt19937 rng(1);
    Stats st;
    for (int i = 0; i < 2000000; ++i) accumulate(model, static_cast<uint32_t>(rng()), st);
    const uint64_t num = st.total - st.nan_in;
    std::printf("%-4s random sample: %" PRIu64 " faithful / %" PRIu64 ", R range errors %" PRIu64 "\n",
                st.faithful == num && st.r_violations == 0 ? "ok" : "FAIL", st.faithful, num, st.r_violations);
    if (st.faithful != num || st.r_violations) ++fails;
    std::printf("SELFTEST %s\n", fails ? "FAILED" : "PASSED");
    return fails ? 1 : 0;
}

// Test vectors for the RTL testbench: "<x hex> <y hex>" per line, y = model
int cmd_vectors(const Model& model, const std::string& file, long n, uint32_t seed) {
    std::vector<uint32_t> xs;
    auto around = [&](uint32_t c, int w) {
        for (int d = -w; d <= w; ++d) xs.push_back(c + d);
    };
    // directed corners
    for (uint32_t x : {0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu,
                       0x00800000u, 0x80800000u, 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
                       0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00000u, 0x7F800001u, 0x7FFFFFFFu})
        xs.push_back(x);
    const long double ln2 = logl(2.0L);
    around(f2bits(static_cast<float>(128 * ln2)), 64);    // overflow threshold
    around(f2bits(static_cast<float>(-126 * ln2)), 64);   // normal / subnormal boundary
    around(f2bits(static_cast<float>(-149 * ln2)), 64);   // smallest subnormal
    around(f2bits(static_cast<float>(-150 * ln2)), 64);   // underflow to zero
    around(0x33000000u, 32);   // 2^-25: e^x rounds to 1
    around(0xB2800000u, 32);   // -2^-26
    around(0x42FF0000u, 4);    // close to |x| = 128 (special-case boundary)
    around(0xC2FF0000u, 4);
    // k boundaries: x = (j + 1/2) * ln2 -> range reduction switches k
    for (int j = -151; j <= 128; ++j) {
        const uint32_t c = f2bits(static_cast<float>((j + 0.5L) * ln2));
        around(c, 3);
    }
    // random: uniform bit patterns + uniform over the interesting range
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> ur(-104.0f, 89.0f);
    for (long i = 0; i < n / 2; ++i) xs.push_back(static_cast<uint32_t>(rng()));
    for (long i = 0; i < n - n / 2; ++i) xs.push_back(f2bits(ur(rng)));

    FILE* f = std::fopen(file.c_str(), "w");
    if (!f) die("cannot open " + file);
    for (uint32_t x : xs) std::fprintf(f, "%08" PRIx32 " %08" PRIx32 "\n", x, model.eval(x));
    std::fclose(f);
    std::printf("wrote %zu vectors to %s\n", xs.size(), file.c_str());
    return 0;
}

int cmd_tables(const Model& model, const std::string& file) {
    FILE* f = std::fopen(file.c_str(), "w");
    if (!f) die("cannot open " + file);
    const Config& c = model.cfg();
    std::fprintf(f, "# %s\n", c.str().c_str());
    std::fprintf(f, "inv_ln2 %" PRIx64 "\nln2 %" PRIx64 "\n", model.inv_ln2_const(), model.ln2_const());
    std::fprintf(f, "# exp_table[%zu] (wf_t=%d)\n", model.exp_table().size(), c.wf_t);
    for (uint64_t v : model.exp_table()) std::fprintf(f, "%" PRIx64 "\n", v);
    std::fprintf(f, "# cube_table[%zu] (wf_r=%d)\n", model.cube_table().size(), c.wf_r);
    for (uint64_t v : model.cube_table()) std::fprintf(f, "%" PRIx64 "\n", v);
    std::fclose(f);
    std::printf("wrote tables to %s\n", file.c_str());
    return 0;
}

int bits_of(uint64_t v) {
    int n = 0;
    while (v) { ++n; v >>= 1; }
    return n;
}

// VHDL package: the single source of truth for the RTL widths / constants / ROMs
int cmd_vhdl(const Model& model, const std::string& file) {
    FILE* f = std::fopen(file.c_str(), "w");
    if (!f) die("cannot open " + file);
    const Config& c  = model.cfg();
    const int     tw = c.wf_t + 1;
    const int     cw = std::max(1, bits_of(*std::max_element(model.cube_table().begin(), model.cube_table().end())));

    std::fprintf(f, "-- -----------------------------------------------------------------------------\n");
    std::fprintf(f, "-- exp_fp32_pkg.vhd - GENERATED by verification/build/exp_model vhdl, DO NOT EDIT\n");
    std::fprintf(f, "--   regenerate: make -C verification vhdl [PARAMS=...]\n");
    std::fprintf(f, "--   config    : %s\n", c.str().c_str());
    std::fprintf(f, "-- -----------------------------------------------------------------------------\n");
    std::fprintf(f, "library ieee;\nuse ieee.std_logic_1164.all;\nuse ieee.numeric_std.all;\n\n");
    std::fprintf(f, "package exp_fp32_pkg is\n\n");
    std::fprintf(f, "    -- datapath widths (see verification/src/exp_fp32_model.hpp)\n");
    const std::pair<const char*, int> ints[] = {
        {"C_WIX", c.wix},           {"C_WFX", c.wfx},
        {"C_K_XFRAC", c.k_xfrac},   {"C_K_CFRAC", c.k_cfrac},
        {"C_WF_LN2", c.wf_ln2},     {"C_WF_R", c.wf_r},
        {"C_A_BITS", c.a_bits},     {"C_WF_T", c.wf_t},
        {"C_ZSQ_BITS", c.zsq_bits}, {"C_ZCUBE_BITS", c.zcube_bits},
        {"C_T_MUL_FRAC", c.t_mul_frac}, {"C_P_MUL_FRAC", c.p_mul_frac},
        {"C_WF_E", c.wf_e},
    };
    for (const auto& [name, v] : ints) std::fprintf(f, "    constant %-14s : natural := %d;\n", name, v);
    std::fprintf(f, "    constant %-14s : boolean := %s;\n\n", "C_SUBNORMALS", c.subnormals ? "true" : "false");

    std::fprintf(f, "    -- round(2^C_K_CFRAC / ln2), round(ln2 * 2^C_WF_LN2)\n");
    std::fprintf(f, "    constant C_INV_LN2   : natural := %" PRId64 ";\n", model.inv_ln2_const());
    std::fprintf(f, "    constant C_INV_LN2_W : natural := %d;\n", bits_of(model.inv_ln2_const()));
    std::fprintf(f, "    constant C_LN2       : unsigned(%d downto 0) := %dx\"%" PRIX64 "\";\n\n", c.wf_ln2 - 1,
                 c.wf_ln2, model.ln2_const());

    const auto& t = model.exp_table();
    std::fprintf(f, "    -- e^A, A = i * 2^-C_A_BITS (i = address as two's complement), C_WF_T fraction bits\n");
    std::fprintf(f, "    type t_exp_rom is array (0 to %zu) of std_logic_vector(%d downto 0);\n", t.size() - 1, tw - 1);
    std::fprintf(f, "    constant C_EXP_ROM : t_exp_rom := (\n");
    for (size_t i = 0; i < t.size(); ++i)
        std::fprintf(f, "%s%dx\"%0*" PRIX64 "\"%s", i % 6 == 0 ? "        " : " ", tw, (tw + 3) / 4, t[i],
                     i + 1 == t.size() ? "\n" : (i % 6 == 5 ? ",\n" : ","));
    std::fprintf(f, "    );\n\n");

    const auto& ct = model.cube_table();
    std::fprintf(f, "    -- Z^3/6 at the segment midpoints, C_WF_R fraction bits\n");
    std::fprintf(f, "    constant C_CUBE_W : natural := %d;\n", cw);
    std::fprintf(f, "    type t_cube_rom is array (0 to %zu) of natural range 0 to %d;\n", ct.size() - 1, (1 << cw) - 1);
    std::fprintf(f, "    constant C_CUBE_ROM : t_cube_rom := (\n");
    for (size_t i = 0; i < ct.size(); ++i)
        std::fprintf(f, "%s%3" PRIu64 "%s", i % 16 == 0 ? "        " : " ", ct[i],
                     i + 1 == ct.size() ? "\n" : (i % 16 == 15 ? ",\n" : ","));
    std::fprintf(f, "    );\n\nend package exp_fp32_pkg;\n");
    std::fclose(f);
    std::printf("wrote VHDL package to %s\n", file.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const Args a = parse(argc, argv);
    Model      model;
    try {
        model = Model(make_config(a));
    } catch (const std::exception& e) {
        die(e.what());
    }

    if (a.cmd == "selftest") return cmd_selftest(model);
    if (a.cmd == "exhaustive") {
        const long hw = static_cast<long>(std::max(1u, std::thread::hardware_concurrency()));
        return cmd_exhaustive(model, static_cast<unsigned>(opt_long(a, "threads", hw)));
    }
    if (a.cmd == "vectors") {
        if (a.pos.size() != 1) die("usage: exp_model vectors <file> [--n=N] [--seed=S]");
        return cmd_vectors(model, a.pos[0], opt_long(a, "n", 100000), static_cast<uint32_t>(opt_long(a, "seed", 1)));
    }
    if (a.cmd == "eval") {
        if (a.pos.empty()) die("usage: exp_model eval <x> [<x> ...]");
        for (const auto& s : a.pos) { print_trace(model, parse_x(s)); std::printf("\n"); }
        return 0;
    }
    if (a.cmd == "tables") {
        if (a.pos.size() != 1) die("usage: exp_model tables <file>");
        return cmd_tables(model, a.pos[0]);
    }
    if (a.cmd == "vhdl") {
        if (a.pos.size() != 1) die("usage: exp_model vhdl <file>");
        return cmd_vhdl(model, a.pos[0]);
    }
    die("unknown command '" + a.cmd + "'");
}
