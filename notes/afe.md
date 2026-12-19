# CM4 firmware: audio hardware (AFE memif, ASYS IRQ, general DMA)

Source: /home/arsene/walkman/out/cm4/cm4.bin (CM4 address 0). Addresses below are CM4
code addresses unless they are registers. Register addresses are given as **CM4 view**
(SoC + 0x4000_0000) with the SoC address/name next to them.

Helper scripts (scratch only): /tmp/claude-1000/s/065966951502/scratchpad/re/dis.py
(disassembles a range and annotates literal-pool loads/strings), decomp.py (unpacks the
compressed .data), all.txt (full annotated listing).

---------------------------------------------------------------------------------------
## 0. Conventions and low-level helpers

### Register accessors (all AFE/GDMA/clock accesses go through these)
* `0x41e6 read32(addr)`: cpsid i; loop { wait `*(0x40000030)==0`; v1=*addr;
  wait `*(0x40000030)==0`; v2=*addr; if v1==v2 break; } (max 100 tries); cpsie i; return v1.
* `0x4212 write32(addr,val)`: cpsid i; **3x** { wait `*(0x40000030)==0`; `*addr=val` }; cpsie i.
  Each register write is issued three times.
* `0x4234` / `0x425c`: same as read32/write32 but without cpsid/cpsie. Used for
  ASYS_IRQ_CLR and the GDMA INT_FLAG clear inside ISRs.
* `0x41a8`: just `while (*(0x40000030)) ;`.
* `0x40000030` is a CMSYS register polled before every peripheral access (probably a
  bus-bridge busy flag). Not documented in the Linux tree. It is used everywhere, so keep it.
* There are no generic RMW helpers. Every read-modify-write is written out as
  read32, then BFI/BIC/ORR, then write32.

### Address translation (important)
`0x2d0a map_to_ap_view(cm4)`:
```c
if (cm4 - 0x60000000 < 0x587a4000) return cm4 + 0x20000000;   // DRAM: CM4 0x6000_0000.. = AP 0x8000_0000..
if (cm4 - 0x51220000 < 0x000a0000) return cm4 - 0x40000000;   // AFE regs+SRAM 0x1122_0000..0x112b_ffff
printf("mapping has not been implemented for cm4_addr"); return 0;
```
`0x2d40 map_to_cm4_view(ap)`: the inverse. AP [0x8000_0000, 0xd87a_4000) maps to ap-0x2000_0000,
and AP [0x1122_0000, 0x112c_0000) maps to ap+0x4000_0000. Anything else is an error and returns 0.
* The firmware keeps pointers in the CM4 view internally (DRAM 0x6xxx_xxxx, AFE SRAM 0x512a_xxxx).
* The GDMA is programmed with AP/physical addresses: it converts every address with map_to_ap_view.
* The memif BASE/END registers get the SoC physical address (0x112a_0000).
* DL1_CUR is read as a SoC physical address and converted to the CM4 view.
* Values exchanged with Linux in lp_info (BUF_BASE, HW_POINTER) are AP physical addresses.

### Shared/state memory
* `lp_info` (Linux "bitstream SRAM", AP 0x1134_0000) is at **CM4 0x2000_0000**. The offsets match
  mt8590-lp-pcm.c: CMD 0x00, MODE region 0x04, MODE 0x10, BUF_BASE 0x14, BUF_SIZE 0x18,
  HW_POINTER 0x1c, APPL_OFS 0x20, APPL_AT_END 0x24, APPL region 0x28, RATE 0x34, CHANNELS 0x38,
  BITWIDTH 0x3c, I2S_ID 0x40, CM4_STATE 0x44, DRAINING 0x48, IRQ_ID 0x4c, SLAVE_CLOCK 0x50,
  UNIVPLL_KEEP 0x54. The main loop clears 0x58 bytes of it at boot (0x27b2 memset).
* Firmware audio state `g` is at **0x200180a0** (.data, initial values from the compressed
  init image: g.irq=0x18, g.sram_size=0x20000):

