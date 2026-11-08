// -----------------------------------------------------------------------------
// search_cli.cpp - bit-accurate model of rtl/eml_search.vhd (symbolic-regression engine)
//
//   fp32_model search gen <dir> [--target=sub|add|mul|div|logx|expx] [--n=N] [--ncfg=C]
//                               [--range=lo:hi] [--tol=T] [--strict=0|1] [--seed=S]
//       writes <dir>/data.txt     "x y t"            (N samples, t = target in float)
//              <dir>/cfgs.txt     "<cfg hex>"        (C candidates: true tree, mutations, random)
//              <dir>/expected.txt "hits qsum"        (per candidate) + "best idx qsum hits"
//              <dir>/params.txt   "N C tol strict"
//   fp32_model search eval <data> <cfgs> [--tol=T] [--strict=0|1]   prints the results
//
// Per sample (z = eml_master(cfg, x, y), zp = phase, all checks on bit patterns):
//   invalid = strict & zp                      (strict: a complex result never matches)
//   exact   = (z == t) & !invalid
//   d       = |fp32_sub(z, t)|,  d_ok = d finite & !invalid
//   q       = exact ? 24 : d_ok ? clamp(e(t) - e(d), 0, 24) : 0      (e = biased exponent)
//   thr     = |t| > tol<<23 ? |t| - (tol<<23) : 0                    (= |t| * 2^-tol)
//   hit     = exact | (d_ok & d <= thr)
// Per candidate: hits = sum(hit), qsum = sum(q). Best: largest qsum, then largest hits,
// first index wins ties.
// -----------------------------------------------------------------------------
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "eml_tree.hpp"
#include "fp32_binary_models.hpp"

using expfp32::bits2f;
using expfp32::f2bits;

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

constexpr int DEPTH = 4, NV = 2, SELW = 2, NODES = 15, NIN = 30;
constexpr uint32_t FP_ONE = 0x3F800000u;

using Cfg = uint64_t;   // 60 bits, input q at bits [2q+1 : 2q]

int  sel(Cfg c, int q) { return static_cast<int>((c >> (SELW * q)) & 3u); }
void set_sel(Cfg& c, int q, int v) { c = (c & ~(Cfg(3) << (SELW * q))) | (Cfg(v & 3) << (SELW * q)); }

fp32bin::PhaseVal eval_node(Cfg c, int i, uint32_t x, uint32_t y, const fp32bin::EmlModel& m) {
    fp32bin::PhaseVal in[2];
    for (int j = 0; j < 2; ++j) {
        const int code = sel(c, 2 * (i - 1) + j);
        if (code == 1) in[j] = {x, false};
        else if (code == 2) in[j] = {y, false};
        else if (code == 3 && i < 8) in[j] = eval_node(c, 2 * i + j, x, y, m);
        else in[j] = {FP_ONE, false};
    }
    return m.eval_phase(in[0], in[1]);   // eml_search uses eml_master with G_PHASE = true
}

struct Sample { uint32_t x, y, t; };
struct Result { uint32_t hits, qsum; };

void score(uint32_t z, bool zp, uint32_t t, int tol, bool strict, uint32_t& hit, uint32_t& q) {
    const bool     invalid = strict && zp;
    const bool     exact   = z == t && !invalid;
    const uint32_t d       = fp32bin::sub(z, t) & 0x7FFFFFFFu;
    const bool     d_ok    = ((d >> 23) & 0xFF) != 0xFF && !invalid;
    const int      et = (t >> 23) & 0xFF, ed = (d >> 23) & 0xFF;
    const uint32_t ta  = t & 0x7FFFFFFFu;
    const uint32_t sh  = static_cast<uint32_t>(tol) << 23;
    const uint32_t thr = ta > sh ? ta - sh : 0;
    q   = exact ? 24 : d_ok ? static_cast<uint32_t>(std::min(24, std::max(0, et - ed))) : 0;
    hit = (exact || (d_ok && d <= thr)) ? 1 : 0;
}

