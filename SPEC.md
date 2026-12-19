# MT8590 CM4 low-power playback firmware: specification

What the stock CM4 firmware does, what Linux expects of it, and what our
replacement must do differently. It was written from the stock image
(`out/cm4/cm4.bin`, Sony NW-A45 partition 21, magic 0x58881688, 0x5718 bytes)
and its disassembly (`out/cm4/cm4.dis`). The Linux side comes from
`linux/sound/soc/mediatek/mt2701/mt8590-lp-pcm.c` and
`linux/arch/arm/mach-mediatek/pm-mt8590.c`, and the vendor's original
`mt8590-lp-audio.c`, `mt_spm_*.c` and `mt_idle.c`.

The function-by-function details, with code addresses, are in `notes/`:

| file | covers |
|---|---|
| `notes/control.md` | startup, vectors, main loop, commands, `lp_info`, Peterson locks, copy logic |
| `notes/afe.md` | AFE memif and ASYS IRQ programming, address views, general DMA |
| `notes/power.md` | register accessors, SPM/DRAM/A7 handshakes, clocks, every polling loop |

Confidence: **sure** means read from the code. **likely** means inferred from how
the code uses it. **guess** means inferred from names or strings only. Anything
not marked is sure.

---

## 1. What the firmware is for

While Linux plays through the low-power PCM (`hw:0,2`), the A7 cluster can power
off in ultra deep idle (the SPM microcode `pcm_ultra_dpidle`). During that time
the CM4:

1. moves PCM from a DRAM ring, which Linux fills, into a ring in AFE SRAM that
   the AFE memif DL1 or DL2 plays to I2S;
2. has the DRAM brought out of self-refresh only for each copy, and lets it
   sleep again afterwards;
3. wakes the A7s when the DRAM ring runs low, or when a drain reaches the end.

Linux owns everything else: clocks and gates, I2S, interconnect, ASRC, AFE_ON
and the AP DMA clock. The CM4 touches only its memif, one ASYS IRQ, the DMA
channel, its own clock mux, the bus mux, UNIVPLL, and the SPM request and wake
lines.

## 2. The CM4's view of memory

| CM4 address | what |
|---|---|
| `0x00000000`–`0x0002ffff` | code SRAM (SoC `0x11300000`). The stock image uses `0x0`–`0x5717` |
| `0x20000000`–`0x2000ffff` | shared SRAM (SoC `0x11340000`). `lp_info` at `+0`. Our debug words at `+0xfff0` |
| `0x20010000`–`0x20014fff` | stock heap and stack (SP0 `0x20015000`) |
| `0x20018000`–`0x20018387` | stock .data and .bss |
| `0x40000000` | CMSYS control block (SoC `0x11018000`; confirmed for `+0x10`, likely for the rest) |
| `0x5xxxxxxx` | SoC peripheral `0x1xxxxxxx` (SoC address + `0x40000000`) |
| `0x60000000`– | DRAM: SoC `0x80000000` + n is CM4 `0x60000000` + n |
| `0xE000E000` | the Cortex-M4's own SCS/NVIC |

The AP DMA engine takes **SoC (physical)** addresses. The CPU accesses use the
CM4 view. The stock translation helpers handle DRAM `0x80000000`–`0xd87a3fff`
and the AFE `0x11220000`–`0x112bffff` only.

The CM4 runs at 26 MHz from the crystal in low-power mode, and at 312 MHz
(UNIVPLL1/2, `CLK_CFG_14` cmsys_sel=2) otherwise.

## 3. Loading and reset

Today the boot loader puts the stock image into code SRAM. At probe, the driver
saves a copy, patches it and writes it back. It writes the copy again on resume,
because code SRAM loses power in suspend. `lp_cm4_start()` restarts the CM4:
`CMSYS+0x00` bit 0 is reset (0 = held), and `CMSYS+0x08` bit 0 is the CPU
clock.

