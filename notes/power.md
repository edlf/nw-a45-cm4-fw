# CM4 firmware: power handshakes (SPM / DRAM / A7 wake / WFI / timers / flag)

Source: /home/arsene/walkman/out/cm4/cm4.bin (original bytes, not the RAM-patched
0x4640/0x46c8). All addresses are CM4 addresses. Thumb functions are listed by entry
address (even). "rd()" / "wr()" mean the firmware's guarded accessors described in §1.

Address views:
- CM4 0x40000000 + off = CMSYS config block = SoC 0x11018000 + off (the microcode writes
  0x11018030 and the CM4 reads 0x40000030: same register).
- CM4 0x50000000 + x = SoC 0x10000000 + x (e.g. 0x5000660c = SPM PWR_STATUS).
- CM4 0x51220000.. = AFE (SoC 0x11220000), 0x512a0000 = AFE SRAM, 0x51000080 = AP DMA.
- CM4 0x20000000 = shared "bitstream" SRAM (struct lp_info, see mt8590-lp-pcm.c);
  0x200180a0 = firmware context `ctx`; 0x20018138.. = small globals.

Confidence tags: [sure] = read straight from the code; [infer] = inferred meaning.

---------------------------------------------------------------------------------------
## 1. The register accessors and the "A7s going" flag (CMSYS+0x30)

CMSYS+0x30 (SoC 0x11018030) = DPIDLE flag. Written only by the A7 (pm-mt8590.c writes 1
before kicking the SPM; vendor `spm_go_to_dpidle` writes 1) and by the SPM microcode
(set/clear subroutines). The CM4 only reads it. [sure]

| addr | name (ours) | behaviour |
|---|---|---|
| 0x41a8 | wait_flag_clear | `while (CMSYS[0x30]) ;` no timeout. Callers 0x2e48, 0x3d04 (both with IRQs already masked by the caller, see §7). [sure] |
| 0x41e6 | rd(addr) | `cpsid i`; up to 100 tries: { spin while flag; v1=*addr; spin while flag; v2=*addr; if v1==v2 break }; `cpsie i`; return v1 (the first read of the last try). Flag spins unbounded, IRQs masked during them. [sure] |
| 0x4212 | wr(addr,v) | `cpsid i`; 3x { spin while flag; *addr=v }; `cpsie i`. The value is written THREE times. Unbounded, IRQs masked. [sure] |
| 0x4234 | rd_nolock | same as 0x41e6 without cpsid/cpsie. No callers (dead). [sure] |
| 0x425c | wr_nolock | same as 0x4212 without cpsid/cpsie. Called from ISRs: 0x1d2 (DMA ISR ack), 0x27a2 (spm_irq_b3: SPM SW_INT_CLEAR), 0x3d82 (ASYS IRQ clear, AFE 0x112207c0). So ISRs spin on the flag too. [sure] |

pseudo-C:
```c
u32 rd(volatile u32 *a) {                 /* 0x41e6 */
    u32 v1, n = 0;
    __disable_irq();
    do {
        while (CMSYS[0x30]) ;             /* 0x41ee, no timeout */
        v1 = *a;
        while (CMSYS[0x30]) ;             /* 0x41fa, no timeout */
    } while (*a != v1 && ++n < 100);
    __enable_irq();                        /* unconditional cpsie */
    return v1;
}
void wr(volatile u32 *a, u32 v) {         /* 0x4212 */
    __disable_irq();
    for (int i = 0; i < 3; i++) { while (CMSYS[0x30]) ; *a = v; }   /* 0x4218/0x4220/0x4228 */
    __enable_irq();
}
```
Every SPM/TOPCKGEN/APMIXED/DRAMC/AFE/DMA access goes through these. Accesses that do NOT
(direct ldr/str): CMSYS+0x0c/+0x10/+0x14/+0x18/+0x1c/+0x20/+0x3c/+0x40/+0x44, NVIC, the AFE
ISR status read at 0x1a32 (AFE 0x112203a4), dead test code 0x19a4.

