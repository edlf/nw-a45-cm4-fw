// SPDX-License-Identifier: GPL-2.0
/*
 * Vectors, image header and the interrupt handlers. The handlers only note
 * the event and mask their line: the main loop does the work, clears the
 * source and unmasks it.
 */
#include "hw.h"

extern u32 __bss_start[], __bss_end[], __stack_top[];
int main(void);

volatile u32 events;		/* bit n: CM4 IRQ n happened */

void reset(void);

static void irq_note(int n)
{
	nvic_disable(n);
	events |= 1u << n;
}

static void dma_irq(void)   { irq_note(IRQ_DMA); }
static void asys_irq(void)  { irq_note(IRQ_ASYS); }
static void spm_irq(void)   { irq_note(IRQ_SPM); }
static void soft0_irq(void) { irq_note(IRQ_SOFT0); }
static void systick_irq(void) { events |= 1u << EV_SYSTICK; }

/* a fault: say so where Linux can read it, then stop */
static void fault(void)
{
	u32 ipsr;

	__asm__ volatile("mrs %0, ipsr" : "=r"(ipsr));
	FW->error = 0xfa000000 | ipsr;
	FW->errors++;
	/* and where it outlives the watchdog reset the A7s left asleep get */
	REG(SOC_VIEW(RGU_NONRST)) = NONRST_FAULT | (ipsr & 0xfffff);
	for (;;)
		wfi();
}

static void spurious(void)
{
	u32 ipsr;

	__asm__ volatile("mrs %0, ipsr" : "=r"(ipsr));
	if (ipsr >= 16)
		nvic_disable(ipsr - 16);
}

typedef void (*vector)(void);

/* a default for every line, then the ones we use */
#pragma GCC diagnostic ignored "-Woverride-init"

__attribute__((section(".vectors"), used))
static const vector vectors[48] = {
	[0] = (vector)__stack_top,
	[1] = reset,
	[2 ... 15] = fault,
	[16 ... 47] = spurious,
	[16 + IRQ_DMA] = dma_irq,
	[16 + IRQ_ASYS] = asys_irq,
	[16 + IRQ_SPM] = spm_irq,
	[16 + IRQ_SOFT0] = soft0_irq,
	[15] = systick_irq,
};

/* for Linux to tell this image from the stock one: right after the vectors */
__attribute__((section(".header"), used))
static const u32 header[4] = { FW_MAGIC, FW_VERSION, 0, 0 };

void reset(void)
{
	u32 *p;

	for (p = __bss_start; p < __bss_end; p++)
		*p = 0;
	main();
	fault();
}
