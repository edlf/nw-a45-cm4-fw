/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the CM4 shares with Linux, in the SRAM at CM4 0x20000000 (SoC
 * 0x11340000). lp_info is the stock firmware's layout, kept as it was so
 * that Linux's mt8590-lp-pcm.c drives either firmware. fw_info is ours.
 */
#ifndef CM4FW_SHARED_H
#define CM4FW_SHARED_H

#include <stdint.h>

typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;
typedef int32_t s32;

/* a Peterson lock: Linux is party 0, the CM4 party 1 */
struct lp_region {
	u32 turn;
	u32 interested[2];
};

struct lp_info {
	u32 cmd;			/* 0x00 LP_CMD_*, 0 once taken */
	struct lp_region mode_region;	/* 0x04 */
	u32 mode;			/* 0x10 LP_MODE_* */
	u32 buf_base;			/* 0x14 the DRAM ring, physical */
	u32 buf_size;			/* 0x18 bytes */
	u32 hw_pointer;			/* 0x1c physical, see main.c */
	u32 appl_ofs;			/* 0x20 */
	u32 appl_at_end;		/* 0x24 appl_ofs 0 means buf_size */
	struct lp_region appl_region;	/* 0x28 */
	u32 rate;			/* 0x34 Hz */
	u32 channels;			/* 0x38 */
	u32 bitwidth;			/* 0x3c 16 or 32 */
	u32 i2s_id;			/* 0x40 0: DL1 */
	u32 cm4_state;			/* 0x44 CM4_STATE_* */
	u32 draining;			/* 0x48 */
	u32 irq_id;			/* 0x4c ASYS IRQ: 8 + n for ASYS_IRQ(n+1) */
	u32 slave_clock;		/* 0x50 fs from the I2S */
	u32 univpll_keep;		/* 0x54 leave UNIVPLL on */
};
#define LP_INFO_SIZE		0x58

#define LP_CMD_NONE		0
#define LP_CMD_PLAYBACK_START	1
#define LP_CMD_PLAYBACK_STOP	2
#define LP_CMD_CAPTURE_START	3
#define LP_CMD_CAPTURE_STOP	4

#define LP_MODE_NORMAL		0	/* the A7s are on */
#define LP_MODE_LOWPOWER	1	/* Linux: the A7s are going off */
#define LP_MODE_A7_OFF		2	/* the CM4: they are off, it runs alone */

#define CM4_STATE_IDLE		0
#define CM4_STATE_PLAYBACK	1
#define CM4_STATE_CAPTURE	2

/* ours, at 0x100: written by the CM4 only, all counters wrap */
#define FW_INFO_OFS		0x100
#define FW_MAGIC		0x46344d43	/* "CM4F" */
#define FW_VERSION		14

struct fw_info {
	u32 magic;
	u32 version;
	u32 cmd_result;		/* 0, or -errno of the last command */
	u32 stage;		/* FW_STAGE_*: what the CM4 is doing now */
	u32 heartbeat;		/* main loop passes */
	u32 ticks;		/* ASYS IRQs */
	u32 copies;		/* passes that copied */
	u32 copied;		/* bytes copied from DRAM */
	u32 sram_total;		/* bytes put in the AFE SRAM, silence included */
	u32 silence;		/* bytes of silence put in to avoid a replay */
	u32 dram_wakes;
	u32 dram_wake_timeouts;
	u32 dram_wake_us_max;
	u32 dram_sleeps;
	u32 dram_sleep_timeouts;
	u32 a7_wakes;
	u32 a7_wake_timeouts;
	u32 a7_wake_us_max;
	u32 a7_wake_reason;	/* FW_WAKE_*, the last one */
	u32 lowpower_entries;	/* LOWPOWER -> A7_OFF */
	u32 flag_timeouts;	/* CMSYS+0x30 stayed up */
	u32 lock_timeouts;	/* Linux held a region */
	u32 dma_timeouts;
	u32 errors;		/* anything else, last one in error */
	u32 error;		/* FW_ERR_* */
	u32 cpu_mhz;
	u32 sram_size;		/* L */
	u32 period_bytes;	/* bytes between ASYS IRQs */
	/* v2: DMA timing, and the channel as the last timeout left it */
	u32 dma_us_max;
	u32 dma_retries;	/* timeouts that a second try got through */
	u32 dma_flag, dma_en, dma_len, dma_src, dma_dst, dma_con;
	u32 dma_pwr;		/* SPM PWR_STATUS then */
	u32 dma_src_req;	/* SPM SRC_REQ then */
	u32 dma_mhz;
	u32 dma_mode;		/* LP_MODE then */
	/* v3 */
	u32 dma_restarts;	/* v3, v4 only: see dma_once() */
	u32 sysram_probe;	/* v3 only, 0 since: see main() */
	/* the SPM as the last failed A7 wake left it */
	u32 a7_fail_pwr, a7_fail_src_req, a7_fail_reg9, a7_fail_reg13;
	u32 a7_fail_event, a7_fail_isr, a7_fail_flag;
	/* v9 */
	u32 no_ticks;		/* 3 s without an AFE interrupt, playing */
};

enum {
	FW_STAGE_IDLE,
	FW_STAGE_DRAM_WAKE,	/* 1, as the patched stock firmware */
	FW_STAGE_DRAM_SLEEP,	/* 2 */
	FW_STAGE_A7_WAKE,
	FW_STAGE_DMA,
	FW_STAGE_LOCK,
	FW_STAGE_FLAG,
	FW_STAGE_WFI,
	FW_STAGE_COPY,
	FW_STAGE_CMD,
};

enum {
	FW_WAKE_NONE,
	FW_WAKE_LOW,		/* DRAM ring below the mark */
	FW_WAKE_DRAINED,	/* draining reached the end */
	FW_WAKE_NO_DRAM,	/* the DRAM did not come up */
};

enum {
	FW_ERR_NONE,
	FW_ERR_AFE_CUR,		/* DL1's pointer outside its SRAM ring */
	FW_ERR_DMA,
	FW_ERR_NO_DRAM,
	FW_ERR_A7_WAKE,
	FW_ERR_CMD,
};

/*
 * Where the patched stock firmware kept its counters (Linux's sysfs
 * dram_retries, dram_sleep_retries, dram_stage read them): kept up too.
 */
#define LP_WAKE_RETRIES		0xfff0
#define LP_SLEEP_RETRIES	0xfff4
#define LP_STAGE		0xfff8

#endif