| off | meaning |
|---|---|
| +0x00 u8 | irq_id in use (0x18 = none) |
| +0x01 u8 | memif id (1 = DL1, 2 = DL2, 10 = UL1, 11 = UL2) |
| +0x04 | sram_size (AFE SRAM ring length) |
| +0x08 | "run again" flag: set by asys_isr or by the copy when it limits itself; the main loop then skips WFI |
| +0x0c | copy of lp->DRAINING |
| +0x10 | ASYS irq mask = 1<<(irq_id-8) |
| +0x14 | wake counter (test_cnt) |
| +0x18 | bytes available in DRAM (appl minus dram_ptr) |
| +0x1c | frame bytes = ch*bits/8, clamped to 1..8 |
| +0x24 | dram_ptr: CM4 copy pointer inside the DRAM ring (stored as an AP address) |
| +0x28 | sram_wptr: CM4 write pointer in AFE SRAM (CM4 view, 0x512a_xxxx) |
| +0x2c | last hw pointer, CM4 view (initially 0x512a_0000) |
| +0x30 | "processing" flag |
| +0x34 | skip next WFI (set by audio_start) |
| +0x38 | "stopped" flag (set by audio_stop) |

* Memif enum (from the name table at 0x200180dc after .data unpack): 0 NONE, 1 DL1, 2 DL2, 3 DL3,
  4 DL4, 5 DL5, 6 DL6, 7 DLMCH, 8 ARB1, 9 DSDR, 10 UL1(VUL), 11 UL2, 12 UL3, 13 UL4, 14 UL5,
  15 UL6, 16 ULMCH, 17 DAI, 18 MOD_PCM, 19 reserved, 20 AWB, 21 AWB2, 22 DSDW.
* Tables in flash:
  * 0x5298: AUDIO_TOP_CON5 power-down bit per memif (DL1=6, DL2=7 ... DL6=11, DLMCH=12, ARB1=13,
    UL1..UL6=0..5, DAI=16, MOD_PCM=17, AWB=14, AWB2=15; -1 = none).
  * 0x5330: CUR register per memif (DL1 0x51221244, DL2 0x51221254, ...).
  * 0x53a0: BASE register per memif (DL1 0x51221240, ...).

### NVIC / CMSYS IRQ lines (vector table at 0)
| CM4 IRQ | handler | use |
|---|---|---|
| 0, 1 | 0x4404 | GDMA done: clears INT_FLAG of the current channel (0x1bc), sets dma_done (0x20018144)=1, then `*(0x4000001c)=1` |
| 6 | 0x4416 → 0x1a2e vAfeISRHandler | only prints AFE_IRQ_MCU_STATUS bits; **never enabled in the NVIC** |
| 7 | 0x4424 → 0x2778 asys_isr | **audio period IRQ (ASYS IRQ)**, then `*(0x4000001c)=0x80` |
| 8 | 0x4432 | ack only (0x100) |
| 12 | 0x444c spm_irq_b3 | SPM; writes 8 to 0x500063e4 |
| 28 | 0x443c soft0_isr | command from AP; ack 0x10000000 |
| 29 | 0x4386 | systick/timer |

* `0x4000001c` = CMSYS IRQ latch clear (W1C, one bit per CM4 IRQ). `0x42d8(n)` writes 1<<n to it.
* `0x40000014` = CMSYS soft-IRQ register. soft0_isr writes 4 (bit 2) there at the end to re-arm.
* Boot (main 0x4464): GDMA init (0x468), then NVIC ISER0 = 1 (IRQ0), then `0x4000000c |= 0x20`,
  then ISER0 = 0x1000 (IRQ12), then ISER0 = 0x10000000 (IRQ28), then `0x4000000c |= 0x10`,
  then the cm4_audio main loop. IRQ7 is enabled only inside audio_start.

---------------------------------------------------------------------------------------
## 1. Command entry: soft0_isr (0x2722)
```c
cmd = lp->CMD;                       // *(u32*)0x20000000
switch (cmd) {
 case 1: audio_start(lp, 0); break;  // LP_CMD_PLAYBACK_START
 case 2: audio_stop (lp, 0); break;  // LP_CMD_PLAYBACK_STOP
 case 3: audio_start(lp, 1); break;  // capture start
 case 4: audio_stop (lp, 1); break;  // capture stop
}
lp->CMD = 0;
*(u32*)0x40000014 = 4;               // re-arm soft IRQ 0 (plain store)
```
audio_start and audio_stop run in IRQ context, at CM4 IRQ28 priority.

---------------------------------------------------------------------------------------
## 2. audio_start (0x201e) — exact order

