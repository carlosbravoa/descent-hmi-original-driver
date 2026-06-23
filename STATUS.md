# Descent .hmp — SOLVED ✅

**Standalone, on-demand, byte-faithful Descent OPL3 music on real hardware.** Confirmed
correct by the maintainer ("it is the right sound", only minor differences).

Pipeline: `hmpsos.exe` (Watcom C, built with `-s`) parses the `.hmp` itself and feeds the
event stream to the real `HMIMDRV.386` via `sosMIDISendMIDIData`, timed by a SOS timer
event; `hmisandbox` provides the DOS/4GW + OPL3-trap environment and forwards to RetroWave.

```
./hmisandbox -d ttyACM0 testd/hmpsos.exe ../out/game12.hmp ../out/melodic.bnk ../out/drum.bnk
```

**The bug that took forever:** the wrong instrument bank. Descent's HOG has 4 melodic/drum
bank pairs. Game music uses the **complete `melodic.bnk` + `drum.bnk`** (128 GM instruments).
I was using `intmelo.bnk` (49 instruments) — so any track whose GM program (80/81/89/102…)
was a `nosound` placeholder went silent AND stole OPL voices, thinning the whole song. With
`melodic.bnk`, all 13 tracks play with correct instruments — no track filtering, no remap.
(`int*` is a specialized/intro bank; `rick*`/`ham*` are the other complete banks.)

Other fixes along the way that mattered: stable same-tick event sort; transparent IRQ
injection via `uc_context` save/restore (the recurring SOS-callback `#GP` no longer corrupts
the main thread); INT 21h `3C`/`1A`/`4E` so `midi2hmi.exe` can run in the sandbox.

**Minor remaining (optional polish):** the SOS-callback `#GP` (far `retf` at sosw1cr ~0x13f07)
fires more with many active channels; auto-recovered but may add occasional glitches. Loop
points (HMI branch events) not yet wired (the player just repeats the whole song).

---

# Descent .hmp — the voice-management problem (was open; superseded by the bank fix)

**Symptom:** `hmpsos` plays Descent `.hmp` but sounds thin / "missing tracks" vs real
Descent in DOSBox-X (same driver, banks, chip, song). `hmpplay_opl3` (libADLMIDI) is
thin the same way. GM via `hmpplay` on an SC-55 is full → the music data is fine.

**Root cause (confirmed):** real Descent feeds the song through HMI's sequencer
(`sosMIDIProcessSong`), which does dynamic OPL **voice pooling** across channels.
`hmpsos` raw-feeds MIDI via `sosMIDISendMIDIData`, getting the driver's simple
per-channel handling → polyphony collapses. Not fixable by feeding events better.

**Ruled out:** parser (all 14 tracks decode cleanly, on==off note counts), banks
(loaded melodic-then-drum exactly per the SOS docs; well-formed ADLIB- 128-instr banks),
per-channel init (added, no change), my sandbox (DOSBox-X reproduces the same output).

**Fix path:** drive an HMI sequencer, which needs the song loaded via `sosMIDIInitSong`.
Two converter targets:
- **sos4 MIDISONG** (`maz.hmi` format, already plays): file = `_MIDI_FILE_HEADER` →
  driver chunks → `HMI-MIDITRACK` chunks (32-byte chunk IDs). File header has a
  **track-offset table** (in maz.hmi at 0x172, 9 u32s matching the markers). Track-chunk
  on-disk header is >0x70 bytes with several unmapped fields — high crash risk.
