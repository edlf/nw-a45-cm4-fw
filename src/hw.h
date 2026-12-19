/* SPDX-License-Identifier: GPL-2.0 */
#ifndef CM4FW_HW_H
#define CM4FW_HW_H

#include "shared.h"

#define REG(a)			(*(volatile u32 *)(a))

/* the CM4 sees SoC address a at a + 0x40000000 */
#define SOC_VIEW(a)		((a) + 0x40000000u)

/* CMSYS, the CM4's own control block (SoC 0x11018000) */
#define CMSYS_IRQ_ROUTE		0x4000000c	/* bits 4, 5 set by the stock main */
#define CMSYS_SOFT		0x40000010	/* bit 0: 0 asks the SPM to wake the A7s; bit 2: soft0 */
#define CMSYS_SOFT_SET		0x40000014	/* writing 1 sets the bit in CMSYS_SOFT */
#define  SOFT_WAKE_A7		(1u << 0)
#define  SOFT_SOFT0		(1u << 2)
#define CMSYS_IRQ_CLR		0x4000001c	/* bit n clears CM4 IRQ line n */
#define CMSYS_DPIDLE		0x40000030	/* Linux sets it while it changes SPM state */

/* CM4 NVIC lines */
#define IRQ_DMA			0
#define IRQ_ASYS		7
#define IRQ_SPM			12
#define IRQ_SOFT0		28

/* Cortex-M4 system control space */
#define NVIC_ISER0		0xe000e100
#define NVIC_ICER0		0xe000e180
#define NVIC_ICPR0		0xe000e280
#define SYST_CSR		0xe000e010
#define SYST_RVR		0xe000e014
#define SYST_CVR		0xe000e018

/* SoC addresses, for rd()/wr()/rmw() */
#define TOPCK_CLK_CFG_0		0x10000040	/* [2:0] axi_sel */
#define TOPCK_CLK_CFG_14	0x100000e0	/* [19:16] cmsys_sel */
#define  CMSYS_SEL_26M		0
#define  CMSYS_SEL_UNIVPLL1_D2	2		/* 312 MHz */
#define TOPCK_CLK_SCP_CFG_1	0x10000204
#define SPM_SW_INT_CLEAR	0x100063e4
#define SPM_PCM_REG9		0x100063a4	/* the wake events seen */
#define SPM_PCM_REG13		0x100063b4
#define SPM_PCM_EVENT_STA	0x100063c0
#define SPM_SLEEP_ISR_STATUS	0x10006904
#define SPM_PWR_STATUS		0x1000660c
#define  PWR_DDRPHY		(1u << 2)
#define  PWR_CA7		(1u << 12)
#define SPM_SRC_REQ		0x10006b04
/* the watchdog's two registers a reset keeps (and the boot loader too) */
#define RGU_NONRST		0x10007020
#define RGU_NONRST2		0x10007024
/*
 * NONRST: 0xa7, then what the last wake_a7() found or did, then
 * PWR_STATUS[19:0]; NONRST2: PCM_REG13 then
 */
#define  NONRST_A7		0xa7000000
#define  NONRST_WAS_ON		(1u << 20)	/* the A7s were powered already */
#define  NONRST_WOKE		(2u << 20)	/* woken */
#define  NONRST_FAILED		(3u << 20)	/* not woken */
#define  NONRST_WANTED		(4u << 20)	/* about to try */
#define  NONRST_SLEPT		(5u << 20)	/* saw the A7s power down */
#define  NONRST_NO_TICK		(6u << 20)	/* no AFE interrupt for 3 s */
#define  NONRST_FAULT		0xa7f00000	/* | IPSR: the CM4 stopped */
#define EV_SYSTICK		30		/* events bit: SysTick wrapped */
#define  SRC_REQ_CM4_DRAM	(1u << 0)
#define APMIXED_UNIVPLL_CON0	0x10209220
#define  UNIVPLL_EN		(1u << 0)
#define  UNIVPLL_OUT_EN		(1u << 24)
#define APMIXED_UNIVPLL_PWR	0x1020922c
#define  PLL_PWR_ON		(1u << 0)
#define  PLL_ISO_EN		(1u << 1)
#define DRAMC_STATUS		0x1020e3b8
#define  DRAMC_SELF_REFRESH	(1u << 16)