```c
int audio_start(lp, int capture) {
  if (lp->CM4_STATE != 0) return -16;                         // "not idle"
  // 1. SRAM ring size
  g.sram_size = lp->BUF_SIZE >= 0x60000 ? 0x20000 : (lp->BUF_SIZE/48)*16;  // warns if < 0x60000
  // 2. pointers
  lp->HW_POINTER = lp->BUF_BASE;          // +0x1c
  g.dram_ptr     = lp->BUF_BASE;          // AP address
  if (!capture) {
    get_avail(lp, &avail, &appl);         // 0x1fa8, see section 6
    n = min(avail, g.sram_size);
    memcpy((void*)0x512a0000, map_to_cm4_view(lp->BUF_BASE), n);   // CPU prefill (0x4ac4)
    g.dram_ptr  = lp->BUF_BASE + n;
    g.sram_wptr = 0x512a0000 + (n % g.sram_size);
    g.memif     = lp->I2S_ID == 0 ? 1 /*DL1*/ : 2 /*DL2*/;
  } else {
    g.sram_wptr = 0x512a0000;
    g.memif     = lp->I2S_ID == 0 ? 10 /*UL1*/ : 11 /*UL2*/;
  }
  if (lp->IRQ_ID < 8 || lp->IRQ_ID > 23) return -22;          // must be an ASYS IRQ
  g.irq = lp->IRQ_ID;  g.irqmask = 1 << (g.irq - 8);
  // 3. power on memif
  afe_power_on_memif(g.memif, 1);         // AUDIO_TOP_CON5 bit6 := 0  (DL1)
  // 4. fs
  if (lp->SLAVE_CLOCK) fs = lp->I2S_ID + 9;   // 9 / 10: "I2S-in slave" fs codes
  else fs = rate_to_fs(lp->RATE);             // table below, default 5 (48k)
  // 5. memif config
  struct memif_cfg c = { .fs=fs, .hd = (lp->BITWIDTH > 16), .b8=0, .b9=0, .b10=0,
                         .mono = (lp->CHANNELS == 1), .w0c = 2,
                         .base = 0x112a0000, .size = g.sram_size };
  if ((r = afe_memif_configurate(g.memif, &c)) < 0) return r;
  g.hwptr = 0x512a0000;                   // g+0x2c
  // 6. enable memif
  afe_memif_enable(g.memif, 1);           // AFE_DAC_CON0 bit1 := 1  (DL1)
  // 7. IRQ period
  k = (ch>1?2:1) * (rate>96000?2:1) * (rate>192000?2:1) * (bits>16?2:1);
  thr = (k << 17) / 40;                   // bytes; e.g. stereo/16/48k: 6553
  if (thr >= g.sram_size) return -22;     // "too small dram size"
  count = (g.sram_size - thr) / lp->CHANNELS / (lp->BITWIDTH >> 3);   // frames
  *(u32*)0x4000001c = 1<<7;               // clear latched CM4 IRQ7  (0x42d8(7))
  NVIC_ISER0 (0xe000e100) = 0x80;         // enable CM4 IRQ7
  audio_irq_configurate(g.irq, {fs, count});   // ASYS_IRQn_CON[28:0] = fs<<24 | count
  audio_irq_enable(g.irq, 1);             // ASYS_IRQn_CON bit31 := 1
  g.wake_cnt = 0;
  lp->CM4_STATE = capture ? 2 : 1;
  g.skip_wfi = 1;
  return 0;
}
```
rate_to_fs (0x2128..0x221c), the same codes as AFE_DAC_CON1 / mt2701 fs table:
8000→0, 12000→1, 16000→2, 24000→3, 32000→4, 48000→5, 96000→6, 192000→7, 384000→8,
7350→16, 11025→17, 14700→18, 22050→19, 29400→20, 44100→21, 88200→22, 176400→23,
352800→24, 768000→25; anything else→5. The inverse (0x3fac) maps fs to Hz for printing only.

**Register writes in start, in order, for playback on I2S1 (memif DL1, Linux IRQ_ID 11 = ASYS_IRQ4).**
Every row is a read32 followed by write32 (x3) unless marked "plain".

1. `0x51220014` AUDIO_TOP_CON5: bit6 := 0 (PDN_MEMIF_DL1 off, i.e. power on).
2. `0x51221238` AFE_MEMIF_PBUF_SIZE: bit29 := 0. The DL1..DL4 cases all clear this bit
   (DLM interleave mode, pair interleave).
3. `0x5122123c` AFE_MEMIF_HD_CON0: bit0 := hd (1 if BITWIDTH > 16). DL2 uses bit2, DL3 bit4,
   DL4 bit6.