- **sos3 HMIMIDIP013195** (CLOSER — same format family as Descent's `HMIMIDIP`).
  `sosplay3.exe` builds with `sos3/lib`. Patching the magic to `HMIMIDIP013195` gets past
  the magic check but `sosMIDIInitSong` then computes a bad **track-data pointer**:
  track structs are **0xc0 bytes**, the track-data far ptr is field **+0x2b48** (selector
  at +0x2b4c); the varlen reader at `sosplay3.exe` 0x12f72 walks that ptr and runs off
  the map (read @0x2C90DF01, crash at 0x12fb8). **Next step:** disassemble sos3's
  InitSong header-parse to find which header offset it reads track locations from, then
  write a small `.hmp`→HMIMIDIP013195 header converter. Descent header: num_tracks@0x30,
  tempo@0x38, tracks at fixed 0x308 (12-byte sub-headers [unk][len][unk]); odd run of
  `0x09` at 0x40-0x68 not yet understood.

Disassembling `HMIMDRV.386` is an option but the voice pooling is in the SOS **library**
(`sosMIDIProcessSong`/`AcquireChannel`), not the driver, so the lib is the target.

---

# hmisandbox — Status

**As of 2026-06-17: plays Descent `.hmp` AND HMI-MIDISONG `.hmi` on real hardware,
via the real HMI driver.**

Two front-ends run inside the sandbox:
- **`sosplay.exe`** (stock SOSPLAY, SOS4) — plays `HMI-MIDISONG` files (e.g. the
  bundled `maz.hmi`). Validated on the RetroWave.
- **`hmpsos.exe`** (our host, `hmpsos.c`) — plays Descent's `HMIMIDIP` `.hmp` files.
  The bundled SOS song loaders can't parse Descent's format, so `hmpsos` parses the
  `.hmp` itself (DXX-Rebirth layout) and feeds the MIDI event stream to the real
  `HMIMDRV.386` via `sosMIDISendMIDIData`, timed by a `sosTIMERRegisterEvent` callback.
  The driver does the byte-exact MIDI→OPL3; we only supply the Descent-correct events.
  Verified: `game12.hmp` → 12767 events parsed, ~330 note key-ons in 8 s, no hard stops.

Build `hmpsos.exe` (Watcom; **`-s` is required** — disables the stack-overflow probe
that false-trips inside the injected timer ISR):
```
wcc386 -q -s -i=sos/include -bt=dos4g -dDPMI hmpsos.c
wlink option quiet n hmpsos d all libp sos/lib libr sosw1cr f hmpsos system dos4g
```
Run: `hmisandbox -d ttyACM0 hmpsos.exe game.hmp intmelo.bnk intdrum.bnk [-l]`

---

**Earlier milestone: the sandbox runs the real HMI driver and plays a song.**

SOSPLAY.EXE (built locally with OpenWatcom, linking the genuine HMI SOS library and
loading the real `HMIMDRV.386`) runs inside the Unicorn x86 sandbox. Its OPL3 register
writes are trapped and forwarded to the RetroWave. The SOS sequencer advances from
injected IRQ0 ticks at the PIT-programmed rate, so the song plays in real time.

Verified (dry-run serial, `-d -`):
```
./hmisandbox -d - -v test/sosplay.exe test/maz.hmi test/rickmelo.bnk test/rickdrum.bnk
```
→ SOSPLAY banner + UI print, driver loads, song plays: ~2800 OPL writes and ~108
note-frequency writes over 6 s, zero faults, zero hard stops. Run with `-d ttyACM0`
to hit real RetroWave hardware (not yet validated on-device).

## Build the load target (one-time, local; needs OpenWatcom)

OpenWatcom snapshot extracted to `~/watcom`. SOSPLAY cloned to `/tmp/SOSPLAY`.
```
export WATCOM=~/watcom PATH=~/watcom/binl64:$PATH INCLUDE=~/watcom/h
cd /tmp/SOSPLAY
cp sos/drivers/hmimdrv.386 hmimdrv.386
wcc386 -q -i=sos/include -bt=dos4g -dDPMI sosplay.c
wlink option quiet n sosplay d all libp sos/lib libr sosw1cr f sosplay system dos4g
```
Test inputs are staged in `./test/` (git-ignored): sosplay.exe, hmimdrv.386, maz.hmi,
rickmelo.bnk, rickdrum.bnk.

## What the sandbox implements (all in hmisandbox.cpp)

- **DOS/4GW LE loader** — parses MZ+LE, maps the 2 objects at their reloc bases, loads
  the 23 pages, applies internal 32-bit fixups (1816 of them), sets entry EIP/ESP.
- **GDT + LDT + PSP + environment** — flat CS/DS (LDT 0x1C/0x14), PSP selector 0x24
  with command tail + JFT, environment block with argv[0]. DPMI hands out further LDT
  descriptors dynamically (alloc / set base / limit / access).
- **INT 21h subset** — DOS version (with the `'DX'`/heap-type signature in EAX/EBX),
  file open/read/write/lseek/close (case-insensitive, segment-base aware), console I/O,
  memory alloc, terminate, the Pharlap/DBCS/ctrl-break probes.
- **INT 31h DPMI subset** — descriptor management, memory alloc/lock, PM interrupt
  vectors, **0300h simulate-real-mode-interrupt** (marshals the call struct through the
  INT 21h layer).
- **IRQ0 timer injection** — pushes an IRETD frame, runs the installed INT 8 handler to
  a sentinel, so the SOS sequencer ticks in real time. A faulting tick is rolled back.
- **OPL3 trap** (pre-existing) — ports 0x388–0x38B → RetroWave 7-of-8 framing.

## Key hard-won facts (don't relearn)

- The Watcom CRT sizes its near-heap from the **DS segment limit via `LSL`** for heap
  "types" 2–9. A 4 GB flat limit yields `0xFFFFFFFF`, which the brk treats as its error
  sentinel → every `malloc` fails ("Not enough memory to allocate file structures").
  Returning `EBX` low byte `0x3A` from INT 21h/30h selects **heap type 11**, which uses
  the `PSP[0x5c]` break base instead (set to 32 MB; heap grows to the 64 MB map top).
- DOS/4GW selectors are **LDT** selectors (TI bit set): DS/SS/ES=0x14, CS=0x1C,
  PSP=0x24, env=0x2C.
- INT 21h handlers must honor the **current DS segment base** — SOS loads custom data
  selectors (e.g. base 0x800000 over the driver image); treating pointers as flat
  corrupts the descriptor tables (→ #GP on the next segment load).
- The SOS ISR **chains to the previous INT 8 vector**; point the IRQ vectors at an
  IRETD stub so that chain is a safe no-op.
- The guest is case-sensitive-blind: it opens `HMIMDRV.386` but the file is lowercase;
  resolve opens case-insensitively against the data dir.

## Remaining polish (not blocking playback)

1. **On-hardware validation** — run with `-d ttyACM0` against the RetroWave and compare
   to DOSBox-X (`oplemu=retrowave_opl3`). This is the ground-truth A/B.
2. **Transport keys** — *Done.* `hmpsos.c` maps `n`/Space=next, `p`=prev, `q`/ESC=quit,
   `0`-`9`/`a`-`f`=channel mute; the host folds Left/Right arrows into prev/next. The guest
   signals navigation via its DOS exit code (0=next, 2=prev, 3=quit) which `play_descent.sh`
   reads to move through the playlist. NOTE: the guest must issue `INT 21h/4Ch` *itself*
   (via `int386`) — returning the code from `main()` is rewritten by Watcom's CRT exit path
   (the host observed `AL=42` no matter what `main` returned).
3. **Loop points** — `sosMIDIRegisterBranchFunction` callback (`hmiBranchCallback`) is
   the real loop signal; confirm it fires and prints, then wire loop control.
4. **Occasional callback `retf` edge case** — an earlier build hit a one-off #GP in a
   far-return callback thunk under heavy load; the IRQ injector now rolls back a
   faulting tick, but the root cause (far-call selector under injection) is worth a
   closer look if any audio glitch correlates with it.
