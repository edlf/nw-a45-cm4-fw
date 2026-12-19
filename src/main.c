// SPDX-License-Identifier: GPL-2.0
/*
 * MT8590 CM4 low-power playback.
 *
 * Linux fills a ring in DRAM and hands it over (LP_CMD_PLAYBACK_START).
 * The CM4 plays it through the AFE's DL1 from a smaller ring in the AFE
 * SRAM, refilled by DMA at every ASYS IRQ, about every 0.7 s. While the A7s
 * are off (LP_MODE_A7_OFF) it lets the DRAM sleep between its copies and
 * wakes the A7s when the DRAM ring runs low.
 *
 * It does what the stock firmware did, in the same order on the hardware
 * (see SPEC.md). What differs is that no wait is for ever: when the SPM
 * misses a request the CM4 asks again, or wakes the A7s, and goes on; and
 * when there is nothing left to play it plays silence instead of the SRAM
 * over again.
 */
#include <stdbool.h>
#include "hw.h"

extern volatile u32 events;

/* bounds, in us */
#define DRAM_WAKE_TIMEOUT_US	50000
#define DRAM_WAKE_TRIES		3
#define DRAM_SLEEP_TIMEOUT_US	20000
#define A7_WAKE_TIMEOUT_US	100000
#define A7_WAKE_TRIES		3
#define DMA_TIMEOUT_US		20000
/* A7s on and the ring nearly empty: look again this soon */
#define POLL_US			2000
#define NO_TICK_US		3000000	/* an AFE interrupt is due every ~0.7 s */
#define SPIN_CHECK_US		10000
#define HOLD_DRAM		1
/*
 * No clock switching at all with the A7s down (v14): the CM4, the bus and
 * the DMA run on what Linux leaves, 26 MHz, SCP_CFG_1[0] set, UNIVPLL as
 * it is. Each switch the stock sequence makes froze the CM4 once in some
 * hundreds: cmsys to 312 MHz (v10, step 0x31), SCP_CFG_1[0] cleared after
 * axi_sel to UNIVPLL_D5 (v13, step 0x33) -- a glitch-free mux, perhaps,
 * caught with a source just stopped. If the DMA cannot run without them,
 * that shows as DMA timeouts and silence, not as a hang.
 */
#define CLOCKS_FIXED		1

#define EBUSY			16
#define EINVAL			22
#define EIO			5

static struct {
	bool playing;
	u32 last_tick;		/* now_us() at the last AFE interrupt */
	bool down;		/* clocks down, DRAM let go: A7_OFF */
	bool dram_held;		/* our SRC_REQ bit is up */
	bool short_of_data;	/* the last copy stopped short of appl */
	u32 base, size;		/* the DRAM ring, physical */
	u32 frame;		/* bytes */
	u32 L;			/* the SRAM ring, bytes */
	u32 thr;		/* the stock firmware's margin, bytes */
	u32 period;		/* bytes played between ASYS IRQs */
	u32 dram_off;		/* copied up to here in the DRAM ring */
	u32 sram_wr;		/* written up to here in the SRAM ring */
	u32 irq_id, irq_mask;
	u32 prev_avail, prev_appl;
} s;

static u32 min(u32 a, u32 b)
{
	return a < b ? a : b;
}

/* from a to b in the DRAM ring; a == b is the whole ring, as the stock */
static u32 ring_dist(u32 a, u32 b)
{
	return b > a ? b - a : b + s.size - a;
}

/* ------------------------------------------------------------------ */
/* the A7s, the DRAM and the clocks                                    */

static bool a7_on(void)
{
	return rd(SPM_PWR_STATUS) & PWR_CA7;
}

/*
 * What the last wake of the A7s found, for after the watchdog reset a hang
 * ends in: the shared SRAM does not keep through it, the watchdog's NONRST
 * registers do. Read and cleared by hand, for now.
 */
static void nonrst(u32 what)
{
	wr(RGU_NONRST, NONRST_A7 | what | (rd(SPM_PWR_STATUS) & 0xfffff));
}