4. `0x51221204` AFE_DAC_CON1: bits[4:0] := fs. DL2 uses [9:5], DL3 [14:10], DL4 [19:15].
5. `0x5122120c` AFE_DAC_CON3: bit16 := mono (channels==1), bit24 := 0 (cfg byte 9). DL2 uses
   bits 17/25, DL3 18/26, DL4 19/27.
6. `0x51221214` (AFE_DAC_CON5?): bits[1:0] := 0 (cfg byte 8). DL2 uses [3:2], DL3 [5:4],
   DL4 [7:6]. Meaning unknown, probably a per-DL data/format select. Always 0 here.
7. `0x51221240` AFE_DL1_BASE := 0x112a0000 (plain write32).
8. `0x51221248` AFE_DL1_END := 0x112a0000 + sram_size - 1 (plain write32).
   Before writing, configurate checks that base is 16-byte aligned and that (end & 0xf) == 0xf;
   otherwise it fails with "invalid buffer".
9. `0x51221200` AFE_DAC_CON0: bit1 := 1 (DL1_ON). afe_memif_enable sets bit=memif id; DLMCH (7)
   also sets bit1. AFE_ON (bit0) is **not** touched: Linux must leave the AFE on.
10. `0x4000001c` (CMSYS) := 0x80 (plain store).
11. `0xe000e100` NVIC_ISER0 := 0x80.
12. `0x5122078c` ASYS_IRQ4_CON (= 0x51220760 + 4*irq_id; ASYS_IRQ1_CON = 0x780 for id 8):
    bits[28:0] := (fs << 24) | count. bit31 is preserved, i.e. still 0.
13. `0x5122078c` ASYS_IRQ4_CON: bit31 := 1 (IRQ on).

The firmware does **not** touch I2S (ASYS_I2SO*), the interconnect (AFE_CONN*), ASRC, APLL,
A1SYS/A2SYS clock gates, AUDIO_TOP_CON0/4 or AFE_ON. Linux does all of that before LP_CMD_START.
The interconnect helpers (0x10ae "I_%d -> O_%d") and the sine-generator test (0x11e4/0x1646/0x5f2)
are **unreachable dead code**: there is no path to them from reset or from any ISR.

---------------------------------------------------------------------------------------
## 3. audio_stop (0x2314) — exact order
```c
int audio_stop(lp, int capture) {
  if (lp->CM4_STATE != (capture?2:1)) return -22;        // warning + error
  audio_irq_enable(g.irq, 0);                 // 1. ASYS_IRQn_CON bit31 := 0 (RMW)
  if (g.irq >= 8) asys_irq_clear(1<<(g.irq-8)); // 2. ASYS_IRQ_CLR 0x512207c0 := mask (0x425c, x3, no cpsid)
  else            afe_irq_clear(1<<g.irq);     //    (AFE_IRQ_MCU_CLR 0x512203a8; not used)
  NVIC_ICER0 (0xe000e180) = 0x80;             // 3. disable CM4 IRQ7
  afe_memif_enable(g.memif, 0);               // 4. AFE_DAC_CON0 bit1 := 0
  afe_power_on_memif(g.memif, 0);             // 5. AUDIO_TOP_CON5 bit6 := 1 (power down)
  g.irq = 0x18; g.irqmask = 0;
  lp->CM4_STATE = 0;
  g.stopped = 1;                              // the main loop skips one copy pass
  return 0;
}
```
* audio_stop does not stop or reset the GDMA. A copy waiting on the GDMA ends because its wait
  loop also exits when CM4_STATE becomes 0 (see 5.3). In practice soft0 (IRQ28) is masked while
  the main loop is copying, so a stop cannot preempt a running copy.
* audio_stop does not clear ASYS_IRQn_CON's count/fs, the DL1 BASE/END, or the HD/fs bits.

---------------------------------------------------------------------------------------
## 4. AFE driver functions

