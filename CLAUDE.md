# CLAUDE.md — Descent HMP Player

Guidance for Claude Code working on this project. Read this fully before making changes.

## What this project is

A set of Linux command-line tools to play the original `.hmp` music from **Descent 1 & 2**
on real retro MIDI / OPL3 hardware, plus a HOG archive extractor. The goal throughout is
**faithful reproduction on real hardware**, not software synthesis.

> **Reusable skill:** the cross-project RetroWave knowledge (board serial framing, the
> high-level libADLMIDI path vs. the low-level OPL-trap path, and the gotchas checklist)
> is captured as the personal skill `retrowave-opl3-player`
> (`~/.claude/skills/retrowave-opl3-player/`). Invoke `/retrowave-opl3-player` when starting
> a new retro-game→RetroWave player or wiring up the serial framing.

Primary hardware targets (both physically tested by the maintainer):
- **RetroWave OPL3 Express** — a real YMF262 (OPL3) on a USB-serial board at `/dev/ttyACM0`, 2 Mbaud.
- **Roland MT-32pi** — MT-32 emulator on a Pi, connected as a standard ALSA MIDI port; also runs in GM mode.

## Components

| File | Lang | What it does | Status |
|------|------|--------------|--------|
| `hogtool.c` | C | List/extract/create Descent `.hog` archives | **Done, tested** |
| `hmpplay.cpp` | C++ | Play `.hmp` to any ALSA MIDI port (MT-32 / GM). MT-32 SysEx init, device track selection | **Done, tested** |
| `hmpplay_opl3.cpp` | C++ | Play `.hmp` to RetroWave via libADLMIDI synthesis | **Works; sounds close but not identical to DOSBox-X** |
| `droplay.cpp` | C++ | Play DOSBox `.dro` register-dump captures byte-exact to RetroWave | **Done; rejected as primary path (no loop control)** |
| `hmisandbox.cpp` | C++ | Run the *real* HMI driver in an x86 sandbox, trap OPL→RetroWave | **Working: real SOSPLAY+HMIMDRV.386 loads and plays; see STATUS.md. On-hardware A/B pending** |
| `build.sh` | bash | Build libADLMIDI (patched) + hmpplay_opl3 | Done |

Docs: `README.md` (user-facing), `AUDIT.md` (why exact reproduction is hard),
`SANDBOX_DESIGN.md` (full hmisandbox architecture + build plan).

## Build

```bash
# hogtool — no deps
gcc -O2 -o hogtool hogtool.c

# hmpplay — needs ALSA
sudo apt install libasound2-dev
g++ -std=c++17 -O2 -o hmpplay hmpplay.cpp -lasound

# hmpplay_opl3 — builds patched libADLMIDI then the player.
# IMPORTANT: after editing, a clean rebuild is required (cmake caches the patch):
rm -rf build/ && ./build.sh
# incremental (player only, lib already built): ./build.sh fast

# droplay — no deps
g++ -std=c++17 -O2 -o droplay droplay.cpp

# hmisandbox — needs Unicorn Engine (ships in the pip 'unicorn' package)
pip install --break-system-packages unicorn
UC=/usr/local/lib/python3.*/dist-packages/unicorn
g++ -std=c++17 -O2 -o hmisandbox hmisandbox.cpp -I"$UC/include" -L"$UC/lib" -lunicorn -lpthread
LD_LIBRARY_PATH="$UC/lib" ./hmisandbox --self-test
```

## Usage quick reference

```bash
# Extract music + OPL banks from the game archive
./hogtool extract descent.hog -o ./music/
./hogtool extract descent.hog -o ./banks/ intmelo.bnk intdrum.bnk

# MT-32pi (native MT-32 mode — most authentic MIDI)
./hmpplay --mt32 -p 20:0 ./music/
# MT-32pi (GM/soundfont mode)
./hmpplay --gm -p 20:0 ./music/

# RetroWave via libADLMIDI (close, convenient)
./hmpplay_opl3 --bank int ./music/

# RetroWave byte-exact from a DOSBox capture
./droplay -l ./captures/game0.dro
```