/*
 * Where the loop is, in NONRST2: the heartbeat's low half, then a step.
 * One plain store, nothing to wait on: if a step never ends (a bus access
 * that does not complete) the last one is the place.
 */
static void trace(u32 step)
{
	REG(SOC_VIEW(RGU_NONRST2)) = (FW->heartbeat << 16) | step;
}

/*
 * Pull the CM4SYS wake line to the SPM, wait for the cluster, let go of
 * the line. The stock firmware waited for ever with the line down, and
 * never let it go if the SPM had missed it; this lets it go and pulls it
 * again, a new edge.
 */
static bool wake_a7(u32 reason)
{
	u32 t0, t1;
	int i;

	if (a7_on()) {
		nonrst(NONRST_WAS_ON);
		return true;
	}
	nonrst(NONRST_WANTED);
	set_stage(FW_STAGE_A7_WAKE);
	FW->a7_wake_reason = reason;
	t0 = now_us();
	for (i = 0; i < A7_WAKE_TRIES; i++) {
		REG(CMSYS_SOFT) &= ~SOFT_WAKE_A7;
		t1 = now_us();
		while (!a7_on() && now_us() - t1 < A7_WAKE_TIMEOUT_US)
			;
		REG(CMSYS_SOFT_SET) = SOFT_WAKE_A7;
		if (a7_on())
			break;
		FW->a7_wake_timeouts++;
		delay_us(1000);
	}
	set_stage(FW_STAGE_IDLE);
	if (i == A7_WAKE_TRIES) {
		FW->a7_fail_pwr = rd(SPM_PWR_STATUS);
		FW->a7_fail_src_req = rd(SPM_SRC_REQ);
		FW->a7_fail_reg9 = rd(SPM_PCM_REG9);
		FW->a7_fail_reg13 = rd(SPM_PCM_REG13);
		FW->a7_fail_event = rd(SPM_PCM_EVENT_STA);
		FW->a7_fail_isr = rd(SPM_SLEEP_ISR_STATUS);
		FW->a7_fail_flag = REG(CMSYS_DPIDLE);
		nonrst(NONRST_FAILED);
		note_error(FW_ERR_A7_WAKE);
		return false;
	}
	t0 = now_us() - t0;
	if (t0 > FW->a7_wake_us_max)
		FW->a7_wake_us_max = t0;
	FW->a7_wakes++;
	nonrst(NONRST_WOKE);
	lock(&LP->mode_region);
	LP->mode = LP_MODE_NORMAL;
	unlock(&LP->mode_region);
	return true;
}

static bool dram_ready(void)
{
	/* the DRAMC's state means something once its PHY has power */
	return (rd(SPM_PWR_STATUS) & PWR_DDRPHY) &&
	       !(rd(DRAMC_STATUS) & DRAMC_SELF_REFRESH);
}

/*
 * Hold the DRAM up (SRC_REQ bit 0), and wait until it is. Held whenever
 * the CM4 reads the DRAM, also while the A7s keep it up anyway: the stock
 * firmware did not ask then, and the DRAM could go from under a copy.
 * If the SPM misses the request (it has), wake the A7s: they bring the
 * DRAM up. Never drop and raise the request again -- that left the SPM
 * deaf even to keys.
 */
static bool dram_request(void)
{
	u32 t0;
	int tries = 0;

	trace(0x50);
	if (!s.dram_held) {
		rmw(SPM_SRC_REQ, 0, SRC_REQ_CM4_DRAM);
		s.dram_held = true;
	}
	set_stage(FW_STAGE_DRAM_WAKE);
	t0 = now_us();
	while (!dram_ready()) {
		if (now_us() - t0 < (tries + 1) * (u32)DRAM_WAKE_TIMEOUT_US)
			continue;
		FW->dram_wake_timeouts++;
		SHARED_U32(LP_WAKE_RETRIES)++;
		if (++tries == DRAM_WAKE_TRIES) {
			set_stage(FW_STAGE_IDLE);
			note_error(FW_ERR_NO_DRAM);
			return false;
		}
		wake_a7(FW_WAKE_NO_DRAM);
		set_stage(FW_STAGE_DRAM_WAKE);
	}
	set_stage(FW_STAGE_IDLE);
	trace(0x51);
	t0 = now_us() - t0;
	if (t0 > FW->dram_wake_us_max)
		FW->dram_wake_us_max = t0;
	FW->dram_wakes++;
	return true;
}