| addr | function | registers |
|---|---|---|
| 0x2e66 | `afe_power_on_memif(id, on)` | rejects id 0, 19 and id ≥ 23, plus any id whose table entry is -1. `AUDIO_TOP_CON5 0x51220014: bit[tbl[id]] := !on` |
| 0x2eba | `afe_memif_enable(id, en)` | rejects id 0 and 19. `AFE_DAC_CON0 0x51221200: bit[id] := en`; id 7 also sets bit1 |
| 0x2f08 | `afe_memif_configurate(id, cfg*)` | per-memif switch (tbh 0x2f9e); DL1 = 0x2fd0..0x3070, then the common tail 0x3c3a |
| 0x3ce6 | `afe_memif_pointer(id, u32 *out)` | see below |
| 0x3d36 | `afe_memif_base(id, u32 *out)` | read32(BASE table[id]) |
| 0x3d6a / 0x3d70 | AFE IRQ status read (0x512203a4) / clear write (0x512203a8) | |
| 0x3d78 / 0x3d7e | ASYS_IRQ_STATUS read (0x512207c4) / ASYS_IRQ_CLR write (0x512207c0, no cpsid) | |
| 0x3d86 | `audio_irq_configurate(id, {u8 fs; u32 init_val})` | see below |
| 0x3e8a | `audio_irq_enable(id, en)` | see below |
| 0x3f5a | irq counter read (unused by the audio path) | ASYS: `0x5122077c[3:0] := id-8`, then read 0x512207cc & 0xffffff until two reads match; AFE: (0x512203c0+4*id) & 0x3ffff |

memif_cfg struct (24 bytes, defaults in flash at 0x5124):
`{u8 fs; pad; u32 hd /*+4*/; u8 b8 /*0x1214 field*/; u8 b9 /*DAC_CON3 bit24+*/;
u8 b10 /*DAI/MOD_PCM rate: (b10+1)*8000*/; u8 mono /*+11*/; u32 w0c(=2) /*+0xc, used for DAI only*/;
u32 base /*+0x10, SoC phys*/; u32 size /*+0x14*/}`

**audio_irq_configurate (0x3d86)**
* id 8..23 (ASYS): `reg = 0x51220760 + 4*id`; `reg[28:0] := (cfg.fs << 24) | cfg.init_val`
  (raw fs code, not remapped).
* id 0 (AFE IRQ1): `AFE_IRQ_MCU_CON 0x512203a0[7:4] := mode(fs)`, `AFE_IRQ_MCU_CNT1 0x512203ac[17:0] := init_val`.
* id 1 (AFE IRQ2): `0x512203a0[11:8] := mode`, `0x512203b0[17:0] := init_val`.
* id 4: `0x512203bc := init_val` (plain).
* mode(fs) table (tbb at 0x3d92): 0→0, 1→1, 2→2, 3→3, 4→4, 5→5, 6→6, 7→7, 16→9, 17→11, 18→13,
  19→14, 20→15, other→5.

**audio_irq_enable (0x3e8a)**
* ASYS (id 8..23): `(0x51220760+4*id) bit31 := en`.
* AFE: id 0 → AFE_IRQ_MCU_CON bit0; 1 → bit1; 3 → bit3; 4 → bit12; 5 → bit13. Other ids:
  "not been implemented".

**afe_memif_pointer (0x3ce6), hw pointer read**
```c
reg = CUR_tbl[id];                 // DL1: 0x51221244 AFE_DL1_CUR
cpsid i;
for (i = 0; i < 10; i++) {
  while (*(0x40000030)) ;          // 0x41a8
  v = *(volatile u32*)reg;         // single direct load (not read32)
  if (v - 0x112a0000 <= 0x20000) break;   // sanity: inside the AFE SRAM window
}
cpsie i;  *out = v;                // SoC physical address, e.g. 0x112a1230
```
The caller converts the result with map_to_cm4_view (+0x40000000) and stores it in g.hwptr.
If all 10 tries fail, the last (bad) value is used anyway.

Capture (UL1, case 10 at 0x35e2), for completeness:
* `0x51221208` AFE_DAC_CON2: fs → bits[4:0].
* `0x51221210` AFE_DAC_CON4: bit0 = mono, bit24 = b9; bit1 = cfg+13 when mono.
* `0x5122121c` AFE_MEMIF_HD_CON1: bit0 = hd.
* `0x51221214`: bits[17:16] = b8.
* `AFE_VUL_BASE 0x51221300` / `END 0x51221308`.
* UL2 is analogous at bit offsets 5 / 2 / 25.

Linux's mt8590-lp-pcm only sends playback commands, so this path is unused.

---------------------------------------------------------------------------------------
## 5. Steady state: IRQ, main loop and copy

### 5.1 asys_isr (0x2778), CM4 IRQ7
```c
write_nolock(0x512207c0 /*ASYS_IRQ_CLR*/, g.irqmask);   // x3
if (lp->CM4_STATE) g.run_again = 1; else printf("asys_isr ...");
// vector wrapper then: *(0x4000001c) = 0x80
```
The IRQ only wakes the CPU from WFI. Period = count frames = (sram_size - thr) bytes, i.e. most
of the SRAM ring. With sram_size 0x20000, stereo, 16-bit, 48 kHz: count = (0x20000-6553)/4 =
31130 frames ≈ 0.65 s. So the CM4 refills roughly once per (SRAM - thr) worth of audio and keeps
thr bytes (≈ 1/40 s per "k" unit) of margin.

