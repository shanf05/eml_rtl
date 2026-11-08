// -----------------------------------------------------------------------------
// master_cli.cpp - bit-accurate model of the EML master formula (rtl/eml_master.vhd)
//
//   fp32_model master cfg "<EML expr>"      [--depth=D] [--vars=NV]   expression -> config hex
//   fp32_model master eval <cfg hex> <v1> [<v2> ..] [--depth --vars --phase --domain]
//   fp32_model master vectors <file>        [--depth --vars --phase --domain --n --seed --cfg=HEX]
//                                           (--cfg: one fixed config for all vectors = inference)
//
// Master formula of depth D ([P1] Sec. 4.3, snapped weights): a full binary tree of
// N = 2^D - 1 EML nodes in heap order (node i has children 2i, 2i+1, root = 1).
// Every node input selects one of
//     code 0          : constant 1
//     code 1 .. NV    : variable code-1 (x, y, z, ...)
//     code NV+1       : output f of the child node (not available for bottom nodes)
//     other codes     : constant 1
// Input q = 2*(i-1) + j (j = 0 left / exp side, j = 1 right / ln side) uses config
// bits [q*SELW + SELW-1 : q*SELW], SELW = ceil(log2(NV + 2)).
// Vector line: "<cfg hex> <v1 hex> .. <vNV hex> <z hex> <zp hex>"
// -----------------------------------------------------------------------------
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

uint32_t parse_x(const std::string& s) {
    if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0)
        return static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 16));
    return f2bits(std::strtof(s.c_str(), nullptr));
}

constexpr uint32_t FP_ONE = 0x3F800000u;

// configuration bits of the master formula (arbitrary width)
struct Master {
    int depth, nv, selw, nodes, cfgw;
    std::vector<uint8_t> sel;   // one select code per input q

    Master(int d, int v) : depth(d), nv(v) {
        selw = 1;
        while ((1 << selw) < nv + 2) ++selw;
        nodes = (1 << depth) - 1;
        cfgw  = 2 * nodes * selw;
        sel.assign(2 * nodes, 0);
    }

    bool bottom(int i) const { return i >= (1 << (depth - 1)); }
    int  code_f() const { return nv + 1; }

    std::string hex() const {   // MSB first, cfgw rounded up to whole hex digits
        std::vector<int> bits(((cfgw + 3) / 4) * 4, 0);
        for (int q = 0; q < 2 * nodes; ++q)
            for (int b = 0; b < selw; ++b) bits[q * selw + b] = (sel[q] >> b) & 1;
        std::string s;
        for (int d = static_cast<int>(bits.size()) / 4 - 1; d >= 0; --d)
            s += "0123456789ABCDEF"[bits[4 * d] | bits[4 * d + 1] << 1 | bits[4 * d + 2] << 2 | bits[4 * d + 3] << 3];
        return s;
    }

    void from_hex(const std::string& h) {
        std::vector<int> bits;
        for (auto it = h.rbegin(); it != h.rend(); ++it) {
            const int v = std::isdigit(static_cast<unsigned char>(*it)) ? *it - '0' : (std::toupper(*it) - 'A' + 10);
            for (int b = 0; b < 4; ++b) bits.push_back((v >> b) & 1);
        }
        for (int q = 0; q < 2 * nodes; ++q) {
            sel[q] = 0;
            for (int b = 0; b < selw; ++b)
                if (q * selw + b < static_cast<int>(bits.size())) sel[q] |= bits[q * selw + b] << b;
        }
    }

    // map an EML expression onto the master tree (root = node 1)
    void assign(const emltree::Node& n, int i) {
        for (int j = 0; j < 2; ++j) {
            const emltree::Node& c = j == 0 ? *n.l : *n.r;
            uint8_t&             s = sel[2 * (i - 1) + j];
            if (c.kind == 'E') {
                if (bottom(i)) die("expression deeper than the master formula (depth " + std::to_string(depth) + ")");
                s = static_cast<uint8_t>(code_f());
                assign(c, 2 * i + j);
            } else {
                const int v = emltree::var_index(c.kind);
                if (v >= nv) die(std::string("variable '") + c.kind + "' exceeds --vars");
                s = static_cast<uint8_t>(v + 1);   // constant 1 -> code 0
            }
        }
    }

    // bit-accurate evaluation (= every node of rtl/eml_master.vhd)
    fp32bin::PhaseVal eval(int i, const std::vector<uint32_t>& vars, const fp32bin::EmlModel& m, bool phase) const {
        fp32bin::PhaseVal in[2];
        for (int j = 0; j < 2; ++j) {
            const int code = sel[2 * (i - 1) + j];
            if (code >= 1 && code <= nv) in[j] = {vars[code - 1], false};
            else if (code == code_f() && !bottom(i)) in[j] = eval(2 * i + j, vars, m, phase);
            else in[j] = {FP_ONE, false};
        }
        if (phase) return m.eval_phase(in[0], in[1]);
        return {m.eval(in[0].v, in[1].v), false};
    }
};

std::string read_expr(const std::string& arg) {
    const auto i = arg.find("EML");
    return i == std::string::npos ? arg : arg.substr(i);
}

}  // namespace