/*
 * Let the DRAM sleep. Wait a while for the SPM to take it down (or for
 * the A7s, which keep it), as the stock firmware did -- but not for ever,
 * and not holding the MODE lock: if it missed the drop the DRAM just
 * stays up until the next round.
 */
static void dram_release(void)
{
	u32 t0, p;

	trace(0x40);
	rmw(SPM_SRC_REQ, SRC_REQ_CM4_DRAM, 0);
	s.dram_held = false;
	set_stage(FW_STAGE_DRAM_SLEEP);
	t0 = now_us();
	for (;;) {
		p = rd(SPM_PWR_STATUS);
		if ((p & PWR_CA7) || !(p & PWR_DDRPHY)) {
			FW->dram_sleeps++;
			break;
		}
		if (now_us() - t0 > DRAM_SLEEP_TIMEOUT_US) {
			FW->dram_sleep_timeouts++;
			SHARED_U32(LP_SLEEP_RETRIES)++;
			break;
		}
	}
	set_stage(FW_STAGE_IDLE);
}

static bool univpll_on(void)
{
	return rd(APMIXED_UNIVPLL_CON0) & UNIVPLL_EN;
}

/* A7_OFF, before the CM4 sleeps: as the stock firmware */
static void clocks_down(void)
{
	trace(0x20);
	if (CLOCKS_FIXED)
		return;
	rmw(TOPCK_CLK_SCP_CFG_1, 0, 1);
	trace(0x21);
	rmw(TOPCK_CLK_CFG_0, 7, 1);
	trace(0x23);
	if (!LP->univpll_keep && univpll_on()) {
		rmw(APMIXED_UNIVPLL_CON0, UNIVPLL_OUT_EN, 0);
		trace(0x24);
		rmw(APMIXED_UNIVPLL_CON0, UNIVPLL_EN, 0);
		trace(0x25);
		rmw(APMIXED_UNIVPLL_PWR, 0, PLL_ISO_EN);
		rmw(APMIXED_UNIVPLL_PWR, PLL_PWR_ON, 0);
	}
	trace(0x26);
}

/*
 * A7_OFF, awake to copy: the CM4 and the bus on UNIVPLL, as the stock
 * firmware (the system PLLs are off with the A7s). UNIVPLL first, also
 * when it was to be kept: Linux turns it off on its way down regardless.
 */
static void clocks_up(void)
{
	trace(0x30);
	if (CLOCKS_FIXED)
		return;
	if (!univpll_on()) {
		trace(0x35);
		rmw(APMIXED_UNIVPLL_PWR, 0, PLL_PWR_ON);
		delay_us(5);
		rmw(APMIXED_UNIVPLL_PWR, PLL_ISO_EN, 0);
		delay_us(5);
		rmw(APMIXED_UNIVPLL_CON0, 0, UNIVPLL_EN);
		delay_us(20);
		rmw(APMIXED_UNIVPLL_CON0, 0, UNIVPLL_OUT_EN);
		/* time to lock before anything runs off it */
		delay_us(100);
		trace(0x36);
	}
	/*
	 * The CM4 itself stays on 26 MHz. Its switch to 312 MHz (UNIVPLL1_D2,
	 * as the stock firmware) is where v10 froze, once in a few hundred
	 * (step 0x31 last), and the copy is the DMA's work, not ours.
	 */
	trace(0x32);
	rmw(TOPCK_CLK_CFG_0, 7, 4);
	trace(0x33);
	rmw(TOPCK_CLK_SCP_CFG_1, 1, 0);
	trace(0x34);
}

/* the CM4's own clock, as it is now: the A7s set it back on their way up */
static void time_follow_clock(void)
{
	u32 sel = (rd(TOPCK_CLK_CFG_14) >> 16) & 0xf;

	time_set_mhz(sel == CMSYS_SEL_UNIVPLL1_D2 ? 312 : 26);
}