Transport keys in all players: `n`/Space next, `p` prev, `l` loop, `+`/`-` tempo, `q` quit.

## Hard-won technical facts (do NOT relearn these the hard way)

### HMP format (HMI MIDI Protocol)
- Magic `HMIMIDIP` at offset 0. Track count: LE u32 at `0x30`. Tempo: LE u32 at `0x38`.
- `deviceTrackMappings[5][32]` (LE u32) at offset `0x80` — 5 device slots × 32 track indices.
- Track data starts at `0x308`; each track has a 12-byte header `[u32][length_u32][u32]`.
- Delta times use **HMI little-endian variable-length** (MSB-terminated, least-significant
  byte first) — the *opposite* byte order from standard MIDI VLQ.
- Track 0 is the conductor track; music is tracks 1..N.

### Timing (this caused two separate "blazing fast" bugs)
- The original HMI tick rate is `us_per_tick = 1,605,632 / (hmp_tempo * 1.6)`.
  `1,605,632` (0x188000) is the Set Tempo value DXX-Rebirth hardcodes; `time_div = tempo*1.6`.
- **`hmpplay.cpp`** (its own steady_clock sequencer) uses these directly — correct.
- **`hmpplay_opl3.cpp`** feeds an SMF to libADLMIDI. To survive libADLMIDI possibly
  ignoring a Set Tempo meta, encode timing into `time_div` against the 500,000 default:
  `time_div = round(500000 * hmp_tempo * 1.6 / 1605632)`, write Set Tempo = 500000.
- libADLMIDI hardware-serial chip has **no built-in timing** (`nativeGenerate()` returns
  silence instantly). You MUST drive it with `adl_tickEventsOnly()` + `adl_tickIterators()`
  and sleep the returned delay in real time. Do NOT use `adl_play()` for the serial chip —
  that races at CPU speed and is "flash speed".

### RetroWave serial protocol
- Device at `/dev/ttyACM0`, **2,000,000 baud** (`B2000000`). Critical: libADLMIDI's
  `ChipSerialPort::baud2enum()` caps at `B230400` and silently runs at the wrong speed
  (LED flickers, garbled/no sound). `build.sh` patches `src/chips/opl_serial_misc.h` to
  add `B2000000`. A clean rebuild (`rm -rf build/`) is required for the patch to take.
- Wire framing: 7-of-8 bit encoding, frame `[0x00 ... 0x02]`. Board byte `0x42`
  (= `0x21<<1`). Port0 write = `{0x42,0x12,0xe1,reg,0xe3,val,0xfb,val}`; port1 (OPL3
  second register set) = `{0x42,0x12,0xe5,reg,0xe7,val,0xfb,val}`. Reset = `0xfe` then `0xff`.

### Device track selection
- HMP files carry different track arrangements per device. For **OPL synthesis**,
  DXX-Rebirth's `hmp2mid()` plays **ALL** tracks (1..N) with no device filtering —
  `hmpplay_opl3` must NOT filter by device (doing so silences most of the song).
- For **MT-32** (raw MIDI to hardware), the MT-32 tracks (device index 1) are a distinct
  arrangement with MT-32 ROM patch numbers — `--mt32` selects them and sends SysEx init
  (master volume, Hall reverb, partial reserve; Roland DT1 checksum).
- Device indices (in `hmpplay`): 0=OPL 1=MT-32 2=GM 3=Roland GS 4=Tandy.

### libADLMIDI banks / volume model
- Use the **built-in** Descent banks via `adl_setBank()` (e.g. "HMI (Descent:: Int)").
  Do NOT hand-roll BNK→WOPL — that was removed after a 62-byte-instrument alignment bug.