std::vector<Result> run(const std::vector<Sample>& data, const std::vector<Cfg>& cfgs, int tol, bool strict,
                        const fp32bin::EmlModel& m, int& best, std::vector<uint32_t>* first_z = nullptr) {
    std::vector<Result> res;
    best = -1;
    for (size_t ci = 0; ci < cfgs.size(); ++ci) {
        Result r{0, 0};
        for (size_t s = 0; s < data.size(); ++s) {
            const fp32bin::PhaseVal z = eval_node(cfgs[ci], 1, data[s].x, data[s].y, m);
            uint32_t hit, q;
            score(z.v, z.p, data[s].t, tol, strict, hit, q);
            r.hits += hit;
            r.qsum += q;
            if (first_z && ci == 0) first_z->push_back(z.v);
        }
        res.push_back(r);
        if (best < 0 || r.qsum > res[best].qsum || (r.qsum == res[best].qsum && r.hits > res[best].hits))
            best = static_cast<int>(ci);
    }
    return res;
}

Cfg cfg_from_expr(const std::string& e) {
    emltree::Parser ps(e);
    const auto      root = ps.parse();
    Cfg             c    = 0;
    struct Rec {
        static void go(const emltree::Node& n, int i, Cfg& c) {
            for (int j = 0; j < 2; ++j) {
                const emltree::Node& ch = j == 0 ? *n.l : *n.r;
                const int            q  = 2 * (i - 1) + j;
                if (ch.kind == 'E') {
                    if (i >= 8) throw std::runtime_error("tree deeper than 4");
                    set_sel(c, q, 3);
                    go(ch, 2 * i + j, c);
                } else {
                    set_sel(c, q, emltree::var_index(ch.kind) + 1);
                }
            }
        }
    };
    Rec::go(*root, 1, c);
    return c;
}

}  // namespace