int run_master(const std::vector<std::string>& pos, const Opts& opt) {
    if (pos.empty()) die("usage: fp32_model master cfg|eval|vectors ...");
    const std::string sub   = pos[0];
    const int         depth = static_cast<int>(opt_long(opt, "depth", 4));
    const int         nv    = static_cast<int>(opt_long(opt, "vars", 2));
    const bool        phase = opt_long(opt, "phase", 1) != 0;   // default = RTL default (G_PHASE = true)
    if (depth < 1 || depth > 8 || nv < 1 || nv > 6) die("--depth must be 1..8, --vars 1..6");

    expfp32::Config ce;
    lnfp32::Config  cl;
    for (const auto& [k, v] : opt) {
        if (k == "depth" || k == "vars" || k == "phase" || k == "n" || k == "seed" || k == "func" || k == "cfg") continue;
        if (!ce.set(k, std::strtol(v.c_str(), nullptr, 0)) && !cl.set(k, std::strtol(v.c_str(), nullptr, 0)))
            die("unknown option --" + k);
    }
    const fp32bin::EmlModel m(ce, cl);
    Master                  ms(depth, nv);

    if (sub == "cfg") {
        if (pos.size() != 2) die("usage: fp32_model master cfg \"<EML expr>\"");
        const std::string expr = read_expr(pos[1]);
        emltree::Parser   ps(expr);
        try {
            const auto root = ps.parse();
            if (root->kind != 'E') die("the root must be an EML node");
            ms.assign(*root, 1);
            std::printf("%s\n", ms.hex().c_str());
            std::fprintf(stderr, "depth %d tree (%zu nodes) -> %d config bits, master depth %d, %d vars\n",
                         emltree::depth(*root), ps.nodes, ms.cfgw, depth, nv);
        } catch (const std::exception& e) {
            die(e.what());
        }
        return 0;
    }

    if (sub == "eval") {
        if (static_cast<int>(pos.size()) != 2 + nv) die("usage: fp32_model master eval <cfg hex> <v1> .. <vNV>");
        ms.from_hex(pos[1]);
        std::vector<uint32_t> vars;
        for (int k = 0; k < nv; ++k) vars.push_back(parse_x(pos[2 + k]));
        const fp32bin::PhaseVal z = ms.eval(1, vars, m, phase);
        std::printf("z = %08" PRIx32 " (%.9g)%s\n", z.v, bits2f(z.v), z.p ? "  + i*pi" : "");
        return 0;
    }

    if (sub == "vectors") {
        if (pos.size() != 2) die("usage: fp32_model master vectors <file>");
        const long   n = opt_long(opt, "n", 20000);
        std::mt19937 rng(static_cast<uint32_t>(opt_long(opt, "seed", 1)));
        FILE*        f = std::fopen(pos[1].c_str(), "w");
        if (!f) die("cannot open " + pos[1]);

        // known formulas (depth <= master depth) + random trees, random inputs
        const char* known[] = {
            "EML[x,1]",                                   // exp(x)
            "EML[1,1]",                                   // e
            "EML[1,EML[EML[1,x],1]]",                     // ln(x)
            "EML[1,EML[EML[1,1],1]]",                     // 0
            "EML[EML[1,EML[EML[1,x],1]],EML[y,1]]",       // x - y (shortest form, [P1] Table 4)
            "EML[EML[1,EML[EML[1,y],1]],EML[x,1]]",       // y - x
        };
        std::vector<Master> cfgs;
        for (const char* e : known) {
            Master          k(depth, nv);
            const std::string s(e);
            emltree::Parser ps(s);
            const auto      root = ps.parse();
            if (emltree::depth(*root) > depth || (nv < 2 && s.find('y') != std::string::npos)) continue;
            k.assign(*root, 1);
            cfgs.push_back(k);
        }
        std::uniform_real_distribution<float> ur(-4.0f, 4.0f);
        const uint32_t specials[] = {0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u,
                                     0xFF800000u, 0x7FC00000u, 0x00000001u, 0x7F7FFFFFu, 0x402DF854u};
        long written = 0;
        for (long t = 0; t < n; ++t) {
            Master c(depth, nv);
            if (opt.count("cfg")) {
                c.from_hex(opt.at("cfg"));
            } else if (t % 4 == 0 && !cfgs.empty()) {
                c = cfgs[(t / 4) % cfgs.size()];
            } else {   // random tree: child with p = 1/2, else uniform over {1, vars} (+ invalid codes)
                for (int q = 0; q < 2 * ms.nodes; ++q) {
                    const uint32_t r = rng();
                    c.sel[q] = (r & 1) ? static_cast<uint8_t>(ms.code_f()) : static_cast<uint8_t>((r >> 1) % (1u << ms.selw));
                }
            }
            std::vector<uint32_t> vars;
            for (int k = 0; k < nv; ++k) {
                const uint32_t r = rng();
                vars.push_back(r % 16 == 0 ? specials[(r >> 4) % 10] : (r % 16 == 1 ? static_cast<uint32_t>(rng()) : f2bits(ur(rng))));
            }
            const fp32bin::PhaseVal z = c.eval(1, vars, m, phase);
            std::fprintf(f, "%s", c.hex().c_str());
            for (uint32_t v : vars) std::fprintf(f, " %08" PRIx32, v);
            std::fprintf(f, " %08" PRIx32 " %x\n", z.v, z.p ? 1 : 0);
            ++written;
        }
        std::fclose(f);
        std::printf("wrote %ld master-formula vectors (depth %d, %d vars, %d config bits, phase %d) to %s\n", written, depth,
                    nv, ms.cfgw, phase ? 1 : 0, pos[1].c_str());
        return 0;
    }
    die("unknown master sub-command '" + sub + "'");
}