/* LOWPOWER and the A7s off: A7_OFF. Returns the mode. */
static u32 update_mode(void)
{
	u32 m;

	lock(&LP->mode_region);
	m = LP->mode;
	if (m == LP_MODE_LOWPOWER && !a7_on()) {
		LP->mode = m = LP_MODE_A7_OFF;
		FW->lowpower_entries++;
		unlock(&LP->mode_region);
		nonrst(NONRST_SLEPT);
		return m;
	}
	unlock(&LP->mode_region);
	return m;
}

static void power_down(void)
{
	lock(&LP->mode_region);
	if (LP->mode != LP_MODE_A7_OFF) {
		unlock(&LP->mode_region);
		return;
	}
	clocks_down();
	unlock(&LP->mode_region);
	/*
	 * The DRAM stays asked for (v13). With it let go, the SPM goes on, once
	 * in some hundreds, to a state that stops our clock too: v9 to v12 all
	 * ended with the CM4 still, wherever it was -- in a WFI no SysTick
	 * ended (v11), and spinning, with no check ever made (v12, last trace
	 * 0x62). A test of that: if it holds, the DRAM's self-refresh is what
	 * it costs, and the SPM's sequence is the thing to look into.
	 */
	if (!HOLD_DRAM)
		dram_release();
	s.down = true;
}

static void power_up(void)
{
	lock(&LP->mode_region);
	if (LP->mode == LP_MODE_A7_OFF)
		clocks_up();
	else
		time_follow_clock();
	unlock(&LP->mode_region);
	s.down = false;
}

/* ------------------------------------------------------------------ */
/* the copy                                                            */

static void dma_stop(void)
{
	u32 t0 = now_us();

	wr(DMA0 + DMA_STOP, 1);
	while ((rd(DMA0 + DMA_EN) & 1) && now_us() - t0 < 1000)
		;
	wr(DMA0 + DMA_STOP, 0);
	wr(DMA0 + DMA_INT_FLAG, 0);
}

/* what the channel shows when a copy runs out of time */
static void dma_note(void)
{
	FW->dma_flag = rd(DMA0 + DMA_INT_FLAG);
	FW->dma_en = rd(DMA0 + DMA_EN);
	FW->dma_len = rd(DMA0 + DMA_LEN1);
	FW->dma_src = rd(DMA0 + DMA_SRC);
	FW->dma_dst = rd(DMA0 + DMA_DST);
	FW->dma_con = rd(DMA0 + DMA_CON);
	FW->dma_pwr = rd(SPM_PWR_STATUS);
	FW->dma_src_req = rd(SPM_SRC_REQ);
	FW->dma_mhz = FW->cpu_mhz;
	FW->dma_mode = LP->mode;
}

/* one linear transfer, polled to its end */
static bool dma_once(u32 src, u32 dst, u32 n)
{
	u32 t0;

	trace(0x70);
	wr(DMA0 + DMA_INT_FLAG, 0);
	wr(DMA0 + DMA_SRC, src);
	wr(DMA0 + DMA_DST, dst);
	wr(DMA0 + DMA_LEN2, 0);
	wr(DMA0 + DMA_JUMP, 0);
	wr(DMA0 + DMA_LEN1, n);
	wr(DMA0 + DMA_INT_EN, 1);
	wr(DMA0 + DMA_CON, 0);
	wr(DMA0 + DMA_AXIATTR, 0);
	wr_once(DMA0 + DMA_EN, 1);
	trace(0x71);
	t0 = now_us();
	/*
	 * No restart of a start that looks lost (v3, v4 had one): every first
	 * deep idle hung with it, and with v2 2438 went by. Whether it was the
	 * cause is to be seen; a timeout retries instead, as in v2.
	 */
	while (!(rd(DMA0 + DMA_INT_FLAG) & 1)) {
		if (now_us() - t0 > DMA_TIMEOUT_US) {
			FW->dma_timeouts++;
			dma_note();
			dma_stop();
			return false;
		}
	}
	t0 = now_us() - t0;
	if (t0 > FW->dma_us_max)
		FW->dma_us_max = t0;
	wr(DMA0 + DMA_INT_FLAG, 0);
	REG(CMSYS_IRQ_CLR) = 1u << IRQ_DMA;
	return true;
}