### 5.2 Main loop cm4_audio (0x27a6), AFE-relevant part of one pass (playback)
```c
NVIC_ICER0 = 1<<28;                       // mask soft0 (commands) while copying
if (g.stopped) { g.stopped = 0; goto out; }
// DRAM availability relative to our copy pointer
get_avail(lp, &avail_hw, &appl);          // 0x1fa8
off = g.dram_ptr - lp->BUF_BASE;
g.dram_avail = appl > off ? appl - off : appl + lp->BUF_SIZE - off;   // g+0x18
g.draining   = lp->DRAINING;              // g+0x0c
g.frame      = clamp(lp->CHANNELS*lp->BITWIDTH/8, 1, 8);               // g+0x1c
if (lp->CM4_STATE == 1) {
  src_base = map_to_cm4_view(lp->BUF_BASE);
  src      = map_to_cm4_view(g.dram_ptr);
  afe_memif_pointer(g.memif, &hw);  g.hwptr = map_to_cm4_view(hw);
  n = ring_copy(src_base, lp->BUF_SIZE, &src,                 // 0x25d4
                0x512a0000, g.sram_size, &g.sram_wptr, g.hwptr);
  if (n) {
    g.dram_ptr = map_to_ap_view(src);
    o = g.dram_ptr - lp->BUF_BASE - g.sram_size;              // report "played" position
    if (o < 0) o += lp->BUF_SIZE; else if (o >= lp->BUF_SIZE) o -= lp->BUF_SIZE;
    lp->HW_POINTER = lp->BUF_BASE + o;
  }
} else if (lp->CM4_STATE == 2) { /* capture: same with src=SRAM(0x512a0000), dst=DRAM, lp->HW_POINTER = new dram ptr */ }
out:
NVIC_ISER0 = 1<<28; g.processing = 0;
// then: lowpower/DRAM-sleep handling (other spec), WFI unless g.run_again/g.skip_wfi
```
The HW_POINTER reported to Linux is the DRAM copy pointer minus the **whole** SRAM size, not
minus the real SRAM fill level.

### 5.3 ring_copy (0x25d4) and cm4_dma (0x23aa)
```c
u32 ring_copy(sbase, ssize, u32 *sp, dbase, dsize, u32 *dp, hw) {
  send = sbase+ssize; dend = dbase+dsize;
  if (!(sbase <= *sp < send) || !(dbase <= *dp < dend)) return 0;
  if (dbase <= hw < dend)        n = (hw >= *dp ? hw : hw+dsize) - *dp;  // playback: free SRAM space
  else if (sbase <= hw < send)   n = (hw >= *sp ? hw : hw+ssize) - *sp;  // capture: filled SRAM data
  else return 0;
  if (!g.draining && n >= g.dram_avail) {             // do not drain DRAM completely
     n = g.frame < g.dram_avail ? g.dram_avail - g.frame : 0;
     g.run_again = 1;
  }
  if (!n) return 0;
  dram_wake();                                        // 0x45ea (SPM/DRAM, other spec)
  if (*sp + n < send) { if (cm4_dma(*sp, dbase, dsize, *dp, n) != n) FATAL(line 556); }
  else { a = send - *sp;
         if (cm4_dma(*sp, dbase, dsize, *dp, a) != a) FATAL(564);
         d2 = *dp + a; if (d2 >= dend) d2 -= dsize;
         if (cm4_dma(sbase, dbase, dsize, d2, n-a) != n-a) FATAL(570); }
  *sp += n; if (*sp >= send) *sp -= ssize;
  *dp += n; if (*dp >= dend) *dp -= dsize;
  return n;
}
```
FATAL = print "fatal error"/"assertion fail", then `wfi` forever.
* Empty versus full: when hw == *dp the free space is computed as **0**. A full SRAM and a
  completely underrun SRAM look the same, and the underrun case stalls until hw moves.

