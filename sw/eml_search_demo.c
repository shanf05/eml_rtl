/* -----------------------------------------------------------------------------
 * eml_search_demo.c - symbolic regression with eml_search (bare metal or Linux)
 *
 * Hardware: make zynq ZYNQ_DESIGN=search. The ARM only generates candidates; the FPGA
 * evaluates every candidate on the whole dataset (1 sample / clock, FCLK0 150 MHz) and returns
 * per-candidate scores plus the best one. Search strategy (simple, replace at will):
 * random batch first, then batches of mutations of the best tree so far.
 * Target here: t = x - y on random points (expected: the 5-node EML form of [P1]).
 *
 * Bare metal (Vitis standalone): add this file + eml_regs.h to an empty application.
 * Linux (e.g. the ZedBoard demo image, bitstream loaded with eml_load.sh):
 *   make -C sw            -> sw/build/eml_search_demo (static, arm-linux-gnueabihf)
 *   ./eml_search_demo [seed [batches]]     (needs /dev/mem, i.e. root)
 * ---------------------------------------------------------------------------*/
#include <stdint.h>
#include <string.h>

#ifdef __linux__
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#define EML_REGS_CUSTOM_ACCESS
static volatile uint32_t *ems_regs;   /* EMS_BASE mapped via /dev/mem */
static inline void     reg_wr(uint32_t base, uint32_t off, uint32_t v) { (void)base; ems_regs[off / 4] = v; }
static inline uint32_t reg_rd(uint32_t base, uint32_t off) { (void)base; return ems_regs[off / 4]; }
#define xil_printf printf
/* Wall time from the Cortex-A9 global timer (CPU clock / 2), not clock_gettime(): the 2012 demo
 * kernel assumes ~20 % faster PS clocks than its FSBL sets, so Linux time runs 1.198x slow there. */
static volatile uint32_t *gt_regs;    /* 0xF8F00200: global timer low / high */
static double gt_hz;
static double now_s(void) {
    uint32_t hi, lo;
    do { hi = gt_regs[1]; lo = gt_regs[0]; } while (hi != gt_regs[1]);
    return (double)(((uint64_t)hi << 32) | lo) / gt_hz;
}
static void *map_phys(int fd, uint32_t addr) {
    uint8_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, addr & ~0xFFFu);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    return p + (addr & 0xFFFu);
}
#else
#include "xil_printf.h"
#endif

#include "eml_regs.h"

#define N_SAMPLES 1024
#define N_CFGS    4096
#define N_BATCHES 32
#define TOL       16          /* hit: relative error <= 2^-16 */
#define N_INPUTS  30          /* depth 4: 15 nodes x 2 inputs, 2 bits each */

static uint32_t rng = 12345u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static int      sel(uint64_t c, int q) { return (int)((c >> (2 * q)) & 3u); }
static uint64_t set_sel(uint64_t c, int q, int v) { return (c & ~(3ull << (2 * q))) | ((uint64_t)(v & 3) << (2 * q)); }

/* print the tree of node i as an EML expression (codes 0 = 1, 1 = x, 2 = y, 3 = child) */
static void print_node(uint64_t c, int i) {
    xil_printf("EML[");
    for (int j = 0; j < 2; ++j) {
        const int code = sel(c, 2 * (i - 1) + j);
        if (code == 3 && i < 8) print_node(c, 2 * i + j);
        else xil_printf(code == 1 ? "x" : code == 2 ? "y" : "1");
        if (j == 0) xil_printf(",");
    }
    xil_printf("]");
}

static uint64_t random_tree(void) {
    uint64_t c = 0;
    for (int q = 0; q < N_INPUTS; ++q) c = set_sel(c, q, (rnd() & 1) ? 3 : (int)(rnd() % 3));
    return c;
}