static bool dram_request(void);

/*
 * Linear copies only: the stock firmware's use of the wrap mode is
 * unclear. A transfer that runs out of time is tried once more, the DRAM
 * asked for again first: two did in the first off-cable run, the cause
 * unknown (see dma_note()).
 */
static bool dma_copy(u32 src, u32 dst, u32 len)
{
	u32 n;
	bool ok;

	set_stage(FW_STAGE_DMA);
	while (len) {
		n = min(len, DMA_MAX_LEN);
		ok = dma_once(src, dst, n);
		if (!ok && dram_request()) {
			set_stage(FW_STAGE_DMA);
			ok = dma_once(src, dst, n);
			if (ok)
				FW->dma_retries++;
		}
		if (!ok) {
			note_error(FW_ERR_DMA);
			set_stage(FW_STAGE_IDLE);
			return false;
		}
		src += n;
		dst += n;
		len -= n;
	}
	set_stage(FW_STAGE_IDLE);
	return true;
}

/* n bytes from the DRAM ring into the SRAM ring, both wrapping */
static bool copy_in(u32 n)
{
	u32 a;

	while (n) {
		a = min(n, min(s.size - s.dram_off, s.L - s.sram_wr));
		if (!dma_copy(s.base + s.dram_off, AFE_SRAM + s.sram_wr, a))
			return false;
		s.dram_off += a;
		if (s.dram_off == s.size)
			s.dram_off = 0;
		s.sram_wr += a;
		if (s.sram_wr == s.L)
			s.sram_wr = 0;
		FW->copied += a;
		FW->sram_total += a;
		n -= a;
	}
	return true;
}

/* n bytes of silence into the SRAM ring */
static void silence(u32 n)
{
	volatile u32 *p;
	u32 a, i;

	n -= n % (s.frame > 4 ? s.frame : 4);
	while (n) {
		a = min(n, s.L - s.sram_wr);
		p = (volatile u32 *)SOC_VIEW(AFE_SRAM + s.sram_wr);
		for (i = 0; i < a / 4; i++)
			p[i] = 0;
		s.sram_wr += a;
		if (s.sram_wr == s.L)
			s.sram_wr = 0;
		FW->silence += a;
		FW->sram_total += a;
		n -= a;
	}
}

/* where DL1 plays, as an offset in the SRAM ring */
static bool afe_cur(u32 *off)
{
	u32 v;
	int i;

	for (i = 0; i < 10; i++) {
		v = rd(AFE_DL1_CUR);
		if (v >= AFE_SRAM && v < AFE_SRAM + s.L) {
			*off = v - AFE_SRAM;
			return true;
		}
	}
	note_error(FW_ERR_AFE_CUR);
	return false;
}

static u32 read_appl(void)
{
	u32 ofs, at_end;

	lock(&LP->appl_region);
	ofs = LP->appl_ofs;
	at_end = LP->appl_at_end;
	unlock(&LP->appl_region);
	return !ofs && at_end ? s.size : ofs;
}

/*
 * What Linux sees as the hardware pointer: as the stock firmware, one SRAM
 * ring behind the copy, about where DL1 plays. Its avail and its
 * snd_pcm_delay() maths rest on that.
 */
static void publish(void)
{
	u32 o = s.dram_off >= s.L ? s.dram_off - s.L : s.dram_off + s.size - s.L;

	LP->hw_pointer = s.base + o;
}

/*
 * Fill the SRAM ring up to where DL1 plays, from the DRAM ring up to one
 * frame short of the application's pointer (it would read as a full ring
 * there), or past it while draining (Linux keeps that silent). Then make
 * sure what is queued lasts until the next look: if the DRAM ring had too
 * little, follow it with silence, so that DL1 does not run round the
 * SRAM ring and play it again.
 */
