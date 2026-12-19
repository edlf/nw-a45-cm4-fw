// SPDX-License-Identifier: GPL-2.0
/*
 * Time, register access and the locks shared with Linux. Nothing here
 * waits for ever: every wait has a bound and counts it when it runs out.
 */
#include "hw.h"

/* waits, in us */
#define FLAG_TIMEOUT_US		5000
#define LOCK_TIMEOUT_US		10000	/* as long as Linux waits for us */

/*
 * SysTick runs free on the CPU clock (24 bits: 0.6 s at 26 MHz, 54 ms at
 * 312 MHz) and now_us() folds it into a microsecond count. It must be
 * called more often than it wraps, which every wait does; across a WFI
 * the count is lost, so time_resync() then.
 */
static u32 systick_last, cycles, us, mhz;

void time_init(void)
{
	mhz = 26;
	REG(SYST_RVR) = 0xffffff;
	REG(SYST_CVR) = 0;
	/*
	 * on, CPU clock, and an interrupt at every wrap (0.65 s at 26 MHz):
	 * a WFI ends then, whatever else has or has not come
	 */
	REG(SYST_CSR) = 7;
	systick_last = REG(SYST_CVR);
	FW->cpu_mhz = mhz;
}

u32 now_us(void)
{
	u32 v = REG(SYST_CVR), q;

	cycles += (systick_last - v) & 0xffffff;
	systick_last = v;
	q = cycles / mhz;
	cycles -= q * mhz;
	us += q;
	return us;
}

void time_set_mhz(u32 m)
{
	now_us();
	mhz = m;
	FW->cpu_mhz = m;
}

void time_resync(void)
{
	systick_last = REG(SYST_CVR);
}

void delay_us(u32 t)
{
	u32 t0 = now_us();

	while (now_us() - t0 < t)
		;
}

void set_stage(u32 stage)
{
	FW->stage = stage;
	SHARED_U32(LP_STAGE) = stage;
}

void note_error(u32 err)
{
	FW->error = err;
	FW->errors++;
}

/*
 * Linux raises CMSYS+0x30 while it changes SPM state the CM4 also writes
 * (SRC_REQ), and the SPM microcode lowers it on the way into deep idle.
 * Stay off the registers meanwhile -- but not for ever: the stock
 * firmware waited for ever, and stopped dead when it was left up.
 */
static void flag_wait(void)
{
	u32 t0;

	if (!REG(CMSYS_DPIDLE))
		return;
	t0 = now_us();
	while (REG(CMSYS_DPIDLE))
		if (now_us() - t0 > FLAG_TIMEOUT_US) {
			FW->flag_timeouts++;
			return;
		}
}

u32 rd(u32 soc)
{
	volatile u32 *p = (volatile u32 *)SOC_VIEW(soc);
	u32 a, b;
	int i;

	flag_wait();
	/* as the stock firmware: the same value twice */
	a = *p;
	for (i = 0; i < 4; i++) {
		b = *p;
		if (a == b)
			break;
		a = b;
	}
	return a;
}

/* every write three times, as the stock firmware does (a bus quirk?) */
void wr(u32 soc, u32 val)
{
	volatile u32 *p = (volatile u32 *)SOC_VIEW(soc);

	flag_wait();
	*p = val;
	*p = val;
	*p = val;
}

/* for a register a second write would act on again, a DMA start */
void wr_once(u32 soc, u32 val)
{
	flag_wait();
	REG(SOC_VIEW(soc)) = val;
}

/*
 * Linux waits 2 us after raising the flag before its own read-modify-write
 * of SRC_REQ: ours, from the flag check to the last write, stays well
 * inside that with interrupts off.
 */
void rmw(u32 soc, u32 clr, u32 set)
{
	volatile u32 *p = (volatile u32 *)SOC_VIEW(soc);
	u32 v;

	irq_off();
	flag_wait();
	v = (*p & ~clr) | set;
	*p = v;
	*p = v;
	*p = v;
	irq_on();
}

/*
 * Peterson's lock, the CM4 as party 1: "turn == me" means I wait. Linux
 * gives up after 10 ms and goes on; so do we, and count it.
 */
void lock(volatile struct lp_region *r)
{
	u32 t0;

	r->interested[1] = 1;
	dsb();
	r->turn = 1;
	dsb();
	if (r->turn != 1 || !r->interested[0])
		return;
	t0 = now_us();
	while (r->turn == 1 && r->interested[0])
		if (now_us() - t0 > LOCK_TIMEOUT_US) {
			FW->lock_timeouts++;
			return;
		}
}

void unlock(volatile struct lp_region *r)
{
	dsb();
	r->interested[1] = 0;
	dsb();
}

void *memset(void *s, int c, unsigned long n)
{
	u8 *p = s;

	while (n--)
		*p++ = c;
	return s;
}

void *memcpy(void *d, const void *s, unsigned long n)
{
	u8 *dp = d;
	const u8 *sp = s;

	while (n--)
		*dp++ = *sp++;
	return d;
}
