# Standalone HMI Sandbox Player — Design

## Goal

Produce **byte-identical** OPL3 output to DOSBox-X by running Descent's actual
HMI sound driver, while keeping full transport control (loop points, restart,
pause) — as a standalone Linux program that forwards OPL writes to the RetroWave
OPL3 Express. No DRO capture, no MIDI→OPL reimplementation.

## Why this is exact

The real MIDI→OPL3 translation lives in HMI's binary driver `HMIMDRV.386` plus the
SOS library (`sosw1cr.lib`). `SOSPLAY` (Wohlstand) is a tiny DOS/4GW program that:
1. `sosTIMERInitSystem` — installs a timer ISR; the sequencer advances on each tick.
2. `sosMIDIInitDriver` with `wPort = 0x388` — loads & relocates `HMIMDRV.386`.
3. `sosMIDISetInsData` — uploads the `intmelo.bnk`/`intdrum.bnk` FM patches.
4. `sosMIDIInitSong` + `sosMIDIStartSong` — starts playback.
5. `sosMIDIRegisterBranchFunction` — fires on HMI loop branches (the loop points).

While the main thread idles, the timer ISR runs the sequencer inside `HMIMDRV.386`,
which writes OPL3 registers to ports 0x388–0x38B. Those writes are the ground truth.

## Architecture

```
   SOSPLAY.EXE (DOS/4GW, built once with OpenWatcom)
        │  links sosw1cr.lib  +  loads HMIMDRV.386 at runtime
        ▼
   ┌─────────────────────────────────────────────────────────┐
   │  hmisandbox  (this tool, native Linux ELF)              │
   │                                                          │
   │   Unicorn x86 (32-bit protected mode)                   │
   │     ├─ MZ + DOS/4GW LE loader  (load SOSPLAY.EXE flat)  │
   │     ├─ minimal DPMI / DOS-extender services             │
   │     ├─ INT 21h subset: open/read/write/seek/close/alloc │
   │     ├─ PIT (ports 0x40–0x43) + INT 8 timer at real rate │
   │     └─ OUT 0x388–0x38B  ──hook──┐                        │
   │                                  ▼                        │
   │            RetroWave serial framing (7-of-8)            │
   │                                  ▼                        │
   └──────────────────────────────── /dev/ttyACM0 ───────────┘
```

## What the sandbox must implement (scoped to SOSPLAY's needs)

### CPU
- 32-bit protected mode, flat model (DOS/4GW). Unicorn `UC_MODE_32`.
- A GDT with flat 4 GB code/data selectors.

### Executable loading
- SOSPLAY.EXE is an MZ stub + LE (Linear Executable) payload (the DOS/4GW format),
  OR a `stub + bound dos4gw`. Simplest: build SOSPLAY with `wcl386 -l=dos4g` and
  parse the LE object: load pages, apply relocations (fixup records), set entry.
- Alternatively build a **flat32 binary** (`system causeway` or a custom linker
  script) to avoid LE parsing. To be decided at build time; LE is the safe default.

### DOS/extender services (INT 21h, minimal subset)
| AH    | Service            | Needed for                |
|-------|--------------------|---------------------------|
| 0x3D  | open file          | banks, .hmi song          |
| 0x3F  | read               | dumpFile()                |
| 0x40  | write              | printf to stdout          |
| 0x42  | lseek              | dumpFile() size           |
| 0x3E  | close              | dumpFile()                |
| 0x48/0x4A | alloc/realloc  | malloc backing            |
| 0x4C  | terminate          | exit()                    |
| 0x09/0x02 | print string/char | console output         |
DOS/4GW also needs a few DPMI INT 31h calls (alloc dos mem, map, lock) and the
extender's own INT 21h AX=0xFF00-ish queries — implement on demand as the trace hits
unimplemented calls (log-and-stub workflow).

### Timer (the heart of it)
- SOS reprograms the PIT (out to 0x43 / 0x40) to a higher rate (typically a few
  hundred Hz). Capture the divisor, compute the real interval.
- A host thread sleeps that interval and raises INT 8 in the guest: push flags/cs/ip,
  load the guest's INT 8 vector, run until IRET. The sequencer work happens here.
- Send PIT EOI to the (emulated) PIC as the ISR does `out 0x20, 0x20`.

### OPL3 output
- Hook `UC_X86_INS_OUT`. On port 0x388/0x38A → latch register+bank; on 0x389/0x38B
  → emit (bank, reg, val) to the RetroWave using the 7-of-8 serial framing we already
  have in droplay.cpp / hmpplay_opl3 (board byte 0x42, port0 = 0xe1/0xe3, port1 =
  0xe5/0xe7). 0x38A/0x38B is the OPL3 second register set (port1).

### Loop / transport
- `hmiBranchCallback` already fires on loop branches — wire it to host logging and,
  if desired, a loop counter / fade.
- Restart = call `sosMIDIStopSong`+`sosMIDIStartSong` (already in SOSPLAY's key loop);
  expose via our own keyboard handler injected through the guest, or simpler: drive
  SOSPLAY's existing getch() loop by feeding keys through the emulated INT 21h/INT 16h.

## Build plan

### One-time, on the user's machine (needs OpenWatcom)
```
# Build SOSPLAY.EXE + HMIMDRV.386 (ships in Wohlstand/SOSPLAY)
git clone https://github.com/Wohlstand/SOSPLAY
cd SOSPLAY && WATCOM=/opt/watcom ./build.sh      # produces sosplay.exe
# Extract Descent banks
hogtool extract descent.hog -o . intmelo.bnk intdrum.bnk
```

### The sandbox (this repo)
```
g++ -std=c++17 -O2 -o hmisandbox hmisandbox.cpp -lunicorn
./hmisandbox -d ttyACM0 sosplay.exe game0.hmi intmelo.bnk intdrum.bnk
```

## Honest status / risk

This is the only path to exact reproduction with loop control, but it is by far the
biggest component:
- The DOS/4GW LE loader + DPMI + INT 21h subset + PIT/INT8 timing is a few thousand
  lines and is developed iteratively (run → hit unimplemented call → implement → repeat).
- It cannot be fully validated without (a) the Watcom-built SOSPLAY.EXE and (b) the
  RetroWave hardware. The build environment here cannot fetch OpenWatcom, so the
  sandbox is developed against synthetic test payloads and the SOSPLAY trace, then
  finished on the user's machine.

A pragmatic interim checkpoint (recommended before the full native sandbox): run the
Watcom-built SOSPLAY.EXE under **DOSBox-X** with `oplemu=retrowave_opl3` pointed at
the RetroWave. That already gives exact output + SOSPLAY's transport, validating the
whole approach with zero new emulation code. The native `hmisandbox` then removes the
DOSBox dependency.