Our firmware is loaded the same way: hold the CM4 in reset, write the image to
code SRAM, release. It comes from `request_firmware()`, with the boot loader's
image as the fallback. Nothing is flashed, so a bad image costs a reboot.

Vector table at 0. word0 = SP, word1 = reset. The NVIC IRQ n handler is vector
16+n. There is no VTOR relocation.

## 4. Interrupt lines (CMSYS → NVIC)

| IRQ | source | stock use |
|---|---|---|
| 0 | AP DMA channel 0 done | sets the DMA-done flag |
| 7 | AFE ASYS IRQ (any of ASYS_IRQ1..16) | the playback period tick |
| 12 | SPM software interrupt 3 | ends a WFI; the handler writes SPM `0x100063e4` = 8 (SW_INT_CLEAR bit 3) |
| 28 | soft0: the command doorbell from Linux | runs the command |
| 29 | CMSYS 32-bit timer | unused (dead code) |

Each handler then clears its line by writing `1<<n` to `CMSYS+0x1c` (likely
W1C). Nothing sets priorities, so all are 0. Faults are `b .`. SysTick is never
started.

`main` also sets `CMSYS+0x0c` bits 4 and 5 (guess: they route the SPM and soft0
lines to the CM4). Keep them.

## 5. The interface with Linux

### 5.1 `lp_info` (CM4 `0x20000000`, SoC `0x11340000`)

| off | name | who writes | meaning |
|---|---|---|---|
| 0x00 | CMD | Linux; the CM4 writes 0 as the ack | 1 PLAYBACK_START, 2 PLAYBACK_STOP, 3 CAPTURE_START, 4 CAPTURE_STOP |
| 0x04 | MODE_REGION | both | Peterson lock `{turn, interested[2]}` for MODE |
| 0x10 | MODE | both, under the lock | 0 NORMAL, 1 LOWPOWER (Linux: "A7s going off"), 2 (CM4: "A7s really off") |
| 0x14 | BUF_BASE | Linux | physical address of the DRAM ring |
| 0x18 | BUF_SIZE | Linux | ring bytes |
| 0x1c | HW_POINTER | CM4 | published read position, physical (see 5.4) |
| 0x20 | APPL_OFS | Linux, under APPL_REGION | write offset into the ring |
| 0x24 | APPL_AT_END | Linux, under APPL_REGION | 1: an APPL_OFS of 0 means BUF_SIZE |
| 0x28 | APPL_REGION | both | Peterson lock for APPL_OFS/AT_END |
| 0x34 | RATE | Linux | Hz |
| 0x38 | CHANNELS | Linux | 1 or 2 |
| 0x3c | BITWIDTH | Linux | 16/24/32 |
| 0x40 | I2S_ID | Linux | 0 → DL1 (playback) / UL1 (capture); else DL2/UL2 |
| 0x44 | CM4_STATE | CM4 | 0 idle, 1 playback, 2 capture |
| 0x48 | DRAINING | Linux | the application has stopped writing: play up to APPL |
| 0x4c | IRQ_ID | Linux | ASYS IRQ id 8..23 (= ASYS_IRQ1..16); Linux uses 11 |
| 0x50 | SLAVE_CLOCK | Linux | fs is taken from the I2S input (fs code 9+I2S_ID) |
| 0x54 | UNIVPLL_KEEP | Linux | do not turn UNIVPLL off in low-power mode |

At start, the stock main loop clears `0x00`–`0x57`.

### 5.2 Commands

Linux checks that `CMSYS+0x10` bit 2 reads 1 (CM4 ready), writes CMD, then
clears bit 2. That raises IRQ 28. The CM4 runs the command, writes CMD = 0 and
writes 4 to `CMSYS+0x14`. That sets bit 2 back (likely: `+0x14` is a
write-1-to-set view of `+0x10`). Linux waits about 100 ms for CMD == 0.

Errors are not reported, so Linux can only see them in CM4_STATE. While a copy
runs the CM4 masks IRQ 28, so a command waits for the copy to finish.

### 5.3 Peterson locks