```c
u32 cm4_dma(src, dbase, dsize, dst, len) {           // 0x23aa, all args CM4 view
  if (!(dbase <= dst < dbase+dsize) || !len) return 0;
  if (len > dsize) len = dsize;
  ch = *(u32*)0x5434;                 // = 0 (const in flash) -> GDMA channel 0
  dma_done = 0;                       // 0x20018144
  if (dst + len < dbase + dsize)
     gdma_copy(map_to_ap_view(src), map_to_ap_view(dst), len, ch);        // 0x35a
  else
     gdma_copy_wrap(map_to_ap_view(src), map_to_ap_view(dst), len,
                    map_to_ap_view(dbase), map_to_ap_view(dbase)+dsize, ch); // 0x3d6
  cpsid i;
  while (!dma_done && lp->CM4_STATE) { wfi; cpsie i; cpsid i; }   // completion: IRQ-driven, no timeout
  cpsie i;  printf("APDMA FINISH");
  return len;
}
```
The copy is polled through WFI. Completion comes from the GDMA IRQ (CM4 IRQ0), whose handler
sets dma_done. The function always returns len, even if the wait was aborted by a stop.

---------------------------------------------------------------------------------------
## 6. get_avail (0x1fa8), the appl pointer handshake with Linux
```c
hwoff = lp->HW_POINTER - lp->BUF_BASE;
// Peterson lock, region at lp+0x28: turn @+0x28 (byte), interested[0] @+0x2c, interested[1] @+0x30
lp->interested[1] = 1; lp->turn = 1;
while (lp->turn == 1 && lp->interested[0]) printf("waiting");
appl = lp->APPL_OFS;
if (appl == 0 && lp->APPL_AT_END) appl = lp->BUF_SIZE;
*out_appl = appl;
lp->interested[1] = 0;
*out_avail = appl > hwoff ? appl - hwoff : appl + lp->BUF_SIZE - hwoff;
```

---------------------------------------------------------------------------------------
## 7. General DMA ("APDMA" / MT6577-style GDMA)

* Channel register base (CM4 view) = `0x51000080 + ch*0x80`, i.e. SoC **0x1100_0080 (ch0)** and
  0x1100_0100 (ch1). This is AP_DMA (PERI). Linux enables the MT_CG_PERI_AP_DMA clock in
  lp_pcm_open; the firmware never touches the clock.
* The firmware uses channel 0 only (`*(u32*)0x5434 == 0`). Done IRQ = CM4 IRQ0. IRQ1 shares the
  handler, probably for ch1.
* Software config array at 0x2001816c, stride 0x54; current channel variable at 0x20018000.
  The layout matches MediaTek mt_gdma_conf: `+0 count, +8 iten, +0xc burst, +0x10/+0x14 extra
  CON bits, +0x19 sinc?, +0x1a dinc?, +0x1c u16 limiter, +0x28 src, +0x2c dst, +0x30 wpen,
  +0x31 wpsd, +0x34 wplen, +0x38 wpto, +0x46 fixed-pattern, +0x47 axi-attr, +0x48 reg base,
  +0x4c ch number`.

Channel registers (offsets from the channel base, every write is write32 x3):

| off | name (mt6577 GDMA) | use |
|---|---|---|
| 0x00 | INT_FLAG | written 0 to clear (ISR, before start, on stop) |
| 0x04 | INT_EN | 1 |
| 0x08 | EN/START | 1 = start; reads 0 when idle |
| 0x14 | FLUSH/STOP | 1 = stop, poll EN==0, then 0 |
| 0x18 | CON | bit1 FPEN, bit2 SLOW_EN, bit3 DFIX, bit4 SFIX, bits[14:5] slow count, bit15 WPEN, bit20 WPSD |
| 0x1c | SRC | physical |
| 0x20 | DST | physical |
| 0x24 | LEN1 | < 0x100000 |
| 0x28 | LEN2 | < 0x100000 |
| 0x2c | JUMP_ADDR | |
| 0x38 | AXIATTR | 0, or 0x00100010 if the +0x47 flag is set (never set) |

`0x1d6 gdma_program(cfg)`:
1. Validate: if a side is in fixed mode, its address must be 8-byte aligned. Then
   count < 0x100000, wplen < 0x100000, limiter < 0x400; on failure print and return 1.
2. Write in this order: SRC(+1c), DST(+20), LEN2(+28)=wplen, JUMP(+2c)=wpto, LEN1(+24)=count.
3. If iten: INT_EN(+4)=1.
4. CON(+18) = burst | (wpen?0x8000) | (wpsd?0x100000) | (!sinc? 8|x10) | (!dinc? 0x10|x14)
   | (limiter? limiter<<5|4) | (fp? 2).
5. +0x38 = 0 or 0x100010.

