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

static inline void     reg_wr(uint32_t base, uint32_t off, uint32_t v) { *(volatile uint32_t *)(uintptr_t)(base + off) = v; }
static inline uint32_t reg_rd(uint32_t base, uint32_t off) { return *(volatile uint32_t *)(uintptr_t)(base + off); }

#endif /* EML_REGS_H */