static void refill(bool lowpower)
{
	u32 cur, free, avail, n, queued, need, copied = 0;
	u32 before;

	set_stage(FW_STAGE_COPY);
	if (!afe_cur(&cur)) {
		set_stage(FW_STAGE_IDLE);
		return;
	}
	free = cur >= s.sram_wr ? cur - s.sram_wr : cur + s.L - s.sram_wr;
	avail = ring_dist(s.dram_off, read_appl());
	n = free;
	s.short_of_data = false;
	if (!LP->draining && n >= avail) {
		n = avail > s.frame ? avail - s.frame : 0;
		s.short_of_data = true;
	}
	n -= n % s.frame;
	if (n && dram_request()) {
		before = FW->copied;
		copy_in(n);
		copied = FW->copied - before;
		if (copied) {
			FW->copies++;
			publish();
		}
	}
	queued = s.L - (free - copied);
	need = (lowpower ? s.period : 0) + s.thr / 2;
	if (queued < need)
		silence(min(need - queued, free - copied));
	set_stage(FW_STAGE_IDLE);
}

/* ------------------------------------------------------------------ */
/* commands                                                            */

static u32 rate_fs(u32 rate)
{
	static const u32 rates[] = {
		8000, 12000, 16000, 24000, 32000, 48000, 96000, 192000, 384000,
	};
	static const u32 rates_441[] = {
		7350, 11025, 14700, 22050, 29400, 44100, 88200, 176400, 352800,
	};
	u32 i;

	for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
		if (rate == rates[i])
			return i;
		if (rate == rates_441[i])
			return 16 + i;
	}
	return rate == 768000 ? 25 : 5;
}

static int playback_start(void)
{
	u32 rate = LP->rate, ch = LP->channels, bits = LP->bitwidth;
	u32 id = LP->irq_id, k, count, fs, n;

	if (LP->cm4_state != CM4_STATE_IDLE)
		return -EBUSY;
	if (LP->i2s_id != 0 || id < 8 || id > 23 || (ch != 1 && ch != 2) ||
	    (bits != 16 && bits != 32))
		return -EINVAL;

	s.frame = ch * bits / 8;
	s.base = LP->buf_base;
	s.size = LP->buf_size;
	s.L = s.size >= 0x60000 ? AFE_SRAM_MAX : s.size / 48 * 16;
	k = (ch > 1 ? 2 : 1) * (rate > 96000 ? 2 : 1) *
	    (rate > 192000 ? 2 : 1) * (bits > 16 ? 2 : 1);
	s.thr = (k << 17) / 40;
	if (!s.L || s.size % s.frame || s.thr >= s.L)
		return -EINVAL;
	count = (s.L - s.thr) / s.frame;
	s.period = count * s.frame;
	fs = LP->slave_clock ? LP->i2s_id + 9 : rate_fs(rate);

	/* the first SRAM ring's worth, before DL1 starts on it */
	s.dram_off = 0;
	s.sram_wr = 0;
	LP->hw_pointer = s.base;
	if (!dram_request())
		return -EIO;
	n = min(ring_dist(0, read_appl()), s.L);
	if (!copy_in(n - n % s.frame))
		return -EIO;

	/* DL1 on the SRAM ring, in the stock firmware's order */
	rmw(AUDIO_TOP_CON5, PDN_MEMIF_DL1, 0);
	rmw(AFE_MEMIF_PBUF_SIZE, PBUF_FULL_INTERLEAVE, 0);
	rmw(AFE_MEMIF_HD_CON0, DL1_HD, bits > 16 ? DL1_HD : 0);
	rmw(AFE_DAC_CON1, DL1_FS, fs);
	rmw(AFE_DAC_CON3, DL1_MONO | DL1_BIT24, ch == 1 ? DL1_MONO : 0);
	rmw(AFE_DAC_CON5, 3, 0);
	wr(AFE_DL1_BASE, AFE_SRAM);
	wr(AFE_DL1_END, AFE_SRAM + s.L - 1);
	rmw(AFE_DAC_CON0, 0, DL1_ON);

	/* a tick every period: refill */
	s.irq_id = id;
	s.irq_mask = 1u << (id - 8);
	REG(CMSYS_IRQ_CLR) = 1u << IRQ_ASYS;
	REG(NVIC_ICPR0) = 1u << IRQ_ASYS;
	nvic_enable(IRQ_ASYS);
	rmw(ASYS_IRQ_CON(id), ASYS_IRQ_FS_CNT, fs << 24 | count);
	rmw(ASYS_IRQ_CON(id), 0, ASYS_IRQ_ON);

	s.prev_avail = 0;
	s.prev_appl = 0;
	s.down = false;
	s.playing = true;
	s.last_tick = now_us();
	FW->sram_size = s.L;
	FW->period_bytes = s.period;
	LP->cm4_state = CM4_STATE_PLAYBACK;
	return 0;
}