Linux is party 0 and the CM4 party 1. The CM4 side:

```c
r->interested[1] = 1;
*(u8 *)&r->turn = 1;                  /* byte store; Linux stores a word */
while (*(u8 *)&r->turn == 1 && r->interested[0])
	;                             /* no bound */
/* ... */
r->interested[1] = 0;
```

The stock code has no barriers and no bound. The shared SRAM is uncached on
both sides, so the ordering holds on this bus in practice, but ours adds `dsb`.

### 5.4 Pointers and fill level

- Linux: `appl = APPL_OFS`, or `BUF_SIZE` if `APPL_OFS == 0 && APPL_AT_END`.
- CM4 copy position `dram_ptr` (physical).
- **Published `HW_POINTER` = BUF_BASE + ((dram_ptr − BUF_BASE − L) mod BUF_SIZE)**,
  i.e. one SRAM ring (L) *behind* what was copied (sure, 0x2c72–0x2c96). It
  approximates the play position: a full SRAM ring is still queued in front of
  the DAC. For capture it is `dram_ptr` itself.
- `avail = appl − hw (mod BUF_SIZE)`, and **`appl == hw` reads as a full ring
  (BUF_SIZE)**. Empty cannot be represented.
- The copy keeps one frame back from appl unless DRAINING, so `dram_ptr` never
  reaches appl. While draining it copies past appl. Linux sets silence_size =
  boundary, so that data is silence.

Our Linux driver tracks `HW_POINTER` as if it were the copy position, so its
comments are off by L. Its arithmetic matches the firmware's, though, because
both use the published value.

## 6. Audio hardware

### 6.1 SRAM ring

AFE SRAM SoC `0x112a0000`. Size
`L = BUF_SIZE >= 0x60000 ? 0x20000 : BUF_SIZE / 48 * 16` (16-byte multiple,
≤ 128 KiB; at least 3·L of DRAM ring is expected).

### 6.2 Start (playback on DL1, in order; DL2 uses the next bit fields)

1. `AUDIO_TOP_CON5` (0x14) bit 6 = 0. Powers the DL1 memif.
2. `AFE_MEMIF_PBUF_SIZE` (0x1238) bit 29 = 0 (pair interleave).
3. `AFE_MEMIF_HD_CON0` (0x123c) bit 0 = (BITWIDTH > 16).
4. `AFE_DAC_CON1` (0x1204) [4:0] = fs code (mt2701 table: 44100 → 21, 48000 → 5,
   and so on; unknown rate → 5).
5. `AFE_DAC_CON3` (0x120c) bit 16 = mono, bit 24 = 0.
6. `0x1214` [1:0] = 0 (unknown; always 0).
7. Prefill by CPU memcpy: `n = min(avail, L)` bytes from DRAM to SRAM.
8. `AFE_DL1_BASE` (0x1240) = `0x112a0000`; `AFE_DL1_END` (0x1248) = base + L − 1.
9. `AFE_DAC_CON0` (0x1200) bit 1 = 1 (DL1 on). AFE_ON (bit 0) is Linux's job.
10. Clear and enable CM4 IRQ 7.
11. `ASYS_IRQn_CON` (`0x760 + 4·IRQ_ID`, so 0x78c for id 11) [28:0] = `fs<<24 | count`,
    then bit 31 = 1.

Here `count = (L − thr) / CHANNELS / (BITWIDTH/8)` frames, with
`thr = k · 0x20000 / 40` and k = ×2 for each of stereo, >96 kHz, >192 kHz and
>16 bit. For 44.1 kHz 16-bit stereo, L = 128 KiB and count ≈ 31 129 frames: an
IRQ every 0.71 s, refilling the SRAM 37 ms before it would run dry.

Bug: BITWIDTH/8 gives 3 for S24_LE, which is stored in 4 bytes.

### 6.3 Stop

