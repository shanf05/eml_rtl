# eml_rtl

Exploring the capabilities of the EML (exponent minus log) function in the area of hardware design.

`eml(x, y) = exp(x) - ln(y)` is a single binary operator from which all elementary functions can be
built [P1]: constants, `+ - * /`, powers, logarithms and trigonometric functions all become binary
trees of identical EML nodes. This repository contains what is, as far as we know, a first FPGA
implementation of EML: FP32-accurate `exp` / `ln` / subtract cells, a complete EML node, a depth-4
tree of 15 nodes that evaluates a **different formula every clock cycle**, and an on-chip symbolic
regression engine that searches for formulas on a ZedBoard (Zynq-7020).

## Highlights

| | |
|---|---|
| **On-board symbolic regression** | finds `x - y` = `EML[EML[1,EML[EML[1,x],1]],EML[y,1]]` from 1024 data points; 9 of 9 seeds, in as little as 70 ms |
| **Throughput (ZedBoard)** | 142.9 M formula evaluations/s = **2.14 G EML operations/s** (15 nodes, 1 tree / clock) |
| **Search throughput** | 131 M candidate-sample evaluations/s including all ARM-side work (92 % of the engine peak) |
| **Accuracy** | `exp` and `ln` < 0.51 ulp, 100 % faithful, verified **exhaustively over all 2^32 inputs** |
| **Bit-exact** | every RTL block matches a bit-accurate C++ model, in simulation and on the board |
| **Resources (full engine)** | 27.9k LUT (52 %), 105 DSP (48 %), 61 BRAM tiles (44 %) of an xc7z020-1; ~2.35 W (Vivado estimate) |

## Architecture

```
            x ─┐                             ┌─────────────── eml_node (31 cycles) ───────────────┐
            y ─┤   per-input 4:1 mux         │  exp_fp32 (22) ──┐                                 │
  config ──────┤   {1, x, y, child}  ──────► │                  ├─► fp32_sub (7, no in-reg) ──► z │
  (60 bit)     │                             │  ln_fp32  (24) ──┘   + phase bit for ln(<0)       │
               │                             └────────────────────────────────────────────────────┘
               ▼
   eml_master: 15 nodes in a full binary tree of depth 4 (8 + 4 + 2 + 1), 124 cycles latency,
               config travels with the data -> a new tree every clock
               ▼
   eml_search: dataset (x, y, t) and candidate configs in BRAM; per candidate it accumulates
               hits and "correct bits" over all samples and tracks the best candidate (137 cycles latency)
               ▼
   Zynq PS (ARM): AXI-Lite; loads data, proposes candidates (random + mutations), reads scores
```

| Block | File | Latency | Notes |
|---|---|---|---|
| `exp(x)` FP32 | `rtl/exp_fp32.vhd` | 22 | table-based range reduction (FloPoCo style), 1 RAMB18, 4 DSP |
| `ln(y)` FP32 | `rtl/ln_fp32.vhd` | 24 | 2 multiplicative reduction steps + short polynomial, 2 RAMB36, 3 DSP; domain modes IEEE / ABS / CLAMP |
| FP32 subtract | `rtl/fp32_sub.vhd` | 8 | IEEE RNE, subnormals, 0 DSP |
| EML node | `rtl/eml_node.vhd` | 31 | exp and ln in parallel, delay-balanced; optional phase bit (below) |
| EML tree | `rtl/eml_master.vhd` | 124 | generic depth / number of variables; leaves are multiplexers (snapped weights, no multipliers) |
| Search engine | `rtl/eml_search.vhd` | 137 | up to 4096 samples x 4096 candidates per batch, AXI-Lite |
| Streaming variant | `rtl/eml_axi.vhd` | | AXI-Stream + AXI DMA for inference on streamed data (built, not yet tested end to end) |

**Phase bit instead of complex arithmetic.** General EML formulas need complex numbers, because
`ln` of a negative number is `ln|v| + i*pi`. With real inputs that is the *only* way an imaginary part
appears, and `exp(a + i*pi) = -e^a` makes it real again. Each value therefore carries a single flag bit
("plus i*pi"); this is exact principal-branch complex EML as long as no flagged value reaches an `ln`
input, and it costs 11 LUTs and 4 flip-flops per node. It lifts e.g. `x + y` from 50 % to 100 % of inputs
and `sqrt` from 0 % to 94-97 %. A full complex node (~3-4x the hardware) is only needed for formulas
that take `ln` of a complex value (constructions of `pi`, `i`, `sin`).

## Accuracy

Exhaustive tests over all 2^32 FP32 inputs, against x87 `long double` references rounded once to float:

| Function | Faithful (< 1 ulp) | Correctly rounded | Max error |
|---|---|---|---|
| `exp(x)` | 100 % | 99.976 % | 0.505 ulp |
| `ln(y)` | 100 % | 99.99998 % (455 inputs misrounded) | 0.501 ulp |

The subtractor is exact IEEE (round to nearest even, subnormals supported). A complete EML node
rounds three times (exp, ln, subtract): the error relative to the larger operand is always below 2 ulp,
but where `exp(x) ≈ ln(y)` the result cancels and the *relative* error grows without bound. That is
inherent to an unfused EML and would be solved by a fused EML node with a single final rounding.
(20M random inputs: 97.1 % faithful, 82.8 % correctly rounded.)

## First results on the ZedBoard (2026-11)