int run_search(const std::vector<std::string>& pos, const Opts& opt) {
    if (pos.empty()) die("usage: fp32_model search gen <dir> | eval <data> <cfgs>");
    expfp32::Config ce;
    lnfp32::Config  cl;
    const fp32bin::EmlModel m(ce, cl);
    const int  tol    = static_cast<int>(opt_long(opt, "tol", 16));
    const bool strict = opt_long(opt, "strict", 0) != 0;
    if (tol < 0 || tol > 31) die("--tol must be 0..31");

    if (pos[0] == "gen") {
        if (pos.size() != 2) die("usage: fp32_model search gen <dir>");
        const std::string dir    = pos[1];
        const std::string target = opt.count("target") ? opt.at("target") : "sub";
        const long        n      = opt_long(opt, "n", 1024);
        const long        ncfg   = opt_long(opt, "ncfg", 256);
        float             lo = 0.25f, hi = 4.0f;
        if (opt.count("range") && std::sscanf(opt.at("range").c_str(), "%f:%f", &lo, &hi) != 2) die("bad --range");
        if (n < 1 || n > 4096 || ncfg < 1 || ncfg > 4096) die("--n and --ncfg must be 1..4096");
        std::mt19937 rng(static_cast<uint32_t>(opt_long(opt, "seed", 1)));

        // target formulas: shortest known EML forms ([P1] Table 4 / Fig. 2) where available
        const std::map<std::string, std::string> trees = {
            {"sub", "EML[EML[1,EML[EML[1,x],1]],EML[y,1]]"},   // x - y
            {"logx", "EML[1,EML[EML[1,x],1]]"},                // ln x
            {"expx", "EML[x,1]"},                              // e^x
        };
        std::uniform_real_distribution<float> ur(lo, hi);
        std::vector<Sample> data;
        for (long i = 0; i < n; ++i) {
            const float x = ur(rng), y = ur(rng);
            long double t;
            if (target == "sub") t = static_cast<long double>(x) - y;
            else if (target == "add") t = static_cast<long double>(x) + y;
            else if (target == "mul") t = static_cast<long double>(x) * y;
            else if (target == "div") t = static_cast<long double>(x) / y;
            else if (target == "logx") t = logl(x);
            else if (target == "expx") t = expl(x);
            else die("unknown --target " + target);
            data.push_back({f2bits(x), f2bits(y), f2bits(static_cast<float>(t))});
        }

        // candidates: true tree (if known) at a random index, its single-field mutations, random trees
        std::vector<Cfg> cfgs;
        const bool       known = trees.count(target) != 0;
        const Cfg        truth = known ? cfg_from_expr(trees.at(target)) : 0;
        for (long i = 0; i < ncfg; ++i) {
            Cfg c = 0;
            if (known && i % 3 == 1) {           // mutation of the true tree
                c = truth;
                set_sel(c, static_cast<int>(rng() % NIN), static_cast<int>(rng() % 4));
            } else {                             // random tree, child with p = 1/2
                for (int q = 0; q < NIN; ++q) set_sel(c, q, (rng() & 1) ? 3 : static_cast<int>(rng() % 3));
            }
            cfgs.push_back(c);
        }
        const long truth_idx = known ? static_cast<long>(rng() % ncfg) : -1;
        if (known) cfgs[truth_idx] = truth;

        int        best;
        const auto res = run(data, cfgs, tol, strict, m, best);

        auto open = [&](const std::string& name) {
            FILE* f = std::fopen((dir + "/" + name).c_str(), "w");
            if (!f) die("cannot open " + dir + "/" + name);
            return f;
        };
        FILE* f = open("data.txt");
        for (const auto& s : data) std::fprintf(f, "%08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n", s.x, s.y, s.t);
        std::fclose(f);
        f = open("cfgs.txt");
        for (Cfg c : cfgs) std::fprintf(f, "%016" PRIX64 "\n", c);
        std::fclose(f);
        f = open("expected.txt");
        for (const auto& r : res) std::fprintf(f, "%08" PRIx32 " %08" PRIx32 "\n", r.hits, r.qsum);
        std::fprintf(f, "%08x %08" PRIx32 " %08" PRIx32 "\n", best, res[best].qsum, res[best].hits);
        std::fclose(f);
        f = open("params.txt");
        std::fprintf(f, "%ld %ld %d %d\n", n, ncfg, tol, strict ? 1 : 0);
        std::fclose(f);
        std::printf("target %s, %ld samples in [%g, %g], %ld candidates (true tree at %ld), tol 2^-%d\n", target.c_str(),
                    n, lo, hi, ncfg, truth_idx, tol);
        std::printf("best candidate %d: hits %u / %ld, qsum %u (%.2f bits/sample)%s\n", best, res[best].hits, n,
                    res[best].qsum, static_cast<double>(res[best].qsum) / n,
                    best == truth_idx ? "  = the true tree"
                    : (known && res[best].qsum == res[truth_idx].qsum && res[best].hits == res[truth_idx].hits)
                        ? "  (ties with the true tree: equivalent mutation of an unused input)" : "");
        return 0;
    }

    if (pos[0] == "eval") {
        if (pos.size() != 3) die("usage: fp32_model search eval <data> <cfgs>");
        std::vector<Sample> data;
        std::vector<Cfg>    cfgs;
        std::ifstream       fd(pos[1]), fc(pos[2]);
        std::string         a, b, c;
        while (fd >> a >> b >> c)
            data.push_back({static_cast<uint32_t>(std::stoul(a, nullptr, 16)), static_cast<uint32_t>(std::stoul(b, nullptr, 16)),
                            static_cast<uint32_t>(std::stoul(c, nullptr, 16))});
        while (fc >> a) cfgs.push_back(std::stoull(a, nullptr, 16));
        int        best;
        const auto res = run(data, cfgs, tol, strict, m, best);
        for (size_t i = 0; i < res.size(); ++i) std::printf("%4zu  hits %5u  qsum %7u\n", i, res[i].hits, res[i].qsum);
        std::printf("best %d\n", best);
        return 0;
    }
    die("unknown search sub-command '" + pos[0] + "'");
}
