# CM4 audio firmware: control flow and the A7<->CM4 protocol

Source: /home/arsene/walkman/out/cm4/cm4.bin (armcc/armlink image, Thumb-2, loads at CM4 0x0).
All addresses are CM4 addresses unless marked "SoC". Peripheral rule: CM4 0x5xxxxxxx = SoC 0x1xxxxxxx.
CM4 0x60000000.. = DRAM SoC 0x80000000.. (see map_to_*). 0x40000000 = CM4-local CMSYS
control block (Linux's CMSYS SoC 0x11018000 window, at least +0x10 is the same register).
The confidence tags are [sure] (read from the code), [likely] (inferred) and [guess].

---------------------------------------------------------------------------
## 0. Memory layout

| range | what |
|---|---|
| 0x00000000-0x000000bf | vector table (48 words) |
| 0x000000c0-0x0000019b | armcc `__main` / `__scatterload` / decompress / zero-init |
| 0x00000000-0x00005717 | code + rodata; scatter table at 0x566c-0x569b; compressed RW at 0x569c-0x5717 |
| 0x20000000-0x20000057 | **lp_info** (shared with Linux; SoC 0x11340000) |
| 0x2000fff0-0x2000fffb | Linux's patch counters (LP_WAKE_RETRIES/SLEEP_RETRIES/STAGE), not stock firmware |
| 0x20010000-0x20014fff | ZI: heap 0x20010000-0x20013fff, stack 0x20014000-0x20014fff (SP0 = 0x20015000) |
| 0x20018000-0x2001816b | RW data (decompressed from 0x569c) |
| 0x2001816c-0x20018387 | ZI (.bss) |
| 0x512a0000 (SoC 0x112a0000) | AFE SRAM, the playback ring of L bytes |

Scatter table at 0x566c, 3 entries of {src, dst, size, fn} [sure]:
```
{0x569c, 0x20018000, 0x16c,  0xfc  /* LZ decompress */}
{0x569c, 0x20010000, 0x5000, 0x158 /* zero fill: heap+stack */}
{0x5718, 0x2001816c, 0x21c,  0x158 /* zero fill: .bss */}
```
`__user_initial_stackheap` (0x4184): heap base 0x20010000, stack base 0x20015000, heap limit
0x20014000, stack limit 0x20014000.

---------------------------------------------------------------------------
## 1. Vector table and exception/IRQ handlers

All entries are `addr|1`. The NVIC IRQ number n is at vector 16+n.

| vec | IRQ | handler | behaviour | enabled? |
|---|---|---|---|---|
| 0 | - | SP=0x20015000 | | |
| 1 | Reset | 0x4168 | `blx 0x42f2` (SystemInit, empty `bx lr`), then `bx 0xc1` (`__main`) -> scatterload -> `main` 0x4464 | |
| 2-6 | NMI, HardFault, MemManage, BusFault, UsageFault | 0x4170..0x4178 | `b .` each | |
| 11, 12, 14 | SVC, DebugMon, PendSV | 0x417a, 0x417c, 0x417e | `b .` | |
| 15 | SysTick | 0x42f4 | printf "sys tick happen!", ++*(u32*)0x20018140 | never configured |
| 16 | IRQ0 | 0x4404 | *(u32*)0x20018144 = 1 (**DMA done flag**); call 0x1bc (APDMA driver ISR); W1C 0x4000001c = 1<<0 | **yes**, in main |
| 17 | IRQ1 | 0x4404 | same as IRQ0 (and it clears bit 0, not bit 1) | no |
| 22 | IRQ6 | 0x4416 | call 0x1a2e (vAfeISRHandler); 0x4000001c = 1<<6 | no |
| 23 | IRQ7 | 0x4424 | call **asys_isr** 0x2778; 0x4000001c = 1<<7 | **yes**, from audio_start to audio_stop |
| 24 | IRQ8 | 0x4432 | 0x4000001c = 1<<8 only | no |
| 28 | IRQ12 | 0x444c | printf "[CM4]spm_irq_b3()"; write32(SPM 0x500063e4, 8) via the no-cpsid accessor 0x425c; 0x4000001c = 1<<12 | **yes**, in main |
| 44 | IRQ28 | 0x443c | call **soft0_isr** 0x2722; 0x4000001c = 1<<28 | **yes**, in main (masked by the main loop while it copies) |
| 45 | IRQ29 | 0x4386 | CMSYS+0x3c |= 0x100; printf "over time happen!"; 0x4000001c = 1<<29 (32-bit timer) | no (0x43a8, which enables it, is dead code) |
| others | | 0x4180 `b .` (vectors 36-43 are 0) | | |

* NVIC priorities: nothing writes 0xE000E400 or SCB->SHPR, so **all IRQs are at priority 0**
  (no preemption between them) [sure: there is no such literal or immediate in the image].
* NVIC enable/disable: ISER 0xE000E100 and ICER 0xE000E180, single-bit writes only.
* 0x4000001c is the CM4-local **interrupt line clear** register (W1C, bit n = IRQ n). Every handler
  writes it *after* its body [likely]. 0x40000018 is per-line polarity/sense, set from a table
  at 0x20018148 (dead code 0x4296/0x42b8).
* 0x40000030 is the "A7s going" busy flag that every register accessor waits on.

Register accessors [sure]:
```c
u32 read32(u32 a)        /* 0x41e6: cpsid; up to 100 tries: wait CMSYS[0x30]==0, v=*a,
                            wait CMSYS[0x30]==0, stop when *a==v; cpsie; return v */
void write32(u32 a,u32 v)/* 0x4212: cpsid; 3 times { wait CMSYS[0x30]==0; *a=v; }; cpsie */
0x4234 / 0x425c          /* the same two without cpsid/cpsie (used from IRQ context) */
0x41a8                   /* wait CMSYS[0x30]==0 */
```
Dead helpers: 0x41b4 and 0x41d0 (a hardware semaphore at CMSYS+0x20, with its state at
0x20018138), 0x427a/0x4288 (CMSYS+0xc |= 0x10/0x20), 0x4306-0x43ea (the CMSYS+0x3c..0x44 timer),
0x1496 (a sine-test setup: the 12 calls to 0x10ae, which is AFE interconnect connect(in,out,on)),
0x2e40, 0x45d2.

---------------------------------------------------------------------------
## 2. Reset / init

`main` 0x4464 [sure]:
```c
int main(void) {
    uart_init();                        /* 0x47dc, empty stub */
    printf("CM4 CTP Enter\n");
    dma_init();                         /* 0x468: builds the APDMA channel table, once */
    *(u32*)0x20018144 = 0;              /* DMA done flag */
    NVIC_ISER0 = 1<<0;                  /* APDMA */
    CMSYS(0x40000000)[0x0c] |= 0x20;    /* [guess] routes an IRQ source to the CM4 */
    NVIC_ISER0 = 1<<12;                 /* SPM irq b3 */
    NVIC_ISER0 = 1<<28;                 /* soft0 = command doorbell from Linux */
    CMSYS[0x0c] |= 0x10;                /* [guess] same */
    cm4_audio();                        /* 0x27a6, never returns */
}
```
Note: the firmware never writes LP_CMD or the "ready" bit on its own at boot. Linux sees it ready
through CMSYS+0x10 bit 2 (soft0, active low), whose reset value must be 1.

---------------------------------------------------------------------------
## 3. lp_info (0x20000000, SoC 0x11340000) as the firmware uses it

| off | name | firmware access |
|---|---|---|
| 0x00 | LP_CMD | soft0_isr reads it, then **writes 0 (the ack)** after handling |
| 0x04 | MODE_REGION.turn | CM4 writes **a byte** (`strb`) 1 and reads a byte |
| 0x08 | MODE_REGION.interested[0] (AP) | CM4 reads |
| 0x0c | MODE_REGION.interested[1] (CM4) | CM4 writes 1/0 |
| 0x10 | LP_MODE | CM4 reads; writes **2** (internal "low power and A7s really off") and **0** (after wakeup_CA7) |
| 0x14 | BUF_BASE | read (physical DRAM address of the ring) |
| 0x18 | BUF_SIZE | read |
| 0x1c | HW_POINTER | **written**: by audio_start (=BUF_BASE) and after each copy (see §7); read by avail() |
| 0x20 | APPL_OFS | read under APPL_REGION |
| 0x24 | APPL_AT_END | read under APPL_REGION |
| 0x28/0x2c/0x30 | APPL_REGION turn / interested[0] / interested[1] | as for MODE_REGION |
| 0x34 | RATE | audio_start |
| 0x38 | CHANNELS | audio_start, every copy pass |
| 0x3c | BITWIDTH | audio_start, every copy pass |
| 0x40 | I2S_ID | audio_start: selects memif and slave fs |
| 0x44 | CM4_STATE | 0 idle, 1 playback, 2 capture. **Written by the CM4 only** (audio_start/stop); read everywhere |
| 0x48 | DRAINING | read: in the low-power wake decision and each copy pass |
| 0x4c | IRQ_ID | audio_start (u8, must be 8..23 = ASYS_IRQ1..16) |
| 0x50 | SLAVE_CLOCK | audio_start |
| 0x54 | UNIVPLL_KEEP | main loop: whether to turn UNIVPLL off/on |

At entry, cm4_audio **clears lp_info 0x00-0x57** (`0x4b92(0x20000000, 0x58)`, memclr).

Commands (LP_CMD) [sure]: 1 PLAYBACK_START, 2 PLAYBACK_STOP, 3 CAPTURE_START, 4 CAPTURE_STOP.
Any other value is just acked (cleared).

---------------------------------------------------------------------------
## 4. Peterson lock (enter_region), exact protocol

Region layout: `{ u32 turn; u32 interested[2]; }` at 0x04 (MODE) and 0x28 (APPL).
**AP = 0, CM4 = 1.** This is the classic Peterson algorithm with "turn = me" (the yielding form):
whoever wrote turn last waits.

CM4 side (inlined at 0x1fc6, 0x2804 and 0x2ab6) [sure]:
```c
r->interested[1] = 1;                 /* str  word at region+8 */
*(u8*)&r->turn  = 1;                  /* strb at region+0, no barrier */
while (*(u8*)&r->turn == 1 && r->interested[0] != 0)
    printf("[CM4]%s() waiting ...\n", "enter_region");
/* critical section */
r->interested[1] = 0;                 /* leave */
```
Linux/vendor side: interested[0]=1; turn=0; wait while (turn==0 && interested[1]); leave
interested[0]=0. The CM4 compares only the low byte of turn, so Linux must keep turn's upper bytes
0 (it writes 0 or 1 as words, which is fine). There are no DMB/DSB on the CM4 side (in-order core,
uncached SRAM). The CM4 never times out; its printf in the spin is slow.

---------------------------------------------------------------------------
## 5. Private state struct `g` at 0x200180a0 (0x3c bytes; the next object is at 0x200180dc)

RW init: `+0 = 0x18`, `+4 = 0x20000`, the rest 0 [sure].

| off | type | name | meaning / who writes |
|---|---|---|---|
| 0x00 | u8 | irq_id | ASYS irq id (8..23); 0x18 = none. audio_start / audio_stop |
| 0x01 | u8 | memif | AFE memif id: playback 1 (I2S_ID==0, DL1) or 2 (DL2); capture 10 or 11 [the names for 10/11 are a guess: UL1/UL2] |
| 0x04 | u32 | L | SRAM ring size = copy chunk = `SIZE>=0x60000 ? 0x20000 : SIZE/48*16` |
| 0x08 | u32 | work_pending | 1 = don't WFI. Set by asys_isr (when state!=0) and by cm4_dma's hold-back; cleared right after the WFI |
| 0x0c | u32 | draining | snapshot of lp_info DRAINING, taken each copy pass |
| 0x10 | u32 | irq_mask | 1 << (irq_id-8), for ASYS irq status clear |
| 0x14 | u32 | test_cnt | ++ on every wake (log only) |
| 0x18 | u32 | dram_avail | data (playback) / space (capture) in DRAM counted from g->dram_ptr, appl==ptr -> SIZE |
| 0x1c | u32 | frame_bytes | channels*bitwidth/8, clamped to [1,8] (8 for S32 stereo) |
| 0x20 | u32 | delay_cnt | volatile dummy that the busy-wait delay loops increment |
| 0x24 | u32 | dram_ptr | **physical** address of the next DRAM byte to read (playback) / write (capture) |
| 0x28 | u32 | sram_ptr | CM4 address in 0x512a0000..+L: the write pointer (playback) / read pointer (capture) |
| 0x2c | u32 | sram_hw | the AFE memif's current pointer, CM4 view (set to 0x512a0000 by audio_start) |
| 0x30 | u32 | busy | 1 from the wake until the end of the copy pass (write-only, for debug) |
| 0x34 | u32 | kick | set by audio_start: skip one WFI so the loop runs at once |
| 0x38 | u32 | stopped | set by audio_stop; the loop consumes it, skipping one copy pass |

Other globals: 0x20018144 DMA-done flag (IRQ0 sets it, cm4_dma clears it); 0x20018140 systick
count; 0x5434 (rodata) = 0, the APDMA channel used.

---------------------------------------------------------------------------
## 6. Command handling: soft0_isr (0x2722, NVIC IRQ28)

```c
void soft0_isr(void) {                         /* runs with IRQ priority 0, nothing nests */
    lp_info *lp = (lp_info*)0x20000000;
    printf("[CM4]%s() cmd=%u\n", "soft0_isr", lp->cmd);
    switch (lp->cmd) {
    case 1: audio_start(lp, 0); break;         /* return values ignored */
    case 2: audio_stop (lp, 0); break;
    case 3: audio_start(lp, 1); break;
    case 4: audio_stop (lp, 1); break;
    }
    lp->cmd = 0;                               /* ack */
    *(u32*)0x40000014 = 4;                     /* re-arm soft0: CMSYS+0x10 bit2 back to 1 [likely: +0x14 sets bits of +0x10] */
}   /* the vector wrapper then W1Cs 0x4000001c bit 28 */
```
Linux handshake (both drivers): wait until `LP_CMD==0 && (CMSYS+0x10 & BIT(2))`, write LP_CMD,
clear CMSYS+0x10 bit 2 (that raises IRQ28 at the CM4), wait until LP_CMD==0. Errors are **not
reported**: on failure LP_CMD is still cleared and CM4_STATE stays 0 (start) or unchanged (stop).
The main loop masks IRQ28 (ICER) during each copy pass, so a command waits for at most one
copy pass (several DMA transfers).

---------------------------------------------------------------------------
## 7. ASYS irq: asys_isr (0x2778, NVIC IRQ7)

```c
void asys_isr(void) {
    asys_irq_clear(g.irq_mask);                /* 0x3d7e */
    if (lp->cm4_state != 0) g.work_pending = 1;
    else printf("[CM4]%s()cm4_state is IDLE!\n", "asys_isr");
}
```
This is the copy clock. audio_start programs the ASYS irq to fire every (L - T) bytes of playback
(see §8), which is about how much SRAM has freed up since the last copy.

---------------------------------------------------------------------------
## 8. audio_start (0x201e) / audio_stop (0x2314)

```c
int audio_start(lp_info *lp, int capture) {
    printf("[CM4]%s()\n", "audio_start");
    if (lp->cm4_state != 0) { printf("...cm4 state(%d) is not idle"); return -16; }
    if (lp->size >= 0x60000) g.L = 0x20000;
    else { printf("warning: DRAM size(0x%08x) is less than MAX SRAM size * 3(0x%08x)", size, 0x60000);
           g.L = lp->size / 48 * 16; }        /* /48 via umull 0xaaaaaaab >>5, then <<4 */
    lp->hw_pointer = lp->buf_base;
    g.dram_ptr     = lp->buf_base;
    if (capture) {
        g.sram_ptr = 0x512a0000;
        g.memif    = lp->i2s_id ? 11 : 10;
    } else {
        u32 avail, appl;  avail_appl(lp, &avail, &appl);     /* 0x1fa8, takes APPL_REGION */
        u32 n = min(avail, g.L);
        printf("[CM4]%s() copy=0x%08x\n", "audio_start", n);
        memcpy_0x4ac4(0x512a0000, map_to_cm4_view(lp->buf_base), n);   /* CPU copy, not DMA */
        g.dram_ptr = lp->buf_base + n;
        g.sram_ptr = 0x512a0000 + n % g.L;
        g.memif    = lp->i2s_id ? 2 : 1;
    }
    u8 irq = lp->irq_id;
    if (irq < 8 || irq > 23) return -22;
    g.irq_id = irq;  g.irq_mask = 1 << (irq - 8);
    afe_power_on_memif(g.memif, 1);            /* 0x2e66 */
    u8 fs = lp->slave_clock ? (u8)(lp->i2s_id + 9) : rate_to_fs(lp->rate);
    /* rate_to_fs: 8000:0 12000:1 16000:2 24000:3 32000:4 48000:5 96000:6 192000:7 384000:8
       7350:16 11025:17 14700:18 22050:19 29400:20 44100:21 88200:22 176400:23 352800:24
       768000:25, anything else: 5 */
    struct memif_cfg c = template_0x5124;      /* 24 bytes: {u8 fs; u32 hd@4; u8 mono@0xb; u32 2@0xc;
                                                  u32 base=0x112a0000@0x10; u32 size@0x14} */
    c.fs = fs; c.hd = lp->bitwidth > 16; c.mono = (lp->channels == 1); c.size = g.L;
    int r = afe_memif_configurate(g.memif, &c);            /* 0x2f08 */
    if (r < 0) { printf("error: afe_memif_configurate return %d", r); return r; }
    g.sram_hw = 0x512a0000;
    afe_memif_enable(g.memif, 1);              /* 0x2eba */
    u32 k = (lp->channels > 1 ? 2 : 1) * (lp->rate > 96000 ? 2 : 1)
          * (lp->rate > 192000 ? 2 : 1) * (lp->bitwidth > 16 ? 2 : 1);
    u32 T = (k << 17) / 40;                    /* k*3276.8 bytes: margin (2*0x20000*k/80) */
    if (T >= g.L) { printf("error: too small dram size"); return -22; }
    struct irq_cfg ic = { .fs = fs, .count = (g.L - T) / lp->channels / (lp->bitwidth / 8) };  /* frames */
    cmsys_irq_clear(7);                        /* 0x42d8: 0x4000001c = 1<<7 */
    NVIC_ISER0 = 1 << 7;
    audio_irq_configurate(g.irq_id, &ic);      /* 0x3d86 */
    audio_irq_enable(g.irq_id, 1);             /* 0x3e8a */
    g.test_cnt = 0;
    lp->cm4_state = capture ? 2 : 1;
    g.kick = 1;
    return 0;
}
```
Notes: on an early error return, the memif may be left powered (no cleanup). For playback the first
fill is synchronous inside the ISR and uses the CPU (0x4ac4), not the APDMA.
For 16-bit stereo at 44.1 kHz with a 2 MiB ring: L = 0x20000, T = 6553, so the irq fires every
31130 frames, about 0.71 s.

```c
int audio_stop(lp_info *lp, int capture) {
    printf("[CM4]%s()\n", "audio_stop");
    if (!capture && lp->cm4_state != 1) { printf("warning: cm4 state(%d) is not playback"); return -22; }
    if ( capture && lp->cm4_state != 2) { printf("warning: cm4 state(%d) is not capture");  return -22; }
    audio_irq_enable(g.irq_id, 0);
    if (g.irq_id >= 8) asys_irq_clear(1 << (g.irq_id - 8));   /* 0x3d7e */
    else               afe_irq_clear (1 << g.irq_id);         /* 0x3d70 */
    NVIC_ICER0 = 1 << 7;
    afe_memif_enable(g.memif, 0);
    afe_power_on_memif(g.memif, 0);
    g.irq_id = 0x18;  g.irq_mask = 0;
    lp->cm4_state = 0;
    g.stopped = 1;
    return 0;
}
```

---------------------------------------------------------------------------
## 9. avail_appl (0x1fa8): the DRAM fill level against the published HW_POINTER

```c
int avail_appl(lp_info *lp, u32 *avail, u32 *appl_out) {
    u32 hw = lp->hw_pointer - lp->buf_base;          /* read BEFORE taking the lock */
    enter_region(&lp->appl_region, CM4);
    u32 appl = lp->appl_ofs;
    if (appl == 0 && lp->appl_at_end) appl = lp->size;   /* 0 means the end, not the start */
    *appl_out = appl;
    leave_region(&lp->appl_region, CM4);
    *avail = appl > hw ? appl - hw : appl + lp->size - hw;   /* appl == hw -> SIZE ("full") */
    return 0;
}
```
APPL_OFS is a byte offset (0..SIZE-1). APPL_AT_END matters only when APPL_OFS==0: 1 means the
application pointer stands at the ring's end (the ring has been written up to SIZE), 0 means its
start. Linux updates AT_END only when ofs==0.

---------------------------------------------------------------------------
## 10. HW_POINTER semantics [sure]

* audio_start: HW_POINTER = BUF_BASE.
* After each successful copy pass (n != 0):
  * **playback**: `HW_POINTER = BUF_BASE + ((g.dram_ptr - BUF_BASE - g.L) mod SIZE)`.
    So the published pointer is **the CM4's DRAM read position minus L** (one SRAM ring), which
    approximates the position being played, assuming the SRAM is full. It is *not* the copy
    position. (The current Linux driver's comments call it the copy position; they are off by L.)
  * **capture**: `HW_POINTER = g.dram_ptr` (no offset).
* The CM4's real position is private (g.dram_ptr, a physical address).
* Two different fill levels are used:
  * `avail` from avail_appl(), against the published HW_POINTER (≈ real data + L): used for the
    log line and the A7 wake decision;
  * `g.dram_avail` = APPL - (g.dram_ptr - BASE) mod SIZE, with equality -> SIZE: used to cap the
    copy.

---------------------------------------------------------------------------
## 11. cm4_audio main loop (0x27a6), exact

`lp = 0x20000000`, `mr = &lp->mode_region` (0x04). Callee-saved locals: prev_avail (r8) and
prev_appl (r9), both 0 at start; avail and appl on the stack.

```c
void cm4_audio(void) {
    memclr(lp, 0x58);
    g.test_cnt = 0;
    u32 prev_avail = 0, prev_appl = 0, avail, appl;
    for (;;) {
top:
        __disable_irq();
        if (lp->cm4_state == 0) {                         /* IDLE */
            printf("[CM4]%s() cm4 state is idle", "cm4_audio");
            prev_avail = prev_appl = 0;
            __WFI(); __enable_irq(); /* ISR runs here */ continue;   /* back to cpsid */
        }
        __enable_irq();

        avail_appl(lp, &avail, &appl);
        u32 thr = 2 * g.L;                                /* wake mark */
        printf("[CM4]%s() hw_avl=0x%08x(%u%%), thrshld=0x%08x(%u%%), size=0x%08x\n",
               "cm4_audio", avail, avail*100/size, thr, thr*100/size, size);

        enter_region(mr, CM4);
        if (lp->mode == 1 /*LOWPOWER*/ && !ca7_on() /*0x4554: PWR_STATUS(0x1000660c) bit12*/) {
            printf("receive LP_MODE_LOWPOWER and CA7-OFF");
            lp->mode = 2;
        }
        if (lp->mode == 2) {
            /* --- clocks down (SoC addresses) --- */
            rmw(0x10000204, |= 1);                        /* CLK_SCP_CFG_1 bit0 [name likely] */
            rmw(0x10000040, (v & ~7) | 1);                /* CLK_CFG_0 [2:0] = 1 (bus to 26 MHz) [likely] */
            rmw(0x100000e0, &= ~0xf0000);                 /* TOPCKGEN+0xe0 [19:16] = 0 */
            if (!lp->univpll_keep) {                      /* UNIVPLL off */
                rmw(0x10209220, &= ~(1<<24));             /* UNIVPLL_CON0 */
                rmw(0x10209220, &= ~1);                   /*   EN */
                rmw(0x1020922c, |= 2);                    /* UNIVPLL_PWR_CON0 ISO_EN */
                rmw(0x1020922c, &= ~1);                   /*   PWR_ON */
            }
            printf("dram goes to sleep");
            dram_sleep();                                 /* 0x468a */
            int wake = lp->draining
                ? (avail > prev_avail && appl == prev_appl)  /* published hw passed appl */
                : (avail < thr);
            if (wake) { wakeup_CA7(); /*0x4562*/ lp->mode = 0; }
        }
        leave_region(mr, CM4);

        printf("---- cm4 goes to wfi ----");
        __disable_irq();
        if (g.kick) g.kick = 0;
        else if (!g.work_pending) __WFI();
        __enable_irq(); __ISB();                          /* pending ISRs run here */

        g.work_pending = 0;
        printf("---- cm4 is awake, test_cnt=%u ----", ++g.test_cnt);
        g.busy = 1;

        enter_region(mr, CM4);
        if (lp->mode == 2) {
            if (!lp->univpll_keep) {                      /* UNIVPLL on */
                rmw(0x1020922c, |= 1);    delay(26);      /* PWR_ON; ~1 us */
                rmw(0x1020922c, &= ~2);                   /* ISO off */
                rmw(0x10209220, |= 1);    delay(520);     /* EN; ~20 us */
                rmw(0x10209220, |= 1<<24);
            }
            rmw(0x100000e0, (v & ~0xf0000) | 0x20000);
            rmw(0x10000040, (v & ~7) | 4);
            rmw(0x10000204, &= ~1);
            dram_wake();                                  /* 0x45ea */
            printf("dram is awake");
        }
        leave_region(mr, CM4);

        prev_avail = avail; prev_appl = appl;             /* the values from before the sleep */
        NVIC_ICER0 = 1 << 28;                             /* no commands during the copy */
        if (g.stopped) {
            g.stopped = 0;
            printf("audio has already ever occur stopped");
        } else {
            cm4_process_dma();                            /* inlined, §12 */
        }
        NVIC_ISER0 = 1 << 28;
        g.busy = 0;
    }
}
```
`delay(n)` = `for (i=n; i>0; i--) g.delay_cnt++;` (the CM4 runs on 26 MHz).

Mode behaviour:
* **MODE 0 (NORMAL)**, A7s on: no clock or DRAM handling; one copy per wake. Wakes come from
  the ASYS irq (or a command, the SPM irq, the APDMA irq: any IRQ ends the WFI and causes one
  pass). After a pass that held back (work_pending set by cm4_dma) it does not WFI: it **spins**
  through passes, printing each time, while the DRAM ring is nearly empty.
* **MODE 1 (LOWPOWER requested by Linux)**: has an effect only once PWR_STATUS bit 12 reads 0
  (A7s off). Then the CM4 itself sets MODE=2.
* **MODE 2** (CM4-internal, visible in lp_info): every pass drops the clocks and the DRAM before
  the WFI and raises them after it. The A7 wake test runs right after the DRAM sleep, before
  the WFI. Not draining: wake when the published avail < 2L, which means less than about L bytes
  of real data left past the CM4's position. Draining: wake when the published HW has passed
  APPL (avail went up, appl unchanged). After wakeup_CA7 the CM4 writes MODE=0, and so **after
  that WFI it does not restore the clocks or the DRAM** (MODE is no longer 2). Only cm4_dma's
  dram_wake() and the SPM/A7 resume bring them back. Note this for the rewrite.
* Linux writing MODE=0 itself (A7s back on) between the sleep half and the wake half has the same
  effect: the clocks stay down until Linux restores them (the vendor exported univpll_on() for
  that).
* Where they are called: dram_sleep and wakeup_CA7 only from the MODE-2 block above. dram_wake
  from the MODE-2 wake block and from cm4_dma before every non-empty copy (also in MODE 0).
  ca7_on (0x4554) only at the MODE 1 -> 2 check.
* wakeup_CA7 (0x4562), for reference: if PWR_STATUS bit12 == 0: CMSYS(0x40000000)+0x10 &= ~1
  (the wake request); poll bit12 forever (it prints on each poll, and "timeout" once after
  10000 polls); then write 1 to 0x40000014 (re-sets bit 0) [the semantics are another agent's].

---------------------------------------------------------------------------
## 12. cm4_process_dma (inlined at 0x2bc0-0x2cf4; __func__ literal at 0x2e18)

```c
u32 off = g.dram_ptr - lp->buf_base;
u32 a, ap;  avail_appl(lp, &a, &ap);                  /* only ap is used */
g.dram_avail = ap > off ? ap - off : ap + lp->size - off;
g.draining   = lp->draining;
g.frame_bytes = clamp(lp->channels * lp->bitwidth / 8, 1, 8);
u32 n = 0;
if (lp->cm4_state == 1) {                             /* playback: DRAM -> SRAM */
    u32 src = map_to_cm4_view(g.dram_ptr);
    u32 hw;  afe_memif_pointer(g.memif, &hw);         /* 0x3ce6, SoC address of AFE CUR */
    g.sram_hw = map_to_cm4_view(hw);
    n = cm4_dma(map_to_cm4_view(lp->buf_base), lp->size, &src,
                0x512a0000, g.L, &g.sram_ptr, g.sram_hw);
    if (n) {
        g.dram_ptr = map_to_ap_view(src);
        int o = g.dram_ptr - lp->buf_base - g.L;
        if (o < 0) o += lp->size; else if (o >= lp->size) o -= lp->size;
        lp->hw_pointer = lp->buf_base + o;
    }
} else if (lp->cm4_state == 2) {                      /* capture: SRAM -> DRAM */
    u32 dst = map_to_cm4_view(lp->hw_pointer);
    u32 hw;  afe_memif_pointer(g.memif, &hw);
    g.sram_hw = map_to_cm4_view(hw);
    n = cm4_dma(0x512a0000, g.L, &g.sram_ptr,
                map_to_cm4_view(lp->buf_base), lp->size, &dst, g.sram_hw);
    if (n) { g.dram_ptr = map_to_ap_view(dst); lp->hw_pointer = g.dram_ptr; }
}
printf("[CM4]%s() ret=0x%08x\n", "cm4_process_dma", n);
```

---------------------------------------------------------------------------
## 13. cm4_dma (0x25d4): how much is copied, and the hold-back

Signature: `u32 cm4_dma(u32 src_base, u32 src_size, u32 *src_ptr, u32 dst_base, u32 dst_size,
u32 *dst_ptr, u32 limit)`, all CM4 addresses. `limit` is the AFE's hardware pointer and lies in
whichever ring is the SRAM.
```c
u32 src_end = src_base + src_size, dst_end = dst_base + dst_size, n;
if (!(src_base <= *src_ptr && *src_ptr < src_end)) return 0;
if (!(dst_base <= *dst_ptr && *dst_ptr < dst_end)) return 0;
if (dst_base <= limit && limit < dst_end)             /* playback: free SRAM space */
    n = (limit < *dst_ptr ? limit + dst_size : limit) - *dst_ptr;    /* limit==ptr -> 0 */
else if (src_base <= limit && limit < src_end)        /* capture: SRAM data */
    n = (limit < *src_ptr ? limit + src_size : limit) - *src_ptr;    /* limit==ptr -> 0 */
else return 0;
if (!g.draining && n >= g.dram_avail) {               /* would reach the application pointer */
    n = g.frame_bytes < g.dram_avail ? g.dram_avail - g.frame_bytes : 0;   /* keep 1 frame back */
    g.work_pending = 1;                               /* loop again without WFI */
}
if (!n) return 0;
dram_wake();                                          /* 0x45ea, every time */
if (*src_ptr + n < src_end) {
    if (dma_copy(*src_ptr, dst_base, dst_size, *dst_ptr, n) != n) FATAL(556);
} else {                                              /* the source wraps (also when it ends exactly at src_end) */
    u32 a = src_end - *src_ptr;
    if (dma_copy(*src_ptr, dst_base, dst_size, *dst_ptr, a) != a) FATAL(564);
    u32 d2 = *dst_ptr + a;  if (d2 >= dst_end) d2 -= dst_size;
    if (dma_copy(src_base, dst_base, dst_size, d2, n - a) != n - a) FATAL(570);
}
*src_ptr += n; if (*src_ptr >= src_end) *src_ptr -= src_size;
*dst_ptr += n; if (*dst_ptr >= dst_end) *dst_ptr -= dst_size;
return n;
```
* Playback: n = the free SRAM space (AFE CUR - write ptr, mod L; 0 when they are equal). After
  audio_start's full fill the write pointer == the base == CUR, so the SRAM reads as "full".
  Capped at the DRAM data minus one frame unless DRAINING, so that the CM4's pointer never
  reaches APPL, which it would read as "full" again. **While draining there is no cap**: it
  copies past APPL (stale data; Linux sets silence_size = boundary, so it is silence).
* The cap applies the same way in capture (g.dram_avail is then the free DRAM space).

`dma_copy` (0x23aa): `u32 dma_copy(u32 src, u32 ring_base, u32 ring_size, u32 dst, u32 len)`.
Only the *destination* is a ring.
```c
if (!(ring_base <= dst && dst < ring_base + ring_size)) return 0;
if (len == 0) return 0;
if (len > ring_size) len = ring_size;
DMA_DONE = 0;                                          /* *(u32*)0x20018144 */
if (dst + len < ring_base + ring_size)
    apdma_start_0x35a(ap(src), ap(dst), len, 0, chan=*(u32*)0x5434 /*0*/);
else
    apdma_start_ring_0x3d6(ap(src), ap(dst), len, ap(ring_base), ap(ring_base)+ring_size, chan);
__disable_irq();
while (!DMA_DONE && lp->cm4_state != 0) { __WFI(); __enable_irq(); __disable_irq(); }
__enable_irq();
printf("[CM4]APDMA FINISH\n");
return len;                                            /* always len: the FATALs never fire */
```
(ap() = map_to_ap_view: the APDMA uses SoC addresses.) Since IRQ28 is masked during the pass,
`cm4_state != 0` cannot change here, so this wait ends only with the APDMA IRQ0.

map_to_cm4_view (0x2d40): `0x80000000 <= a < 0xd87a4000 -> a - 0x20000000`;
`0x11220000 <= a < 0x112c0000 -> a + 0x40000000`; otherwise log
"mapping has not been implemented for ap_addr" and return 0.
map_to_ap_view (0x2d0a) is the inverse (0x60000000.. -> +0x20000000; 0x51220000..0x512bffff ->
-0x40000000); otherwise log and return 0.

---------------------------------------------------------------------------
## 14. Fatal / assert paths

* cm4_dma FATAL(line): `printf("[CM4]%s() fatal error: line %d\n", "cm4_dma", line);
  printf("[CM4]assertion fail at line %d\n", line+1); for(;;) __WFI();` Interrupts stay
  enabled, but IRQ28 is masked (we are inside the pass), so commands are never acked again and
  Linux's lp_cmd times out. Lines 556/557, 564/565, 570/571. dma_copy always returns len, so
  these are unreachable.
* APDMA driver asserts (0x5bc.. etc.): `printf("ASSERT fail at line %d", n); b .` (a spin
  with no WFI). This is the other agent's area.
* The exception handlers are all `b .`.
* dram_wake/dram_sleep/wakeup_CA7 spin forever on the SPM status (the reason for Linux's cave
  patch at 0x4640/0x46c8 -> 0x5800/0x5860).

---------------------------------------------------------------------------
## 15. Quirks worth not copying (or copying on purpose) in a rewrite

1. HW_POINTER for playback lags the copy position by L. Linux's can_sleep/delay maths must agree
   with whatever the new firmware publishes.
2. avail_appl reads HW_POINTER outside the lock (harmless: only the CM4 writes it).
3. In MODE 2 the wake decision runs *after* the DRAM has been put to sleep, and a wake leaves
   the clocks down (§11).
4. In MODE 0, a nearly empty ring makes the loop spin without WFI (work_pending from the
   hold-back), printing on every pass.
5. `g.stopped` is not cleared by audio_start: a stop then start with no loop pass in between
   costs the first copy pass. That is harmless, since kick only skips one WFI.
6. The playback prefill in audio_start runs in the soft0 ISR with a CPU memcpy of up to 128 KiB.
7. Command errors are invisible to Linux, apart from CM4_STATE.
8. The turn byte store (`strb`) vs Linux's word store.
9. write32 writes every register 3 times (each after waiting CMSYS+0x30 == 0).
10. avail == SIZE when appl == hw: Linux must never let the CM4 reach APPL with a full ring
    pending. AT_END is the ofs==0 disambiguation.