static int playback_stop(void)
{
	if (LP->cm4_state != CM4_STATE_PLAYBACK)
		return -EINVAL;
	rmw(ASYS_IRQ_CON(s.irq_id), ASYS_IRQ_ON, 0);
	wr(ASYS_IRQ_CLR, s.irq_mask);
	nvic_disable(IRQ_ASYS);
	irq_off();
	events &= ~(1u << IRQ_ASYS);
	irq_on();
	rmw(AFE_DAC_CON0, DL1_ON, 0);
	rmw(AUDIO_TOP_CON5, 0, PDN_MEMIF_DL1);
	s.irq_mask = 0;
	s.playing = false;
	/* Linux stops with the A7s on: they have set the clocks back */
	s.down = false;
	time_follow_clock();
	if (s.dram_held) {
		rmw(SPM_SRC_REQ, SRC_REQ_CM4_DRAM, 0);
		s.dram_held = false;
	}
	LP->cm4_state = CM4_STATE_IDLE;
	return 0;
}

static void command(void)
{
	u32 cmd = LP->cmd;
	int ret;

	set_stage(FW_STAGE_CMD);
	switch (cmd) {
	case LP_CMD_PLAYBACK_START:
		ret = playback_start();
		break;
	case LP_CMD_PLAYBACK_STOP:
		ret = playback_stop();
		break;
	case LP_CMD_CAPTURE_START:
	case LP_CMD_CAPTURE_STOP:
		ret = -EINVAL;
		break;
	default:
		ret = 0;
		break;
	}
	FW->cmd_result = ret;
	if (ret)
		note_error(FW_ERR_CMD);
	/* the ack: the command back to 0, soft0 back up */
	dsb();
	LP->cmd = LP_CMD_NONE;
	dsb();
	REG(CMSYS_SOFT_SET) = SOFT_SOFT0;
	set_stage(FW_STAGE_IDLE);
}

/* ------------------------------------------------------------------ */

static void line_done(int n)
{
	REG(CMSYS_IRQ_CLR) = 1u << n;
	REG(NVIC_ICPR0) = 1u << n;
	nvic_enable(n);
}

static void service(void)
{
	u32 ev;

	irq_off();
	ev = events;
	events = 0;
	irq_on();

	if (ev & (1u << IRQ_SPM)) {
		/* the SPM's "A7s going down" software interrupt 3 */
		wr(SPM_SW_INT_CLEAR, 1u << 3);
		line_done(IRQ_SPM);
	}
	if (ev & (1u << IRQ_ASYS)) {
		FW->ticks++;
		s.last_tick = now_us();
		if (s.playing) {
			wr(ASYS_IRQ_CLR, s.irq_mask);
			line_done(IRQ_ASYS);
		}
	}
	if (ev & (1u << IRQ_SOFT0)) {
		command();
		line_done(IRQ_SOFT0);
	}
	/*
	 * The AFE's interrupt is what wakes us to copy. Should it stop coming
	 * (a run ended with the A7s asleep and never woken), the SysTick wraps
	 * still wake us: note it, unmask and clear the line and carry on, the
	 * copy going by the pointer in the meantime.
	 */
	if (s.playing && now_us() - s.last_tick > NO_TICK_US) {
		FW->no_ticks++;
		nonrst(NONRST_NO_TICK);
		s.last_tick = now_us();
		wr(ASYS_IRQ_CLR, s.irq_mask);
		line_done(IRQ_ASYS);
	}
}

