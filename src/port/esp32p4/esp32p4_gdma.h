#ifndef ESP32P4_GDMA_H
#define ESP32P4_GDMA_H

/*
 * The AHB-GDMA of the ESP32-P4 (revision 3.x): the registers the port uses. The values are those of ESP-IDF 6.1
 * (components/soc/esp32p4/register/hw_ver3/soc: ahb_dma_reg.h, hp_sys_clkrst_reg.h, interrupt_core0_reg.h, reg_base.h;
 * components/esp_hal_dma/esp32p4: ahb_dma_ll.h, gdma_channel.h; components/soc/esp32p4/include/soc/clic_reg.h).
 */

#include <stdint.h>

#define ESP32P4_GDMA_CHANNELS           3U
#define ESP32P4_AHB_DMA_BASE            0x50085000UL

/* the interrupts of a channel: IN at 0x00 + 0x10 * ch, OUT at 0x30 + 0x10 * ch (RAW, ST, ENA, CLR) */
#define GDMA_IN_INT(ch, off)            (ESP32P4_AHB_DMA_BASE + 0x00UL + (ch) * 0x10UL + (off))
#define GDMA_OUT_INT(ch, off)           (ESP32P4_AHB_DMA_BASE + 0x30UL + (ch) * 0x10UL + (off))
#define GDMA_INT_ST                     0x4UL
#define GDMA_INT_ENA                    0x8UL
#define GDMA_INT_CLR                    0xCUL

/* the configuration of a channel: IN at 0x70 + 0xC0 * ch, OUT at 0xD0 + 0xC0 * ch */
#define GDMA_IN_REG(ch, off)            (ESP32P4_AHB_DMA_BASE + 0x70UL + (ch) * 0xC0UL + (off))
#define GDMA_OUT_REG(ch, off)           (ESP32P4_AHB_DMA_BASE + 0xD0UL + (ch) * 0xC0UL + (off))
#define GDMA_CONF0                      0x00UL
#define GDMA_LINK                       0x10UL      /* IN_LINK / OUT_LINK: start, stop */
#define GDMA_DSCR                       0x20UL      /* the address of the descriptor the channel works on */
#define GDMA_IN_PRI                     0x2CUL
#define GDMA_IN_PERI_SEL                0x30UL
#define GDMA_OUT_PRI                    0x2CUL
#define GDMA_OUT_PERI_SEL               0x30UL
/* the address of the first descriptor: a register of its own (32 bits) */
#define GDMA_IN_LINK_ADDR(ch)           (ESP32P4_AHB_DMA_BASE + 0x3ACUL + (ch) * 4UL)
#define GDMA_OUT_LINK_ADDR(ch)          (ESP32P4_AHB_DMA_BASE + 0x3B8UL + (ch) * 4UL)

#define GDMA_MISC_CONF                  (ESP32P4_AHB_DMA_BASE + 0x64UL)
#define GDMA_MISC_AHBM_RST_INTER        (1UL << 0)
#define GDMA_MISC_CLK_EN                (1UL << 3)
#define GDMA_INTR_MEM_START             (ESP32P4_AHB_DMA_BASE + 0x3C4UL)
#define GDMA_INTR_MEM_END               (ESP32P4_AHB_DMA_BASE + 0x3C8UL)
#define GDMA_MEM_START_DEFAULT          0x40000000UL    /* what the AHB-GDMA may access: L2MEM, L2ROM, the MSPI windows */
#define GDMA_MEM_END_DEFAULT            0x4FFC0000UL

#define GDMA_CONF0_RST                  (1UL << 0)
#define GDMA_IN_CONF0_MEM_TRANS_EN      (1UL << 4)      /* the IN side receives what the OUT side of the same channel sends */
#define GDMA_OUT_CONF0_AUTO_WRBACK      (1UL << 2)      /* the owner bit of a sent descriptor is cleared */
#define GDMA_INLINK_STOP                (1UL << 1)
#define GDMA_INLINK_START               (1UL << 2)
#define GDMA_OUTLINK_STOP               (1UL << 0)
#define GDMA_OUTLINK_START              (1UL << 1)

#define GDMA_IN_INT_DONE                (1UL << 0)
#define GDMA_IN_INT_SUC_EOF             (1UL << 1)
#define GDMA_IN_INT_ERR_EOF             (1UL << 2)
#define GDMA_IN_INT_DSCR_ERR            (1UL << 3)
#define GDMA_IN_INT_RESP_ERR            (1UL << 7)      /* the AHB answered an access with an error */
#define GDMA_IN_INT_ALL                 0xFFUL
#define GDMA_OUT_INT_DONE               (1UL << 0)
#define GDMA_OUT_INT_EOF                (1UL << 1)
#define GDMA_OUT_INT_DSCR_ERR           (1UL << 2)
#define GDMA_OUT_INT_TOTAL_EOF          (1UL << 3)
#define GDMA_OUT_INT_RESP_ERR           (1UL << 6)
#define GDMA_OUT_INT_ALL                0x7FUL

/* the descriptor (the same format as the GDMA of the other chips): size 11:0, length 23:12, err_eof 28, suc_eof 30, owner 31 */
typedef struct
{
    volatile uint32_t dw0;
    volatile uint32_t buffer;
    volatile uint32_t next;
} gdma_desc_t;

#define GDMA_DESC_SIZE_MAX              4092U           /* a multiple of 4 below the 12 bits */
#define GDMA_DESC_OWNER                 (1UL << 31)
#define GDMA_DESC_SUC_EOF               (1UL << 30)

/* PERI_SEL of the AHB-GDMA: I3C0 0, UHCI0 2, I2S0 3, I2S1 4, I2S2 5, ADC0 8, RMT0 10 (the others are on the AXI-GDMA) */
#define GDMA_PERI_MAX                   10U

/* ---- the memory ---- */
/* The internal RAM (L2MEM) is seen through the L1 caches of the core; its uncached alias (+0x40000000) is what the heap "dma" of
   dmod-boot is (its memory is never used through the cache). The GDMA itself is given the address of the RAM. */
#define ESP32P4_L2MEM_START             0x4FF00000UL
#define ESP32P4_L2MEM_END               0x4FFC0000UL
#define ESP32P4_UNCACHED_OFFSET         0x40000000UL

/* ---- the clock and the reset (HP_SYS_CLKRST, 0x500E6000) ---- */
#define ESP32P4_SOC_CLK_CTRL1_REG       0x500E6018UL
#define ESP32P4_AHB_PDMA_SYS_CLK_EN     (1UL << 3)
#define ESP32P4_HP_RST_EN1_REG          0x500E60C4UL
#define ESP32P4_RST_EN_AHB_PDMA         (1UL << 1)

/* ---- the interrupts: the matrix of the core 0, the CLIC ---- */
#define ESP32P4_INTMTX_MAP_REG(src)     (0x500D6000UL + 4UL * (src))
#define ESP32P4_GDMA_IN_SOURCE(ch)      (56UL + (ch))   /* AHB_PDMA_IN_CH0..2 */
#define ESP32P4_GDMA_OUT_SOURCE(ch)     (59UL + (ch))   /* AHB_PDMA_OUT_CH0..2 */
#define ESP32P4_CLIC_EXT_OFFSET         16UL
#define ESP32P4_CLIC_INT_CTRL_REG(id)   (0x20801000UL + 4UL * (id))
#define ESP32P4_CLIC_INT_IE             (1UL << 8)
/* the line of the CLIC of the GDMA, fixed (dmod-boot keeps 1 for the tick, dmuart takes 3..7) */
#define ESP32P4_GDMA_LINE               8UL

#endif /* ESP32P4_GDMA_H */