Consequence: if the flag is left at 1 (the microcode path that does not clear it, see
pm-mt8590.c "ulp_flag_left"), the CM4 stops dead in the first rd()/wr() with IRQs masked
and never wakes the A7s. Also note rd()/wr() re-enable IRQs unconditionally on exit.

---------------------------------------------------------------------------------------
## 2. Registers touched outside the AFE

### SPM (SoC 0x10006000) [sure for addresses; names from pm-mt8590.c]
| SoC addr | name | use |
|---|---|---|
| 0x10006380 | SPM_PCM_REG0_DATA | read only, printed as "DRAM_CLK:0x%x" in DRAM wake (0x4608) |
| 0x1000639c | SPM_PCM_REG7_DATA | read only, printed as "SPM_CR:0x%x" (0x464c) |
| 0x100063e4 | SPM_PCM_SW_INT_CLEAR | spm_irq_b3 writes 8 (bit 3) via wr_nolock (0x279e) |
| 0x1000660c | SPM_PWR_STATUS | bit 2 = DDRPHY powered, bit 12 = CA7 (cluster) powered. Read in 0x4554, 0x4562, 0x45d2, 0x45ea, 0x468a |
| 0x10006b04 | SPM_PCM_SRC_REQ | bit 0 = CM4's DDR request: RMW set in DRAM wake (0x4620-0x462e), RMW clear in DRAM sleep (0x46a8-0x46b6), through rd()/wr() |