int main(int argc, char **argv) {
    int n_batches = N_BATCHES;
    unsigned seed = rng;
#ifdef __linux__
    if (argc > 1) { seed = (unsigned)strtoul(argv[1], NULL, 0); rng = seed * 2654435761u ^ 0x9E3779B9u; }  /* spread seeds */
    if (rng == 0) rng = 1;                                     /* xorshift state must not be 0 */
    if (argc > 2) n_batches = atoi(argv[2]);
    const int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("/dev/mem"); return 1; }
    ems_regs = map_phys(fd, EMS_BASE);
    gt_regs  = map_phys(fd, 0xF8F00200u);
    {   /* CPU clock = 33.333 MHz * ARM_PLL_CTRL.FDIV / ARM_CLK_CTRL.DIVISOR (ARM PLL source assumed) */
        volatile uint32_t *slcr = map_phys(fd, 0xF8000000u);
        const uint32_t fdiv = (slcr[0x100 / 4] >> 12) & 0x7F, div = (slcr[0x120 / 4] >> 8) & 0x3F;
        gt_hz = 100e6 / 3 * fdiv / (div ? div : 1) / 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const double t_start = now_s();
#else
    (void)argc; (void)argv;
#endif
    xil_printf("\r\nEML on-chip symbolic regression demo (seed %u)\r\n", seed);
    if (reg_rd(EMS_BASE, EMS_REG_ID) != EMS_ID_VALUE) { xil_printf("wrong ID\r\n"); return 1; }

    reg_wr(EMS_BASE, EMS_REG_CTRL, 0x2);              /* soft reset */
    reg_wr(EMS_BASE, EMS_REG_N_SAMPLES, N_SAMPLES);
    reg_wr(EMS_BASE, EMS_REG_N_CFGS, N_CFGS);
    reg_wr(EMS_BASE, EMS_REG_TOL, TOL);
    reg_wr(EMS_BASE, EMS_REG_MODE, 0);

    /* dataset: x, y in [0.25, 4), t = x - y */
    reg_wr(EMS_BASE, EMS_REG_DATA_ADDR, 0);
    for (int s = 0; s < N_SAMPLES; ++s) {
        const float x = 0.25f + 3.75f * (float)(rnd() & 0xFFFF) / 65536.0f;
        const float y = 0.25f + 3.75f * (float)(rnd() & 0xFFFF) / 65536.0f;
        reg_wr(EMS_BASE, EMS_REG_DATA_X, f2u(x));
        reg_wr(EMS_BASE, EMS_REG_DATA_Y, f2u(y));
        reg_wr(EMS_BASE, EMS_REG_DATA_T, f2u(x - y));
    }

    static uint64_t batch[N_CFGS];
    uint64_t best_cfg = 0;
    uint32_t best_q = 0, best_h = 0;
    int b;
    for (b = 0; b < n_batches; ++b) {
        for (int i = 0; i < N_CFGS; ++i) {
            if (b == 0 || i < N_CFGS / 8) {
                batch[i] = random_tree();                        /* exploration */
            } else {                                             /* 1..3 mutations of the best */
                uint64_t c = best_cfg;
                const int m = 1 + (int)(rnd() % 3);
                for (int k = 0; k < m; ++k) c = set_sel(c, (int)(rnd() % N_INPUTS), (int)(rnd() % 4));
                batch[i] = c;
            }
        }
        reg_wr(EMS_BASE, EMS_REG_CFG_ADDR, 0);
        for (int i = 0; i < N_CFGS; ++i) {
            reg_wr(EMS_BASE, EMS_REG_CFG_LO, (uint32_t)batch[i]);
            reg_wr(EMS_BASE, EMS_REG_CFG_HI, (uint32_t)(batch[i] >> 32));
        }
        reg_wr(EMS_BASE, EMS_REG_CTRL, 0x1);             /* start */
        while ((reg_rd(EMS_BASE, EMS_REG_STATUS) & 0x2) == 0) { }

        const uint32_t idx = reg_rd(EMS_BASE, EMS_REG_BEST_IDX);
        const uint32_t q   = reg_rd(EMS_BASE, EMS_REG_BEST_QSUM);
        const uint32_t h   = reg_rd(EMS_BASE, EMS_REG_BEST_HITS);
        if (q > best_q || (q == best_q && h > best_h)) { best_q = q; best_h = h; best_cfg = batch[idx]; }
        xil_printf("batch %2d: %d cycles, best hits %4d / %d, %d.%02d bits/sample\r\n", b,
                   (int)reg_rd(EMS_BASE, EMS_REG_CYCLES), (int)best_h, N_SAMPLES, (int)(best_q / N_SAMPLES),
                   (int)((best_q % N_SAMPLES) * 100 / N_SAMPLES));
        if (best_h == N_SAMPLES) break;
    }
    xil_printf("best tree (cfg 0x%08x%08x): ", (unsigned)(uint32_t)(best_cfg >> 32), (unsigned)(uint32_t)best_cfg);
    print_node(best_cfg, 1);
    xil_printf("\r\n");
#ifdef __linux__
    const int nb = b < n_batches ? b + 1 : n_batches;
    const double t = now_s() - t_start;
    printf("%d batches, %.0f evaluations in %.3f s (%.1f M evaluations/s incl. ARM time, timer %.2f MHz)\n", nb,
           (double)nb * N_CFGS * N_SAMPLES, t, (double)nb * N_CFGS * N_SAMPLES / t / 1e6, gt_hz / 1e6);
#endif
    return 0;
}