static void wait_event(void)
{
	set_stage(FW_STAGE_WFI);
	trace(0x60);
	irq_off();
	if (!events)
		wfi();
	irq_on();
	trace(0x61);
	isb();
	time_resync();
	set_stage(FW_STAGE_IDLE);
}

/*
 * With the A7s and the clocks down, no WFI: there, nothing but the AFE's
 * interrupt ends one -- not SysTick, whose clock stops with ours -- and
 * that interrupt goes missing, once in some hundreds of deep idles (v9 to
 * v11: the last trace "into WFI", never out, no SysTick wake). So wait on
 * our feet instead, and look at the AFE's pointer ourselves now and then:
 * when it has played what the interrupt is set for, go anyway.
 */
static __attribute__((unused)) bool tick_due(void)
{
	u32 cur, free;

	if (!afe_cur(&cur))
		return false;
	free = cur >= s.sram_wr ? cur - s.sram_wr : cur + s.L - s.sram_wr;
	return free >= s.L - s.thr;
}

static __attribute__((unused)) void spin_wait(void)
{
	u32 t0 = now_us();

	set_stage(FW_STAGE_WFI);
	trace(0x62);
	while (!events) {
		if (now_us() - t0 < SPIN_CHECK_US)
			continue;
		if (tick_due()) {
			FW->no_ticks++;
			nonrst(NONRST_NO_TICK);
			break;
		}
		t0 = now_us();
	}
	trace(0x63);
	set_stage(FW_STAGE_IDLE);
}

/*
 * One look while playing, after any wake. With the A7s off: wake up,
 * copy, decide whether the A7s are needed, go down again -- the stock
 * firmware's round, and its rule for when to wake them.
 */
static void play(void)
{
	bool lowpower;
	u32 mode, appl, avail;

	trace(0x10);
	if (s.down)
		power_up();
	else if (LP->mode != LP_MODE_A7_OFF)
		time_follow_clock();	/* the A7s may have set it back */
	lowpower = LP->mode == LP_MODE_A7_OFF;
	trace(0x11);
	refill(lowpower);
	trace(0x12);

	appl = read_appl();
	avail = ring_dist(LP->hw_pointer - s.base, appl);
	mode = update_mode();
	trace(0x13);
	if (mode == LP_MODE_A7_OFF) {
		power_down();
		trace(0x14);
		if (LP->draining) {
			/* the pointer passed appl: drained */
			if (avail > s.prev_avail && appl == s.prev_appl)
				wake_a7(FW_WAKE_DRAINED);
		} else if (avail < 2 * s.L) {
			wake_a7(FW_WAKE_LOW);
		}
	}
	s.prev_avail = avail;
	s.prev_appl = appl;

	if (mode == LP_MODE_NORMAL && s.short_of_data)
		delay_us(POLL_US);
	else
		wait_event();
}

int main(void)
{
	volatile u32 *p;
	u32 i;

	time_init();
	for (p = (volatile u32 *)LP, i = 0; i < LP_INFO_SIZE / 4; i++)
		p[i] = 0;
	for (p = (volatile u32 *)FW, i = 0; i < sizeof(struct fw_info) / 4; i++)
		p[i] = 0;
	SHARED_U32(LP_WAKE_RETRIES) = 0;
	SHARED_U32(LP_SLEEP_RETRIES) = 0;
	set_stage(FW_STAGE_IDLE);
	time_follow_clock();
	FW->version = FW_VERSION;
	/*
	 * No probing of unknown addresses here: v3 read 0x4010f700 to look for
	 * the SoC's SRAM (it read 0), and the first deep idle of both runs with
	 * it hung -- it is likely a CMSYS register, read with an effect.
	 */
	dsb();
	FW->magic = FW_MAGIC;

	REG(CMSYS_IRQ_ROUTE) |= 0x30;
	line_done(IRQ_SPM);
	line_done(IRQ_SOFT0);

	for (;;) {
		FW->heartbeat++;
		trace(0x01);
		service();
		trace(0x02);
		if (s.playing)
			play();
		else
			wait_event();
	}
}