Setup: ZedBoard (xc7z020clg484-1), bitstream loaded at run time from the board's Linux, PL clock
142.857 MHz (the build is timed for 150 MHz; see below).

**Bit-exact smoke test.** 4 samples of `t = x - y`, 2 candidate trees: hits, quality sums and the best
index are identical to the C++ model. The measured engine latency is 137 cycles, as designed.

**Symbolic regression run.** Target `t = x - y` on 1024 random points in [0.25, 4), 4096 candidate trees
per batch, a hit is a relative error of at most 2^-16. The ARM starts with random trees and then mutates
the best tree found so far.

| Seed | Batches | Best hits / 1024 | Correct bits / sample | Tree found |
|---|---|---|---|---|
| 12345 | 2 | 1024 | 22.96 | `EML[EML[1,EML[EML[1,x],1]],EML[y,1]]` |
| 6 | 3 | 1024 | 23.00 | same |
| 4 | 16 | 1024 | 22.99 | same |
| 1, 2, 3, 5, 7, 8 | 32 (limit) | 1017-1023 | 22.90-22.95 | same |

All seeds found the 5-node `x - y` tree known from [P1]. The first random batch scores only ~1-4 correct
bits per sample, and mutation reaches the exact formula within a few batches (one batch = 4.2 M
evaluations, ~32 ms). The runs that end below 1024/1024 had already found the correct tree. The few
misses are most likely samples with `x ≈ y`, where computing `x - y` through `exp` and `ln` in FP32 cannot
reach 2^-16 *relative* accuracy; the stop criterion should not require 100 % of samples.

**Throughput**

| | Formula evaluations/s | EML operations/s |
|---|---|---|
| FPGA engine, 142.857 MHz (measured cycle count, clock checked against the ARM global timer) | 142.9 M | 2.14 G |
| Full search loop on the board, including the ARM writing candidates | 131 M | 1.97 G |
| Host PC, 1 core, float `expf`/`logf`, full 15-node tree | 17 M | 0.26 G |
| Host PC, 10 cores | 116 M | 1.74 G |

At ~2.35 W the FPGA beats a 10-core desktop CPU on this workload. Caveats: the CPU numbers evaluate all
15 nodes (a snapped tree uses fewer, `x - y` only 5); no GPU comparison yet.

**Timing.** The design closes at 150 MHz on the slowest speed grade (WNS +0.463 ns; worst path inside
an `ln` cell, so the limit is ~162 MHz). Under the 2012 demo Linux the IO PLL runs at 1000 MHz, so the
loader picks 1000 / 7 = 142.857 MHz. A boot image built from this project's `.xsa` runs at exactly 150 MHz
(IO PLL 1200 MHz).

## Repository layout

```
rtl/            VHDL-2008 sources (exp, ln, sub, node, master, search, AXI wrappers + VHDL-93 BD shells)
verification/   bit-accurate C++ model (fp32_model), GHDL testbenches, exhaustive / accuracy runs
scripts/        Vivado batch flows (single module, Zynq block design)
sw/             ARM software: search demo (bare metal or Linux), stream demo, bitstream loader script
submodules/     reference EML package of the operator's author (compiler, trainers)
```

## Getting started

Requirements: Vivado 2025.x (Windows, driven from WSL), GHDL, g++, `gcc-arm-linux-gnueabihf` for the
Linux ARM tools.

```bash
make -C verification help                  # model, exhaustive tests, simulations
make -C verification sim-all               # full RTL regression vs. the C++ model (GHDL)
make implement TOP=eml_node                # out-of-context Vivado run of a single block
make zynq ZYNQ_DESIGN=search               # Zynq system with the search engine (150 MHz)
make bitbin                                # .bit -> .bit.bin for /dev/xdevcfg
make -C sw                                 # static Linux build of sw/eml_search_demo.c
```

On the board (Linux with `/dev/xdevcfg` and `devmem`, e.g. the ZedBoard demo image; note that the demo
device tree must not bind drivers to PL addresses that the new bitstream no longer provides):

```bash
sh eml_load.sh eml_zynq.bit.bin            # sets the PL clock, loads, runs a bit-exact smoke test
./eml_search_demo [seed [batches]]         # symbolic regression of t = x - y
```

## Status and next steps

- [x] FP32 `exp`, `ln`, subtract, EML node, depth-4 tree: bit-exact, timing closed
- [x] On-chip search engine on the ZedBoard: bit-exact, formulas found, 142.857 MHz
- [ ] Harder targets (`x + y`, `x * y`, `ln x`, ... are already in the dataset generator)
- [ ] Smarter search strategy and stop criterion
- [ ] AXI-Stream / DMA variant on hardware; ZedBoard board file for a verified DDR configuration
- [ ] Fused EML node (single rounding), full complex node, deeper trees

## References

- [P1] A. Odrzywolek, "All elementary functions from a single operator", arXiv:2603.21852, 2026.
- [P2] Ipek, "Hardware-Efficient Neuro-Symbolic Networks with the Exp-Minus-Log Operator",
  arXiv:2604.13871, 2026.
- [P3] Jiang, Vaicaitis, Dooley, Leeser, "Efficient Neural Networks on the Edge with FPGAs by Optimizing
  an Adaptive Activation Function", Sensors 24(6) 1829, 2024.
- F. de Dinechin, B. Pasca, "Floating-point exponential functions for DSP-enabled FPGAs", FPT 2010.

---

Severin Hanf - 06.11.2026