/* AP DMA channel 0 (MT6577-style general DMA) */
#define DMA0			0x11000080
#define DMA_INT_FLAG		0x00
#define DMA_INT_EN		0x04
#define DMA_EN			0x08
#define DMA_STOP		0x14
#define DMA_CON			0x18
#define DMA_SRC			0x1c
#define DMA_DST			0x20
#define DMA_LEN1		0x24
#define DMA_LEN2		0x28
#define DMA_JUMP		0x2c
#define DMA_AXIATTR		0x38
#define DMA_MAX_LEN		0xffff0		/* < 1 MiB, 16-byte multiple */

/* AFE (SoC 0x11220000) */
#define AFE			0x11220000
#define AUDIO_TOP_CON5		(AFE + 0x0014)
#define  PDN_MEMIF_DL1		(1u << 6)
#define ASYS_IRQ_CON(id)	(AFE + 0x0760 + 4 * (id))	/* id 8..23 */
#define  ASYS_IRQ_ON		(1u << 31)
#define  ASYS_IRQ_FS_CNT	0x1fffffffu
#define ASYS_IRQ_CLR		(AFE + 0x07c0)
#define AFE_DAC_CON0		(AFE + 0x1200)
#define  DL1_ON			(1u << 1)
#define AFE_DAC_CON1		(AFE + 0x1204)
#define  DL1_FS			0x1fu
#define AFE_DAC_CON3		(AFE + 0x120c)
#define  DL1_MONO		(1u << 16)
#define  DL1_BIT24		(1u << 24)
#define AFE_DAC_CON5		(AFE + 0x1214)	/* [1:0] for DL1, always 0 */
#define AFE_MEMIF_PBUF_SIZE	(AFE + 0x1238)
#define  PBUF_FULL_INTERLEAVE	(1u << 29)
#define AFE_MEMIF_HD_CON0	(AFE + 0x123c)
#define  DL1_HD			(1u << 0)
#define AFE_DL1_BASE		(AFE + 0x1240)
#define AFE_DL1_CUR		(AFE + 0x1244)
#define AFE_DL1_END		(AFE + 0x1248)

/* the AFE SRAM the CM4 plays from */
#define AFE_SRAM		0x112a0000
#define AFE_SRAM_MAX		0x20000

#define LP			((volatile struct lp_info *)0x20000000)
#define FW			((volatile struct fw_info *)(0x20000000 + FW_INFO_OFS))
#define SHARED_U32(ofs)		REG(0x20000000 + (ofs))

static inline void irq_off(void) { __asm__ volatile("cpsid i" ::: "memory"); }
static inline void irq_on(void)  { __asm__ volatile("cpsie i" ::: "memory"); }
static inline void dsb(void)     { __asm__ volatile("dsb" ::: "memory"); }
static inline void isb(void)     { __asm__ volatile("isb" ::: "memory"); }
static inline void wfi(void)     { __asm__ volatile("wfi" ::: "memory"); }

static inline void nvic_enable(int n)  { REG(NVIC_ISER0) = 1u << n; }
static inline void nvic_disable(int n) { REG(NVIC_ICER0) = 1u << n; dsb(); isb(); }

/* hw.c */
void time_init(void);
u32 now_us(void);
void time_set_mhz(u32 mhz);
void time_resync(void);
void delay_us(u32 us);

void set_stage(u32 stage);
void note_error(u32 err);

u32 rd(u32 soc);
void wr(u32 soc, u32 val);
void wr_once(u32 soc, u32 val);
void rmw(u32 soc, u32 clr, u32 set);

void lock(volatile struct lp_region *r);
void unlock(volatile struct lp_region *r);

void *memset(void *s, int c, unsigned long n);
void *memcpy(void *d, const void *s, unsigned long n);

#endif