In order:
1. ASYS_IRQn_CON bit 31 = 0.
2. `ASYS_IRQ_CLR` (0x7c0) = `1 << (IRQ_ID − 8)`.
3. Disable CM4 IRQ 7.
4. `AFE_DAC_CON0` bit 1 = 0.
5. `AUDIO_TOP_CON5` bit 6 = 1.
6. CM4_STATE = 0.

The DMA is not stopped.

### 6.4 Hardware read pointer

`AFE_DL1_CUR` (0x1244) is read up to 10 times, until the value lies inside the
SRAM ring. Free space is `(cur − wptr) mod L`, and `cur == wptr` counts as **0**
free. After the prefill, wptr == base == cur, so the SRAM reads as full.

### 6.5 Copy (AP DMA channel 0, SoC `0x11000080`)

The registers are the MT6577-style GDMA, and the clock is Linux's.

To start a copy, write in this order:
1. SRC (+0x1c)
2. DST (+0x20)
3. LEN2 (+0x28)
4. JUMP (+0x2c)
5. LEN1 (+0x24)
6. INT_EN (+0x04) = 1
7. CON (+0x18) = 0x18 for linear, or wrap mode 0x108000
8. +0x38 = 0
9. INT_FLAG (+0x00) = 0
10. EN (+0x08) = 1

Lengths must be under 1 MiB. Completion comes from IRQ 0. The stock code splits
a copy where the DRAM ring wraps, and uses the GDMA's wrap mode where the SRAM
ring wraps. Its LEN1/LEN2 use there doesn't match the vendor's driver, so ours
uses only linear transfers and splits both wraps.

The amount copied is the free SRAM space, capped as in 5.4.

## 7. Power handshakes

### 7.1 Registers

| SoC address | name | use |
|---|---|---|
| `0x1000660c` | SPM PWR_STATUS | bit 2 = DDRPHY on, bit 12 = A7 cluster on |
| `0x10006b04` | SPM SRC_REQ | bit 0 = the CM4's DRAM request (bit 1 is the AP's) |
| `0x100063e4` | SPM SW_INT_CLEAR | bit 3 clears the CM4's IRQ 12 |
| `0x1020e3b8` | DRAMC_NAO status | bit 16 = 1 while in self-refresh (likely) |
| `CMSYS+0x10` | soft lines | bit 0: 0 = wake request to the SPM (CM4SYS wake event); bit 2: soft0 doorbell (above) |
| `CMSYS+0x14` | likely W1S view of +0x10 | 1 re-sets bit 0, 4 re-sets bit 2 |
| `CMSYS+0x30` | DPIDLE flag | Linux sets it before the A7s go, the SPM microcode clears it. While it is 1, the CM4 must not touch registers it shares with the SPM |
| `0x10000040` | CLK_CFG_0 | [2:0] bus mux: 1 in low power, 4 otherwise (likely axi_sel) |
| `0x100000e0` | CLK_CFG_14 | [19:16] cmsys_sel: 0 (26 MHz) in low power, 2 (UNIVPLL1/2, 312 MHz) otherwise |
| `0x10000204` | CLK_SCP_CFG_1 | bit 0: set in low power |
| `0x10209220` / `0x1020922c` | UNIVPLL_CON0 / PWR_CON0 | off in low power unless UNIVPLL_KEEP |

### 7.2 Register access discipline (stock)

Every SoC register access spins while `CMSYS+0x30` is 1, with interrupts masked
and no bound. Every write is issued 3 times. Both are probably workarounds:
- The spin makes the A7's SRC_REQ read-modify-write atomic against the CM4's
  (pm-mt8590.c sets the flag first for that reason).
- The triple write guards against a bus that drops writes while the 26 MHz bus
  clock switches (guess).

### 7.3 DRAM wake (stock 0x45ea)

1. If DDRPHY is on and the DRAMC is out of self-refresh, return. **No request is
   raised then**, so the CM4 reads DRAM on the A7's request alone.
2. Otherwise set SRC_REQ bit 0.
3. Wait, with no bound, for PWR_STATUS bit 2.
4. Wait, with no bound, for DRAMC bit 16 to clear.

