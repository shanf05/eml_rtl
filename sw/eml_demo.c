/* -----------------------------------------------------------------------------
 * eml_demo.c - bare-metal (Vitis standalone) demo for the eml_zynq hardware
 *
 * Loads the master-formula config for z = x - y (shortest EML form, [P1] Table 4),
 * streams N (x, y) pairs from DDR through the AXI DMA and the EML core, and checks
 * the results against x - y computed on the ARM. NOT TESTED ON HARDWARE YET.
 *
 * Build: Vitis platform from build/<run>/eml_zynq.xsa, standalone domain, add this
 * file + eml_regs.h to an empty application. Output on UART1 (115200 baud).
 * ---------------------------------------------------------------------------*/
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "eml_regs.h"
#include "xil_cache.h"
#include "xil_printf.h"
#include "xtime_l.h"

#define N_SAMPLES 4096

/* fp32_model master cfg "EML[EML[1,EML[EML[1,x],1]],EML[y,1]]" -> 0000040000302CF */
static const uint64_t CFG_X_MINUS_Y = 0x0000040000302CFull;

static uint64_t in_buf[N_SAMPLES] __attribute__((aligned(64)));
static uint64_t out_buf[N_SAMPLES] __attribute__((aligned(64)));

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float    u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static int dma_wait(uint32_t sr_off, const char *name) {
    for (uint32_t t = 0; t < 100000000u; ++t) {
        const uint32_t sr = reg_rd(DMA_BASE, sr_off);
        if (sr & DMA_SR_ERR_MASK) { xil_printf("%s error, DMASR = 0x%08x\r\n", name, sr); return -1; }
        if (sr & DMA_SR_IDLE) return 0;
    }
    xil_printf("%s timeout\r\n", name);
    return -1;
}

int main(void) {
    xil_printf("\r\nEML master formula demo\r\n");

    const uint32_t id = reg_rd(EML_BASE, EML_REG_ID);
    const uint32_t pa = reg_rd(EML_BASE, EML_REG_PARAMS);
    xil_printf("ID 0x%08x, depth %d, vars %d, phase %d, latency %d cycles\r\n", id, pa & 0xF, (pa >> 4) & 0xF,
               (pa >> 8) & 1, pa >> 16);
    if (id != EML_ID_VALUE) { xil_printf("wrong ID\r\n"); return 1; }

    /* config: low word first, the last word activates it */
    reg_wr(EML_BASE, EML_REG_CTRL, 0x3);   /* clear counters + soft reset */
    reg_wr(EML_BASE, EML_REG_CFG(0), (uint32_t)CFG_X_MINUS_Y);
    reg_wr(EML_BASE, EML_REG_CFG(1), (uint32_t)(CFG_X_MINUS_Y >> 32));

    /* inputs: x, y in [-8, 8), all sign combinations */
    for (int i = 0; i < N_SAMPLES; ++i) {
        const float x = (float)((i * 37) % 1024) / 64.0f - 8.0f;
        const float y = (float)((i * 101) % 1024) / 64.0f - 8.0f;
        in_buf[i]  = ((uint64_t)f2u(y) << 32) | f2u(x);
        out_buf[i] = 0;
    }
    Xil_DCacheFlushRange((UINTPTR)in_buf, sizeof(in_buf));
    Xil_DCacheFlushRange((UINTPTR)out_buf, sizeof(out_buf));

    /* DMA simple mode: start S2MM first, then MM2S */
    reg_wr(DMA_BASE, DMA_MM2S_DMACR, DMA_CR_RESET);
    while (reg_rd(DMA_BASE, DMA_MM2S_DMACR) & DMA_CR_RESET) { }
    reg_wr(DMA_BASE, DMA_S2MM_DMACR, DMA_CR_RUN);
    reg_wr(DMA_BASE, DMA_MM2S_DMACR, DMA_CR_RUN);

    XTime t0, t1;
    XTime_GetTime(&t0);
    reg_wr(DMA_BASE, DMA_S2MM_DA, (uint32_t)(UINTPTR)out_buf);
    reg_wr(DMA_BASE, DMA_S2MM_LENGTH, sizeof(out_buf));
    reg_wr(DMA_BASE, DMA_MM2S_SA, (uint32_t)(UINTPTR)in_buf);
    reg_wr(DMA_BASE, DMA_MM2S_LENGTH, sizeof(in_buf));
    if (dma_wait(DMA_MM2S_DMASR, "MM2S") || dma_wait(DMA_S2MM_DMASR, "S2MM")) return 1;
    XTime_GetTime(&t1);
    Xil_DCacheInvalidateRange((UINTPTR)out_buf, sizeof(out_buf));

    /* check: hardware result vs x - y on the ARM (EML form: |error| ~ few ulp, except x ~ y) */
    int bad = 0;
    for (int i = 0; i < N_SAMPLES; ++i) {
        const float x   = u2f((uint32_t)in_buf[i]);
        const float y   = u2f((uint32_t)(in_buf[i] >> 32));
        const float z   = u2f((uint32_t)out_buf[i]);
        const float ref = x - y;
        if (fabsf(z - ref) > 1e-5f * (1.0f + fabsf(ref))) {
            if (bad < 10) xil_printf("sample %d: z = 0x%08x, expected about 0x%08x\r\n", i, f2u(z), f2u(ref));
            ++bad;
        }
    }
    const uint64_t cycles = 2 * (t1 - t0);   /* XTime counts at CPU clock / 2 */
    xil_printf("%d samples, %d deviations, IN_CNT %d, OUT_CNT %d, %d CPU cycles\r\n", N_SAMPLES, bad,
               reg_rd(EML_BASE, EML_REG_IN_CNT), reg_rd(EML_BASE, EML_REG_OUT_CNT), (int)cycles);
    return bad ? 1 : 0;
}