### CMSYS (SoC 0x11018000; CM4 0x40000000)
| off | access | meaning |
|---|---|---|
| +0x00 | (A7 only) | REG00 bit0 CPU reset release (lp-pcm.c) [sure, A7 side] |
| +0x08 | (A7 only) | REG02 bit0 CPU clock enable [sure, A7 side] |
| +0x0c | RMW set | main() sets bit5 (0x4484, before NVIC-enabling IRQ12) and bit4 (0x4498, after enabling IRQ28). Same in dead helpers 0x4288 (bit5) / 0x427a (bit4). Meaning unknown; [infer] interrupt routing enables for the SPM IRQ / soft IRQ |
| +0x10 | RMW clear bit0 | wakeup_CA7 0x457a: `CMSYS[0x10] &= ~1` = assert the CM4->SPM wake (SPM wake source CM4SYS, bit 23). Lines are active-low: A7 clears bit2 to raise soft0 (IRQ28) at the CM4 (lp-pcm.c lp_cmd). [sure for the writes, infer active-low] |
| +0x14 | write 1 / 4 | "set" alias of +0x10 [infer]: wakeup_CA7 writes 1 (0x45c4) to drop its wake request; soft0_isr writes 4 (0x2774) to re-arm soft0 (the A7's lp_cmd polls +0x10 bit2 back at 1). Writing 4 here cannot be a plain write of +0x10 or it would clear bit0, so it must be W1S. |
| +0x18 | RMW | per-IRQ sense/polarity config from a byte table at RAM 0x20018148; helpers 0x4296/0x42b8 have no callers (dead). |
| +0x1c | write 1<<n | IRQ n pending/status clear (W1C) [infer], done at the end of every ISR, and by 0x42d8(n) before enabling IRQ n (used for IRQ7 at 0x22e0). |
| +0x20 | RMW-free | HW semaphore (vendor CM4_SEMPHORE_REG 0xF1018020: lock = write msk until read&msk). Firmware lock 0x41b4 (write 1, loop `while(!(r&1))` at 0x41c2, no timeout) / unlock 0x41d0 (write 1) exist but have NO callers. Not used. |
| +0x30 | read | DPIDLE flag, §1 |
| +0x3c | RMW | 32-bit timer control: bit0 enable, bit1 (0x4306, cleared in start), bit4 (0x435e, set in start), bit8 set in start and in the IRQ29 ISR ([infer] clear/ack). Only live user: IRQ29 ISR 0x4386. |
| +0x40 | write | timer reload ("32 bit tmr auto reload set"), 0x4318, dead |
| +0x44 | rd/wr | timer counter ("32 bit tmr counter set"), 0x432c/0x43a0/0x43a8/0x43ea, dead |

### TOPCKGEN (SoC 0x10000000) — CM4 clocks while the A7s are off [sure for values]
| SoC addr | field | entering low power (0x285e-0x2894) | waking (0x2b4e-0x2b88) |
|---|---|---|---|
| 0x10000204 CLK_SCP_CFG_1 | bit0 | set | clear |
| 0x10000040 CLK_CFG_0 | [2:0] axi_sel | =1 | =4 |
| 0x100000e0 CLK_CFG_14 | [19:16] cmsys_sel | =0 (26 MHz) | =2 (UNIVPLL1_D2 312 MHz per vendor lp-audio.c) |
Linux/vendor restore after deep idle: axi_sel=1, SCP_CFG_1 bit0=1, cmsys_sel=0, UNIVPLL on.
[infer] axi_sel 4 is the faster AXI source the CM4 wants while it runs alone; value 1 is
the A7's normal value (SYSPLL1_D2). Not verified against a mux table.

### APMIXED UNIVPLL (SoC 0x10209220 CON0, 0x1020922c PWR_CON0) — only if lp_info+0x54
(LP_UNIVPLL_KEEP) == 0 [sure]
- off (0x289c-0x28dc): CON0 &= ~BIT(24) (OUT_EN); CON0 &= ~BIT(0) (EN); PWR_CON0 |= BIT(1) (ISO); PWR_CON0 &= ~BIT(0) (PWR_ON).
- on (0x2ae4-0x2b4a): PWR_CON0 |= BIT(0); delay 26 iterations; PWR_CON0 &= ~BIT(1); CON0 |= BIT(0); delay 520 iterations; CON0 |= BIT(24).
  Delays are `ctx[0x20]++` loops (0x2af8, 0x2b2e) — bounded, ≈1 µs / ≈20 µs at 26 MHz, matching the vendor's udelay(1)/udelay(20).

### DRAMC_NAO (SoC 0x1020e000)
- 0x1020e3b8 bit 16: read only. [infer] DRAMC SPCMDRESP.SREF_STATE (DRAM in self-refresh);
  the "exit SR." string after waiting for it to clear supports this.

### AP DMA (SoC 0x11000080 + ch*0x80, ch 0/1) — not power, but has a poll
- +0x00 written 0 (INT flag clear, DMA ISR 0x1d2), +0x08 EN (start writes 1 at 0x312;
  polled), +0x14 stop (write 1, poll +0x08 == 0, write 0) at 0x324-0x33e and 0x4b8-0x4d4.

### NVIC / SCB
- ISER 0xe000e100: main 0x447a-0x4496 enables IRQ0 (DMA), IRQ12 (SPM), IRQ28 (soft0);
  audio_start 0x22e4 enables IRQ7 (ASYS). Main loop 0x2cf8 re-enables IRQ28.
- ICER 0xe000e180: audio_stop 0x2382 disables IRQ7; main loop 0x2ba0 disables IRQ28 for
  the duration of the copy.
- SCB->SCR (0xe000ed10) never written: SLEEPDEEP=0, SLEEPONEXIT=0. SysTick registers
  (0xe000e010..) never written. No priorities set (all 0, no nesting). [sure]

---------------------------------------------------------------------------------------
## 3. Vector table / interrupt lines (from cm4.bin word 0..47)

Reset 0x4168 -> SystemInit 0x42f2 (empty) -> C init 0xc0 -> main 0x4464. Faults: `b .`.
| IRQ | handler | enabled? | does |
|---|---|---|---|
| SysTick | 0x42f4 | never configured | print "sys tick happen!", [0x20018140]++ |
| 0, 1 | 0x4404 | IRQ0 yes | dma_done=[0x20018144]=1; 0x1bc: wr_nolock(DMA ch INT flag,0); CMSYS[0x1c]=1 (bit0 only, also for IRQ1) |
| 6 | 0x4416 | no | AFE ISR 0x1a2e (prints status bits); CMSYS[0x1c]=0x40 |
| 7 | 0x4424 | while playing | asys_isr 0x2778: ack ASYS IRQ (wr_nolock AFE 0x112207c0); if lp_info.cm4_state(0x44)!=0 ctx[8]=1 (work pending) else print "cm4_state is IDLE!"; CMSYS[0x1c]=0x80 |
| 8 | 0x4432 | no | CMSYS[0x1c]=0x100 |
| 12 | 0x444c | yes | spm_irq_b3 (§6); CMSYS[0x1c]=0x1000 |
| 28 | 0x443c | yes (masked during copy) | soft0_isr 0x2722 (§8); CMSYS[0x1c]=0x10000000 |
| 29 | 0x4386 | no (only dead 0x43a8 enables it) | CMSYS[0x3c]|=0x100; print "over time happen!"; CMSYS[0x1c]=0x20000000 |
| others | 0x4180 | - | `b .` |

---------------------------------------------------------------------------------------
## 4. DRAM wake — 0x45ea (callers: 0x264e in the copy 0x25d4, 0x2b8c in the wake path)

```c
int dram_wake(void)                                   /* 0x45ea */
{
    if (rd(PWR_STATUS) & BIT(2) &&                    /* DDRPHY on and */
        !(rd(DRAMC_NAO_3B8) & BIT(16)))               /* not in self-refresh */
        goto out;                                     /* nothing to do: SRC_REQ NOT touched */
    printf("wDDRw+req(%x), DRAM_CLK:0x%x", rd(PWR_STATUS), rd(SPM_PCM_REG0_DATA));
    wr(SRC_REQ, rd(SRC_REQ) | BIT(0));                /* 0x4620..0x462e */
    printf("wDDRw-req(%x)", rd(PWR_STATUS));
    while (!(rd(PWR_STATUS) & BIT(2))) ;              /* 0x4640..0x464a  NO TIMEOUT */
    printf("wDDRw-req(%x), SPM_CR:0x%x.", rd(PWR_STATUS), rd(SPM_PCM_REG7_DATA));
    while (rd(DRAMC_NAO_3B8) & BIT(16)) ;             /* 0x4664..0x466e  NO TIMEOUT */
    printf("wDDRw-req(%x), exit SR.", rd(PWR_STATUS));
out:
    return (rd(PWR_STATUS) >> 2) & 1;                 /* ignored by both callers */
}
```
Note the early exit: when the DRAM is already up the CM4 does NOT raise SRC_REQ[0].
It therefore copies from DRAM with no request of its own whenever the A7s had the DRAM
up — the race that pm-mt8590.c works around (the microcode sets SRC_REQ[0] itself on
entry, §6, and Linux preserves bit 0 across deep idle).

## 5. DRAM sleep — 0x468a (caller 0x28e8, low-power entry)

```c
int dram_sleep(void)                                   /* 0x468a */
{
    if (rd(PWR_STATUS) & BIT(2)) {                     /* only if DDRPHY is on */
        printf("sDDRs+req(%x)", rd(PWR_STATUS));
        wr(SRC_REQ, rd(SRC_REQ) & ~BIT(0));            /* 0x46a8..0x46b6 */
        printf("sDDRs-req(%x)", rd(PWR_STATUS));
        for (;;) {                                     /* 0x46c8..0x46de  NO TIMEOUT */
            if (rd(PWR_STATUS) & BIT(12)) break;       /* A7s on: DDR stays, give up */
            if (!(rd(PWR_STATUS) & BIT(2))) break;     /* DDRPHY off: done */
        }
    }
    return !((rd(PWR_STATUS) >> 2) & 1);               /* 1 = DDR off; ignored by caller */
}
```
If DDRPHY is already off SRC_REQ[0] is left as is. The loop only ends when the SPM acts
(powers DDRPHY down, or brings the A7s up). If the SPM misses the request drop, the CM4
spins here forever, holding the LP_MODE Peterson region (§9) — the hang our patch broke.

## 6. spm_irq_b3 — IRQ12, handler 0x444c

```c
void irq12(void) {                                     /* 0x444c */
    printf("[CM4]%s()", "spm_irq_b3");
    wr_nolock(SPM_PCM_SW_INT_CLEAR, BIT(3));           /* 0x279e -> 0x425c, spins on flag */
    CMSYS[0x1c] = BIT(12);
}
```
It records nothing: it only ends the main loop's WFI so the loop re-reads LP_MODE and
PWR_STATUS. Source (microcode pcm_ultra_dpidle, word indices; call target = imm>>5):
- words 207-210 = subroutine "flag_clear" (0x11018030 = 0), called as c0c019e0;
  words 212-215 = "flag_set" (0x11018030 = 1), called as c0c01a80. [sure]
- main path: 328 flag_set, 330 call 0x1b20 (INFRA 0x10002058/0x1000206c bit31), 340
  flag_clear, 343-348 read SRC_REQ, set bit 0 (a1400405: bit index = insn[19:15] = 0),
  write back, 349 SW_INT_SET(0x100063e0) = 8 -> CM4 IRQ12, 350-353 wait for a wake event;
  after wake 357 flag_set ... 473 flag_clear, 483 SW_INT_SET = 1, 494 = 2 (to the A7).
- APSRC-wake vector (word 8): flag_set first, flag_clear at 81; APSRC-sleep vector
  (word 87): reads SRC_REQ bit 0 (90-91), flag_set at 106, flag_clear at 143.
[infer: the set-bit opcode decoding and the APSRC <-> SRC_REQ[0] link are inferred from
the bit-field pattern a1xx/81xx pairs and the vendor comment "ddrphy mtcmos can be
off/on by src_req[0]; send cm4's irq#12 when dpidle enters".]
So the flag is up while the SPM itself is transitioning (entry until word 340, wake from
357 to 473, and inside the DDR on/off vectors), and down while the cluster sleeps.

## 7. wakeup_CA7 — 0x4562 (caller 0x2904)

```c
int wakeup_CA7(void)                                   /* 0x4562 */
{
    int n = 10000;
    if (!(rd(PWR_STATUS) & BIT(12)))
        CMSYS[0x10] &= ~BIT(0);                        /* direct RMW, no flag wait: raise wake */
    while (!(rd(PWR_STATUS) & BIT(12))) {              /* 0x458e..0x45ac  NO EXIT */
        n--;
        printf("[CM4]%s()", "wakeup_CA7");
        if (n == 0) printf("[CM4]%s timeout", "wakeup_CA7"); /* message only, keeps looping */
    }
    if (rd(PWR_STATUS) & BIT(12)) {                    /* re-read */
        printf("[CM4]%s(clear)", "wakeup_CA7");
        CMSYS[0x14] = 1;                               /* drop the wake request (W1S of +0x10 bit0) */
    }
    return (rd(PWR_STATUS) >> 12) & 1;                 /* ignored */
}
```
Exact "timeout" semantics: n starts at 10000, decremented once per poll; "%s timeout"
(string 0x4704) is printed when n hits exactly 0 and the loop continues; it is printed
again only after n wraps through 2^32. There is no way out but bit 12.
Edge: if bit 12 drops between the loop exit and the re-read, +0x14 is never written and
the wake line stays asserted. Edge: the +0x10 RMW can race with the A7 clearing bit 2
(soft0) — the CM4 could write back bit2=1 and lose a command.
Called with the LP_MODE region held (§9). Then the main loop sets LP_MODE = 0 itself.

0x4554 ca7_is_on(): `return (rd(PWR_STATUS) >> 12) & 1;` (caller 0x2846).
0x45d2 ca7_is_off(): two reads, `return 1 & ~(pwr >> 12);` — no callers.

## 8. soft0 (A7 -> CM4 command) — IRQ28, soft0_isr 0x2722

```c
void soft0_isr(void) {                                 /* 0x2722, via 0x443c */
    u32 cmd = lp_info->cmd;                            /* 0x20000000 */
    printf("[CM4]%s() cmd=%u", "soft0_isr", cmd);
    switch (cmd) {
    case 1: audio_start(lp_info, 0); break;            /* 0x201e, playback */
    case 2: audio_stop(lp_info, 0);  break;            /* 0x2314 */
    case 3: audio_start(lp_info, 1); break;            /* capture */
    case 4: audio_stop(lp_info, 1);  break;
    }
    lp_info->cmd = 0;
    CMSYS[0x14] = BIT(2);                              /* re-arm soft0 (A7 polls +0x10 bit2) */
    CMSYS[0x1c] = BIT(28);                             /* in 0x443c */
}
```
audio_start sets ctx[0x34]=1 (skip the next WFI) and cm4_state (lp_info+0x44) = 1/2;
audio_stop sets state 0 and ctx[0x38]=1 ("audio has already ever occur stopped").
IRQ28 is masked (ICER) from 0x2ba0 to 0x2cf8 (the copy), so a command waits for that.

## 9. Main loop and the CM4's own sleep — 0x27a6 (from main 0x4464 -> 0x44a0)

Peterson regions in lp_info (CM4 = index 1, takes turn=1 and waits while turn==1 &&
other's flag): MODE region turn@+0x04 (byte write), flag_AP@+0x08, flag_CM4@+0x0c;
APPL region turn@+0x28, flag_AP@+0x2c, flag_CM4@+0x30 (taken in 0x1fa8).

```c
void main_loop(void)                                   /* 0x27a6 */
{
    memset(lp_info, 0, 0x58); ctx->test_cnt = 0; prev_avl = prev_appl = 0;
    for (;;) {
        __disable_irq();
        if (lp_info->cm4_state == 0) {                 /* idle */
            printf("cm4 state is idle"); prev_avl = prev_appl = 0;
            __WFI(); __enable_irq(); continue;          /* 0x2820: wakes on IRQ28 cmd */
        }
        __enable_irq();
        get_avail(lp_info, &avl, &appl);                /* 0x1fa8, APPL region; spin 0x1fd4 */
        low_mark = 2 * ctx->chunk;                      /* chunk = 128 KiB or size/48*16 */
        printf("hw_avl=...");
        enter_region(MODE);                             /* 0x2832..0x283e, NO TIMEOUT */
        if (lp_info->mode == 1 && !ca7_is_on()) {       /* LP_MODE_LOWPOWER and A7s off */
            printf("receive LP_MODE_LOWPOWER and CA7-OFF"); lp_info->mode = 2;
        }
        if (lp_info->mode == 2) {
            SCP_CFG_1 |= 1; CLK_CFG_0.axi = 1; CLK_CFG_14.cmsys = 0;   /* 26 MHz */
            if (!lp_info->univpll_keep) univpll_off();
            printf("dram goes to sleep");
            dram_sleep();                               /* 0x468a, spin 0x46c8 */
            if (lp_info->draining ? (avl > prev_avl && appl == prev_appl)
                                  : (avl < low_mark)) {
                wakeup_CA7();                           /* 0x4562, spin 0x458e */
                lp_info->mode = 0;
            }
        }
        leave_region(MODE);                             /* 0x290c */
        printf("---- cm4 goes to wfi ----");
        __disable_irq();
        if (ctx->skip_wfi /*0x34*/) ctx->skip_wfi = 0;
        else if (!ctx->work /*0x08, set by asys_isr / copy*/) __WFI();   /* 0x2934 */
        __enable_irq(); __ISB();
        ctx->work = 0; ctx->test_cnt++;
        printf("---- cm4 is awake, test_cnt=%u ----");
        ctx->busy /*0x30*/ = 1;
        enter_region(MODE);                             /* 0x2acc..0x2ad8, NO TIMEOUT */
        if (lp_info->mode == 2) {
            if (!lp_info->univpll_keep) univpll_on();
            CLK_CFG_14.cmsys = 2; CLK_CFG_0.axi = 4; SCP_CFG_1 &= ~1;
            dram_wake();                                /* 0x45ea, spins 0x4640/0x4664 */
            printf("dram is awake");
        }
        leave_region(MODE);                             /* 0x2b98 */
        prev_avl = avl; prev_appl = appl;
        NVIC->ICER = BIT(28);
        if (ctx->stopped /*0x38*/) { ctx->stopped = 0; printf("audio has already ever occur stopped"); }
        else copy_chunk();                              /* 0x25d4 -> dram_wake + 0x23aa DMA */
        NVIC->ISER = BIT(28); ctx->busy = 0;
    }
}
```
CM4 sleep: plain WFI (SLEEPDEEP never set), entered with PRIMASK=1 so a pending enabled
IRQ ends it and runs after `cpsie`. Wake sources = NVIC-enabled lines: IRQ0 (DMA done),
IRQ7 (ASYS period, while playing), IRQ12 (SPM entered deep idle), IRQ28 (A7 command,
not during the copy). In mode 2 the CM4 sleeps at 26 MHz with DRAM released and (unless
univpll_keep) UNIVPLL off; it is woken by the ASYS IRQ for the next period.

---------------------------------------------------------------------------------------
## 10. Timers

- SysTick: handler only (0x42f4); never programmed -> never fires. 0x42ea stores
  12000000 (0xb71b00) into [0x2001813c] (a "core clock" variable), no callers.
- CMSYS 32-bit timer (+0x3c/+0x40/+0x44, IRQ29): helpers 0x4306 (ctrl bit1 = arg),
  0x4318 (reload), 0x432c (counter), 0x4340 (ctrl bit0 = arg), 0x435e (ctrl bit4 = arg),
  0x4370 (read ctrl), 0x4378 (ctrl |= bit8), 0x43a0 (read counter),
  0x43a8 start(count): ISER=BIT(29); counter=count; ctrl|=0x100; ctrl&=~2; ctrl|=0x10; ctrl|=1,
  0x43ea stop(): ctrl&=~1; return counter. None has a caller (dead). The firmware uses
  NO time base: no waits are timed, only counted iterations.

---------------------------------------------------------------------------------------
## 11. Every polling loop (address, exit condition, bound)

Unbounded on hardware state (the bug class):
| loop | in | exits when | IRQs |
|---|---|---|---|
| 0x41ee / 0x41fa | rd() | CMSYS+0x30 == 0 | masked |
| 0x4218 / 0x4220 / 0x4228 | wr() | CMSYS+0x30 == 0 | masked |
| 0x4260 / 0x4268 / 0x4270 | wr_nolock (ISRs) | CMSYS+0x30 == 0 | in ISR |
| 0x423a / 0x4246 | rd_nolock (dead) | flag == 0 | - |
| 0x41ac | wait_flag_clear (from 0x2e48, 0x3d04) | flag == 0 | masked by caller |
| 0x4640 | dram_wake | PWR_STATUS bit2 == 1 | (masked inside rd) |
| 0x4664 | dram_wake | DRAMC 0x1020e3b8 bit16 == 0 | |
| 0x46c8 | dram_sleep | PWR_STATUS bit12 == 1 or bit2 == 0 | |
| 0x458e | wakeup_CA7 | PWR_STATUS bit12 == 1 (the "timeout" is a print only) | |
| 0x2832 / 0x2ac2 | main loop, MODE region | turn != 1 or lp_info+0x08 (A7 flag) == 0 | |
| 0x1fd4 | get_avail, APPL region | turn(+0x28) != 1 or +0x2c == 0 | |
| 0x256e-0x257c, 0x25c0-0x25d0 | copy 0x23aa, WFI loop | dma_done [0x20018144] != 0 or cm4_state == 0 (IRQ28 is masked here, so in practice only DMA done) | WFI |
| 0x32e, 0x4c2 | DMA stop / init | DMA ch +0x08 == 0 | |
| 0x41c2 | HW semaphore lock (dead) | CMSYS+0x20 bit0 | |
| 0x2820 | idle state | cm4_state != 0 (WFI loop, by design) | WFI |

Bounded / converging: 0x420a, 0x4256 (rd retry ≤100); 0x2e48-0x2e60 and 0x3d04-0x3d1c
(re-read an AFE memif pointer ≤10 times until inside AFE SRAM 0x112a0000+0x20000, each
try preceded by the unbounded flag wait); 0x3f80 (read AFE 0x112207cc twice until two
24-bit reads agree — no bound, converges if the counter is sane); 0x2af8, 0x2b2e (26 /
520-iteration delays); 0x13cc, 0x13ee (100,000,000-iteration delays, AFE test code);
C runtime / memset / memcpy / printf loops.

Terminal (by design): 0x2682, 0x26be, 0x26fa (copy assert: `wfi; b .` — WFI returns,
loops forever); `b .` at 0x5ce, 0x5f0, 0x620, 0x652, 0x68c, 0x698, 0x772, 0x796, 0x1644,
0x1966, 0x1992, 0x4170-0x4180, 0x47f4; test loops 0x162c, 0x1a1e (dead test code 0x19a4).
printf (0x47f8 -> 0x4cc8) outputs through a no-op putc (0x47e6 `bx lr`): no UART polling.

---------------------------------------------------------------------------------------
## 12. The protocol, as both sides must follow it (inferred)

Shared state: lp_info (SRAM 0x20000000 CM4 / bitstream SRAM A7) with two Peterson
regions; CMSYS+0x30 flag; CMSYS+0x10/+0x14 soft lines; SPM SRC_REQ[0]; PWR_STATUS.

A7 -> deep idle (pm-mt8590.c mt8590_ultra_dpidle):
1. only if the CM4 has > 2 chunks queued (otherwise it will loop the ring, it never
   wakes the A7s from above the mark);
2. CMSYS+0x30 = 1 BEFORE touching SPM registers the CM4 also uses (SRC_REQ): it freezes
   every CM4 register access, so the SRC_REQ RMW is atomic w.r.t. the CM4;
3. keep SRC_REQ[0] as the CM4 has it (the vendor wrote 0 — that took the DDR from a CM4
   mid-copy);
4. load + kick the microcode, then set LP_MODE=1 under the MODE region, then WFI.
SPM: (flag stays 1 through its entry) -> clears the flag, sets SRC_REQ[0], raises CM4
IRQ12 (SW_INT 3), sleeps waiting for wake events (CM4SYS among them).
CM4 (next loop pass, after IRQ12/ASYS wake): under the MODE region, LP_MODE==1 and
PWR_STATUS[12]==0 -> mode 2: clocks to 26 MHz, UNIVPLL off, SRC_REQ[0]=0 and wait for
DDRPHY off (or the A7s back); WFI. Each ASYS period: clocks up, SRC_REQ[0]=1, wait DDRPHY
on + self-refresh exit, copy a chunk by DMA, then mode-2 again: DRAM released.
When its queued data < 2 chunks (or draining and no progress): wakeup_CA7 = CMSYS+0x10
bit0 low until PWR_STATUS[12], then CMSYS+0x14=1; LP_MODE=0.
SPM: flag=1 while restoring, flag=0, SW_INT to the A7. A7: if CMSYS+0x30 still 1, clear
it; set LP_MODE=0 under the region (the CM4 may already have); restore UNIVPLL, axi_sel=1,
SCP_CFG_1 bit0, cmsys_sel=0; put back its own SRC_REQ bits keeping bit0.

Invariants a rewrite must keep / fix:
- every wait above needs a bound and a recovery (re-request, or wakeup_CA7, then retry);
- never hold a Peterson region across an unbounded wait (the A7 takes it in set_mode
  during its exit path);
- never spin on CMSYS+0x30 with IRQs masked or inside an ISR; and do not trust the flag
  to drop (the microcode can leave it up);
- raise SRC_REQ[0] whenever reading DRAM, even if the DDR is up right now (the original
  skips it), and keep it until the copy (DMA) is done;
- wake line: assert by clearing +0x10 bit0, release by writing 1 to +0x14 — always
  release, even if PWR_STATUS[12] fell again; avoid RMW on +0x10 (use a W0C/W1S alias if
  one exists — unknown).

---------------------------------------------------------------------------------------
## 13. Unsure
- CMSYS +0x0c bits 4/5, +0x14 being a W1S alias, +0x1c being W1C, +0x18 meaning, timer
  bit meanings: inferred from usage only.
- axi_sel value 4 meaning; SCP_CFG_1 bit0 meaning.
- DRAMC 0x1020e3b8 bit16 = self-refresh state (inferred from the strings).
- Microcode decoding (bit field insn[19:15], call target imm>>5, APSRC vector <-> SRC_REQ[0])
  is pattern-based, not from an ISA reference.
- PWR_STATUS bit2 = DDRPHY, bit12 = CA7 cluster: taken from the brief + firmware strings.