### 7.4 DRAM sleep (stock 0x468a)

Called with the MODE lock held.
1. If DDRPHY is on, clear SRC_REQ bit 0.
2. Wait, with no bound, for PWR_STATUS bit 12 (A7s on) or bit 2 clear (DDRPHY
   off).

### 7.5 wakeup_CA7 (stock 0x4562)

1. If the A7s are off, clear `CMSYS+0x10` bit 0.
2. Wait, **with no bound**, for PWR_STATUS bit 12. A counter of 10 000 only
   prints "timeout".
3. If bit 12 is still set, write `CMSYS+0x14` = 1.

The wake line is released only on success.

### 7.6 The low-power cycle (stock main loop, MODE 2)

```
under MODE lock:
  MODE == 1 && !A7 on  -> MODE = 2
  MODE == 2:
    clocks down (SCP bit0, bus mux 1, cmsys 26 MHz, UNIVPLL off unless KEEP)
    DRAM sleep
    wake = DRAINING ? (avail grew && appl unchanged) : (avail < 2L)
    if wake: wakeup_CA7(); MODE = 0
WFI                    (IRQ 7 tick, IRQ 12, IRQ 0, IRQ 28)
under MODE lock:
  MODE == 2: UNIVPLL on (if it was turned off), clocks up, DRAM wake
copy one pass (IRQ 28 masked): DRAM wake again, DMA, wait for IRQ 0
```

The wake decision runs **after** the DRAM has been released. When it wakes the
A7s it leaves the clocks and DRAM down, and the A7 side restores them.

In MODE 0 a nearly empty ring makes the loop run passes back to back without
WFI.

### 7.7 The A7 side (pm-mt8590.c, current)

1. Only enter if the CM4 holds more than 2L of data (`can_sleep`).
2. Set CMSYS+0x30 = 1, then the SPM registers. Keep SRC_REQ bit 0 as the CM4
   has it.
3. Set MODE = 1 under the lock.
4. Enter WFI. The SPM powers the A7s off.

On the way down, the microcode raises SW_INT 3 (CM4 IRQ 12), clears the flag and
sets SRC_REQ bit 0. The wake events include CM4SYS (`CMSYS+0x10` bit 0 low).

On exit the A7 does the following:
1. Clears the flag if it was left set.
2. Sets MODE = 0.
3. Restores UNIVPLL and the clocks.
4. Puts back its own SRC_REQ bits.

## 8. Defects in the stock firmware

| # | defect | effect seen |
|---|---|---|
| D1 | DRAM-wake wait (0x4640, 0x4664) has no bound | the CM4 hangs when the SPM misses SRC_REQ: the SRAM loops until a key (run3, 96 s) |
| D2 | DRAM-sleep wait (0x46c8) has no bound, inside the MODE lock | the CM4 hangs when the SPM misses the drop, and a stuck lock also blocks the A7's `set_mode` (run7) |
| D3 | wakeup_CA7 wait has no bound and the wake line is never re-pulsed | if the SPM misses the CM4SYS edge, the CM4 hangs while the SRAM loops. The #193/#194 cave patch calls it, so the patch can hang here too |
| D4 | every register access spins on CMSYS+0x30 with IRQs masked, no bound | if the flag is left up, everything stops |
| D5 | DRAM wake skips the request when DRAM happens to be up | a copy can run on the A7's request alone, and DRAM can go down under it if the A7 sleeps (Linux now keeps bit 0 at entry) |
| D6 | appl == hw reads as full | an empty ring replays as full. Linux's `can_sleep` and the 1-frame hold-back work around it |
| D7 | the fill-level check runs only at the ASYS tick, ~0.7 s apart, and wakes the A7 only below 2L | a near-empty ring at the wrong moment underruns |
| D8 | errors are invisible to Linux | "CM4 did not take command" is all we learn |
| D9 | 24-bit frames taken as 3 bytes | wrong IRQ period at S24_LE |
| D10 | no time base | every timeout has to be counted in loop iterations |