`0x35a gdma_copy(src, dst, len, ch)`: cur_ch = ch; memset(cfg, 0); gdma_program(cfg).
The zeroed cfg writes SRC=DST=LEN2=JUMP=LEN1=0, CON=0x18, +0x38=0. Then
`cfg = {count=len, iten=1, limiter=0, burst=0, sinc=dinc=1, src, dst}`; gdma_program again,
which writes SRC=src, DST=dst, LEN2=0, JUMP=0, LEN1=len, INT_EN=1, CON=0, +0x38=0.
Then INT_FLAG(+0)=0, EN(+8)=1. **Total sequence: 7 writes of zeros/defaults, then the 8 real
writes, then INT_FLAG, then EN.**

`0x3d6 gdma_copy_wrap(src, dst, len, wrap_to, dst_end, ch)`: same flow, but with
count = **dst_end - dst**, wpen = 1, wpsd = 1 (wrap on the destination side),
wplen = **len - (dst_end - dst)**, wpto = wrap_to (ring base).
This writes LEN1 = bytes up to the end of the ring, LEN2 = bytes after the wrap,
JUMP = SRAM base, CON = 0x00108000.

`0x316 gdma_stop(ch)`: FLUSH(+14)=1; while (read EN(+8)) ; FLUSH=0; INT_FLAG(+0)=0.

`0x468 gdma_init()` (once, from main): for ch 0..1: reg base, memset, gdma_program(zeroed), gdma_stop.

`0x1bc gdma_isr`: write_nolock(cur_ch.base + 0, 0) (clear INT_FLAG).
The vector wrapper (0x4404) then sets dma_done = 1 and writes `*(0x4000001c) = 1`.

---------------------------------------------------------------------------------------
## 8. Clock and power bits touched by the CM4 (not AFE)
Only in the LOWPOWER DRAM sleep/wake path of the main loop (0x285e..0x28dc sleep,
0x2ae0..0x2b88 wake):
* `0x50000204` (SoC 0x10000204): bit0 = 1 on sleep, 0 on wake.
* `0x50000040` (topckgen CLK_CFG_0, 0x10000040): bits[2:0] = 1 on sleep, 4 on wake (bus/axi mux).
* `0x500000e0` (0x100000e0): bits[19:16] = 0 on sleep, 2 on wake.
* If !lp->UNIVPLL_KEEP:
  * sleep: `0x50209220` (UNIVPLL_CON0) &= ~(1<<24), then &= ~1; then `0x5020922c`
    (UNIVPLL_PWR_CON0) |= 2, then &= ~1.
  * wake: `0x5020922c` |= 1, ~26-loop delay, &= ~2; then `0x50209220` |= 1, ~520-loop delay,
    |= 1<<24. This matches univpll_on() in the vendor lp driver.

The firmware never touches AUDIO_TOP_CON0/4, ASYS_TOP_CON, APLL/AUD1PLL/AUD2PLL, or the
A1SYS/A2SYS gates. The audio clocks stay as Linux left them: Linux runs
a1sys_start(AUD1PLL, ...) and sets ASRC clock = A1SYS in lp_pcm_open.

---------------------------------------------------------------------------------------
## 9. Notes for the rewrite / open questions
* **Wrap-mode semantics are uncertain.** The firmware sets LEN1 = bytes before the end and
  LEN2 = bytes after the wrap. In the vendor mt_dma.c, LEN1 is the total count and LEN2 is the
  wrap length, which would mean the opposite. The SRAM wrap happens on every lap and production
  firmware worked, so the hardware probably counts LEN1 then LEN2. The safer choice for a rewrite
  is to split a wrapping copy into two linear GDMA transfers and avoid wrap mode.
* The bytes-per-sample calculation uses BITWIDTH>>3. With S24_LE, snd_pcm_format_width = 24 gives
  3 bytes, but the samples are stored in 4 bytes, so the IRQ count would be wrong for 24-bit.
  hd=1 is set for anything over 16 bits.
* Unknown register 0x51221214, the per-DL 2-bit field. The firmware always writes 0 there.
* `0x40000030` busy poll and the triple writes are firmware conventions. They are probably bus or
  APB workarounds. Keep them unless proven unnecessary.
* fs for slave clock (`I2S_ID+9`, i.e. 9 or 10) is passed raw into AFE_DAC_CON1 and ASYS_IRQ_CON.
  This appears to select the "I2S-in slave" rate source. Not verified.
* The capture path (UL1/UL2) is present but Linux never uses it.