- The official Descent Int bank uses `VOLUME_MODEL=9` = `VOLUME_HMI` (NOT 10 = HMI_OLD).
  Set `ADLMIDI_VolumeModel_AUTO` so the bank's own model is honored. Wrong volume model =
  notes sustain too long (libADLMIDI issue #223, a known/fixed bug).

### The fundamental ceiling (why hmpplay_opl3 ≠ DOSBox-X)
- DOSBox-X does **no** MIDI→OPL translation. It runs Descent's actual binary; the game's
  own **HMI driver** (`HMIMDRV.386` + `sosw1cr.lib`) generates the OPL register writes,
  and DOSBox-X passes them through verbatim. That is the ground truth.
- libADLMIDI is a clean-room reimplementation; "some voices missing / different" is the
  inherent signature of reimplementation, not a fixable bug.
- The released Descent source has the low-level sound code **removed** (HMI copyright).
  The HMI SOS driver exists only as binary `.lib`/`.386` (in `btb/hmi-sos`, `Wohlstand/SOSPLAY`).
  There is no source for the FM synthesis anywhere.

## hmisandbox — the exact-reproduction path (current open work)

Goal: run a DOS/4GW build of **SOSPLAY** (which links the real HMI SOS lib and loads
`HMIMDRV.386`) inside a minimal x86 sandbox, trap its OPL port writes, forward to RetroWave.
Exact output + real loop points, no DRO capture.

**DONE — the sandbox plays a song.** Full path works: LE loader → GDT/LDT/PSP/env →
DOS+DPMI service layer → Watcom CRT bring-up → real `HMIMDRV.386` loads → IRQ0 timer
injection drives the SOS sequencer → authentic OPL3 register writes stream to the
RetroWave framing. ~2800 OPL writes / 6 s, no faults. **See `STATUS.md` for the full
breakdown, the local build recipe (OpenWatcom in `~/watcom`, SOSPLAY), and the exact
hard-won facts (the LSL heap-sizing trap, LDT selectors, segment-base pointers, INT 8
chaining, case-insensitive opens).**

**Remaining (polish, not blocking playback):** on-hardware A/B vs DOSBox-X
(`-d ttyACM0`), transport-key behaviour (ESC/S/R/P), loop-point callback wiring, and a
rare callback `retf` #GP under load (the IRQ injector already rolls back a faulting tick).

**Build prerequisites (local machine):** OpenWatcom (build SOSPLAY.EXE from
`github.com/Wohlstand/SOSPLAY` — reachable from the local box) and the RetroWave hardware
for final validation. `dosbox-x` is installed as a cross-check
(`oplemu=retrowave_opl3`).

## Conventions & gotchas for editing

- Keep all players' UX consistent: same transport keys, directory-expansion (sorted, filtered
  by extension), `-l` loop, `-t` tempo, `-d` device.
- After ANY libADLMIDI-related change, `rm -rf build/ && ./build.sh` — incremental cmake will
  silently keep the old (unpatched) lib.
- `hmpplay_opl3` and `droplay` reuse the identical RetroWave serial framing — if you fix a bug
  in one, check the other.
- Don't reintroduce per-device track filtering into `hmpplay_opl3`.
- Source references used repeatedly: DXX-Rebirth `common/misc/hmp.cpp` (HMP parse, hmp2mid),
  ScummVM `audio/midiparser_hmp.cpp` (HMP header layout incl. device map), SudoMaker/RetroWave
  `RetroWaveLib/` (serial protocol), DOSBox-X `src/hardware/adlib.cpp` (RetroWave pass-through
  + DRO format), libADLMIDI (synthesis + serial chip).

## Licensing note

Mixed: GPLv2+ (DXX-Rebirth-derived HMP parsing), GPLv3+ (ScummVM-derived header layout),
AGPLv3 (RetroWave protocol), LGPL (libADLMIDI), GPLv2 (Unicorn). The HMI SOS `.lib`/`.386`
binaries and Descent `.bnk`/`.hmp` data are NOT redistributable — users supply their own from
a legitimate copy of the game. Keep game data out of the repo (see `.gitignore`).