## 9. Requirements for our firmware

**Compatibility.** It keeps the `lp_info` ABI (5.1), the commands and doorbell
(5.2), the Peterson locks (5.3) and the published HW_POINTER meaning (5.4). The
current Linux driver must then run it unchanged. Extensions live above
`LP_INFO_SIZE`:

- R1. A version word and a feature word at a fixed offset. The driver reads them
  to tell our firmware from the stock one.
- R2. A telemetry block, written only by the CM4: loop and tick counts, copies,
  bytes copied, DRAM wake and sleep retries and their worst latency, A7 wakes
  and their reason, the current stage, the last error with a code, and a
  heartbeat counter. That way a hang shows where it is.
- R3. A real time base. Run SysTick (or the CMSYS 32-bit timer) at the current
  CM4 clock; mind the 26 ↔ 312 MHz switch. Every timeout is in µs.
- R4. **Every hardware wait is bounded and has a recovery path:**
  - DRAM wake: bounded wait. On timeout drop the request, wait, raise it again,
    and count it. After N failures, wake the A7s (bounded) and wait for them.
    Never toggle the request while the flag is set (#190 showed the SPM goes
    deaf).
  - DRAM sleep: bounded wait, outside the MODE lock. On timeout treat the DRAM
    as still up and carry on; the next pass retries.
  - Wake the A7s: bounded wait. On timeout release the line (`+0x14` = 1), wait,
    assert it again (a fresh edge), and count it.
  - CMSYS+0x30: bounded wait, with interrupts enabled. If it stays up past the
    bound while the A7s are off, record it.
  - Peterson locks: bounded wait, and nothing slow inside them.
  - DMA done: bounded wait. On timeout stop the channel, count it and retry once.
- R5. Hold SRC_REQ bit 0 for every DRAM access (prefill, DMA, reading lp_info is
  SRAM so it doesn't count), even when DRAM is up, and release it only in
  low-power mode after the DMA is done (fixes D5).
- R6. Check the fill level on every wake, not only at the tick. Wake the A7s
  when the time left in the DRAM ring drops below a margin (the A7's return
  time is still to be measured, see 10.8). Use a margin in time, not a fixed 2L.
- R7. Wake the A7 when the DRAM-side data runs out while not draining, before the
  SRAM can loop. When the DRAM ring is empty, write silence to the SRAM instead
  of replaying it.
- R8. Correct 24-bit frame size (4 bytes for S24_LE; 3 only for packed S24_3LE,
  which Linux doesn't offer).
- R9. Report errors: a CMD result word, and the reason the A7 was woken.
- R10. No printf. The stock one prints into a no-op putc anyway.

**Not needed:** capture (Linux doesn't use it), the interconnect and sine-test
code, the hardware semaphore, the GDMA ring mode.

## 10. Open questions (to settle on hardware)

1. `CMSYS+0x14`: is it really a write-1-to-set view of `+0x10`? Is there a
   matching clear view, so `+0x10` never needs a read-modify-write? Test: write
   it with the CM4 in reset and read back.
2. `CMSYS+0x0c` bits 4 and 5, `+0x18`, `+0x1c`: confirm by experiment.
3. Do the triple writes matter? Keep them at first, then try single writes once
   the rest works.
4. DRAMC `0x1020e3b8` bit 16: confirm it is the self-refresh state.
5. Can the CM4 see `0x1000660c` and `0x10006b04` while the flag is up? The SPM
   microcode writes SRC_REQ then.
6. SysTick: does its clock follow the cmsys_sel switch, i.e. does it slow 12×
   at 26 MHz? Its CLKSOURCE bit decides.
7. Does the GDMA need its clock (PERI AP_DMA) on while the A7s are off? The
   stock firmware relies on Linux leaving it on.
8. What is the minimum safe margin for waking the A7 (the A7's exit latency is
   declared as 5 ms in our cpuidle table but never measured, plus SPM and
   DRAM)? Measure it with the telemetry.
