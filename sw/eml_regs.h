/* -----------------------------------------------------------------------------
 * eml_regs.h - register map of eml_axi (rtl/eml_axi.vhd) and the AXI DMA (simple mode)
 *
 * Addresses from scripts/zynq_build.tcl (block design eml_bd):
 *   EML core   0x43C0_0000 (4K)
 *   AXI DMA    0x4040_0000 (64K), no scatter-gather, 64-bit streams
 * Stream formats (64 bit per sample):
 *   to EML   (MM2S): bits 31:0 = x (float), bits 63:32 = y (float)
 *   from EML (S2MM): bits 31:0 = z (float), bit 32 = phase (z + i*pi), rest 0
 * ---------------------------------------------------------------------------*/
#ifndef EML_REGS_H
#define EML_REGS_H

#include <stdint.h>

#define EML_BASE            0x43C00000u
#define EML_REG_ID          0x00u   /* RO 0x454D4C01                                         */
#define EML_REG_PARAMS      0x04u   /* RO [3:0] depth [7:4] vars [8] phase [31:16] latency     */
#define EML_REG_CTRL        0x08u   /* WO bit0 clear counters, bit1 soft reset                 */
#define EML_REG_STATUS      0x0Cu   /* RO [15:0] in flight + FIFO, [16] s_tready, [17] m_tvalid */
#define EML_REG_IN_CNT      0x10u
#define EML_REG_OUT_CNT     0x14u
#define EML_REG_CFG(k)      (0x20u + 4u * (k))   /* config word k; the LAST word activates it   */
#define EML_ID_VALUE        0x454D4C01u
#define EML_CFG_WORDS       2u      /* depth 4, 2 vars: 60 config bits                          */

/* master formula config: node i (1..15, root 1, children 2i / 2i+1), input j (0 = exp side,
   1 = ln side) -> 2-bit field at bit 2*(2*(i-1)+j); codes 0 = 1, 1 = x, 2 = y, 3 = child.
   Generate it with: verification/build/fp32_model master cfg "<EML expression>"           */

/* ---- eml_search (make zynq ZYNQ_DESIGN=search), also at 0x43C0_0000 ------------------- */
#define EMS_BASE            0x43C00000u
#define EMS_REG_ID          0x00u   /* RO 0x454D5301                                        */
#define EMS_REG_PARAMS      0x04u   /* RO [3:0] depth [11:8] log2 samples [15:12] log2 cfgs   */
#define EMS_REG_CTRL        0x08u   /* WO bit0 start, bit1 soft reset                         */
#define EMS_REG_STATUS      0x0Cu   /* RO bit0 busy, bit1 done                                */
#define EMS_REG_N_SAMPLES   0x10u
#define EMS_REG_N_CFGS      0x14u
#define EMS_REG_TOL         0x18u   /* hit: relative error <= 2^-TOL                          */
#define EMS_REG_MODE        0x1Cu   /* bit0 strict (complex results never match)              */
#define EMS_REG_DATA_ADDR   0x20u
#define EMS_REG_DATA_X      0x24u
#define EMS_REG_DATA_Y      0x28u
#define EMS_REG_DATA_T      0x2Cu   /* writes (x, y, t) at DATA_ADDR, DATA_ADDR + 1           */
#define EMS_REG_CFG_ADDR    0x30u
#define EMS_REG_CFG_LO      0x34u
#define EMS_REG_CFG_HI      0x38u   /* writes the config at CFG_ADDR, CFG_ADDR + 1            */
#define EMS_REG_RES_ADDR    0x3Cu
#define EMS_REG_RES_HITS    0x40u
#define EMS_REG_RES_QSUM    0x44u   /* sum of correct bits (0..24 per sample)                 */
#define EMS_REG_BEST_IDX    0x48u
#define EMS_REG_BEST_QSUM   0x4Cu
#define EMS_REG_BEST_HITS   0x50u
#define EMS_REG_CYCLES      0x54u
#define EMS_ID_VALUE        0x454D5301u

#define DMA_BASE            0x40400000u
#define DMA_MM2S_DMACR      0x00u
#define DMA_MM2S_DMASR      0x04u
#define DMA_MM2S_SA         0x18u
#define DMA_MM2S_LENGTH     0x28u
#define DMA_S2MM_DMACR      0x30u
#define DMA_S2MM_DMASR      0x34u
#define DMA_S2MM_DA         0x48u
#define DMA_S2MM_LENGTH     0x58u
#define DMA_CR_RUN          0x00000001u
#define DMA_CR_RESET        0x00000004u
#define DMA_SR_IDLE         0x00000002u
#define DMA_SR_ERR_MASK     0x00000070u   /* DMAIntErr | DMASlvErr | DMADecErr */

#ifndef EML_REGS_CUSTOM_ACCESS   /* e.g. Linux: the program maps the registers itself (/dev/mem) */
static inline void     reg_wr(uint32_t base, uint32_t off, uint32_t v) { *(volatile uint32_t *)(uintptr_t)(base + off) = v; }
static inline uint32_t reg_rd(uint32_t base, uint32_t off) { return *(volatile uint32_t *)(uintptr_t)(base + off); }
#endif

#endif /* EML_REGS_H */
