# sandboxed-descent-player

**A standalone, on-demand player for Descent 1's music on real OPL3 hardware — using
Descent's *actual* HMI sound driver.**

Descent (1995) has no in-game music test: to hear a track you had to be playing that
level. This project lets you play any song from the soundtrack on demand, byte-faithfully,
by running Descent's real `HMIMDRV.386` FM driver inside a tiny x86 sandbox and forwarding
its OPL3 register writes to a **RetroWave OPL3 Express** (a real YMF262 on USB serial).

> Status: **working.** The full soundtrack plays on hardware with the correct per-song
> instrument banks. A few songs sound very slightly off vs. the original; see
> [Known issues](#known-issues).

---

## Quick start

A clone gives you **source + docs only** — nothing here is clone-and-run, for licensing
reasons. You drop two of your own Descent files into `private/`, then `./build.sh` fetches
and builds everything else (see [Building](#building) / `SETUP.md`):

```bash
# 1. Drop your own (non-redistributable) files in — private/ is gitignored
mkdir -p private
cp /path/to/descent/hmimdrv.386  private/      # the HMI driver     (required)
cp /path/to/descent.hog          private/      # your archive (music auto-extracted)

# 2. Build — auto-installs Unicorn, clones the SOS lib, builds everything, extracts music.
#    (OpenWatcom is the one manual install; build.sh prints how if it's missing.)
./build.sh

# 3. Play
./play_descent.sh private/music              # list the soundtrack + per-song banks
./play_descent.sh private/music game12       # play one song (default device: ttyACM0)
./play_descent.sh private/music all          # whole soundtrack (n=next, p=prev, q=quit)
./play_descent.sh private/music game12 -     # dry run (no hardware; just logs)
```

The player reads `descent.sng` to pick the correct instrument bank per song, and prefers
the OPL3 `.hmq` version when present. (Already have the music extracted? Drop that folder
as `private/music/` instead of the `.hog`.)

**Transport keys during playback:**
- `n` / `Space` / `→` — next song
- `p` / `←` — previous song
- `q` / `ESC` — quit the playlist
- `0`-`9` / `a`-`f` — mute/unmute a MIDI channel (handy for debugging an arrangement)
- any other key is ignored; each song loops until you pick a transport key

In single-song mode any of `n`/`p`/`q` just ends playback. Navigation in `all` mode is
driven by the guest's exit code (`0`=next, `2`=prev, `3`=quit), read by `play_descent.sh`.

---

## How it works

```
  hmpsos.exe  (DOS/4GW, built with OpenWatcom; links the real HMI SOS library)
       │  parses the .hmp itself, feeds MIDI events to the genuine HMIMDRV.386
       ▼
  ┌──────────────────────────────────────────────────────────────┐
  │ hmisandbox  (native Linux, Unicorn Engine x86 emulator)       │
  │   • DOS/4GW LE loader + minimal INT 21h / INT 31h (DPMI)      │
  │   • PIT timer + IRQ0 injection → drives the SOS sequencer     │
  │   • traps OUT 0x388-0x38B (OPL3 register writes) ──┐          │
  └────────────────────────────────────────────────────│──────────┘
                                                         ▼
                       RetroWave 7-of-8 serial framing → /dev/ttyACM0 (2 Mbaud)
```

The point is **authenticity**: the FM synthesis is done by Descent's own driver, not a
reimplementation. `hmisandbox` is just enough of a DOS/4GW environment to run a small
DOS program (`hmpsos`) that loads the driver and plays a song; every OPL register write the
driver makes is forwarded verbatim to the real chip.

### Components

| File | Lang | What it does |
|------|------|--------------|
| `hmisandbox.cpp` | C++ | The x86 sandbox: DOS/4GW loader, DOS/DPMI services, timer, OPL3→RetroWave trap |
| `hmpsos.c` | C (Watcom) | The guest player: parses `.hmp`, feeds events to `HMIMDRV.386`, channel mute keys |
| `play_descent.sh` | bash | Front-end: reads `descent.sng`, resolves song+banks, drives `hmisandbox` |
| `hmp2mid.py` | Python | `.hmp` → standard MIDI (handy for the SC-55 / GM path or `midi2hmi`) |
| `hogtool` | C | List/extract Descent `.hog` archives (in the sibling `descent-hmp-player` repo) |

`hmp2hmi013195.py` and the `sosplay`/`sos3` experiments are dead ends kept for reference
(see [Findings](#findings--hard-won-knowledge)).

---

## Building

You need three things, all on the local machine.

### 1. Unicorn Engine (for `hmisandbox`)
```bash
pip install --break-system-packages unicorn         # ships headers + lib
UC=~/.local/lib/python3.*/site-packages/unicorn
g++ -std=c++17 -O2 -o hmisandbox hmisandbox.cpp -I"$UC/include" -L"$UC/lib" -lunicorn -lpthread
# run with:  LD_LIBRARY_PATH="$UC/lib" ./hmisandbox ...
```

### 2. OpenWatcom + the HMI SOS library (to build `hmpsos.exe`)
The guest player must be a DOS/4GW program that links the genuine HMI SOS library and loads
`HMIMDRV.386`. Get OpenWatcom and the SOS lib from `github.com/Wohlstand/SOSPLAY`:
```bash
# OpenWatcom snapshot (extract to ~/watcom); SOSPLAY repo to /tmp/SOSPLAY
export WATCOM=~/watcom PATH=~/watcom/binl64:$PATH INCLUDE=~/watcom/h
cd /tmp/SOSPLAY
cp hmpsos.c .                 # this repo's hmpsos.c
wcc386 -q -s -i=sos/include -bt=dos4g -dDPMI hmpsos.c     # -s is REQUIRED (see Findings)
wlink option quiet n hmpsos d all libp sos/lib libr sosw1cr f hmpsos system dos4g
cp hmpsos.exe ~/devel/games/sandboxed-descent-player/testd/
```

### 3. The driver + banks (your own legitimate Descent copy)
`testd/` needs `hmimdrv.386` (use Descent's own from the game, the most authentic). The
banks and songs come from `descent.hog` via `hogtool`.

> **Licensing:** the HMI SOS `.lib`/`.386` binaries and the Descent `.bnk`/`.hmp` data are
> **not redistributable**. Supply your own from a legitimate copy of the game. Keep game
> data out of the repo.

---

## The soundtrack: per-song instrument banks

Descent ships **four** OPL instrument-bank pairs and maps each song to one of them in
`descent.sng` (its own song-list file). The player reads this automatically.

| Bank pair | Character | Songs |
|---|---|---|
| `melodic` / `drum` | generic AdLib GM set (`am###`) | briefing, credits, game04-07, 09, 10, 12, 15-17, 19, 20 |
| `intmelo` / `intdrum` | custom FM | endlevel, endgame, game03, 11, 13, 14, 18, 21 |
| `hammelo` / `hamdrum` | custom FM | **descent (intro)**, game01, 02, 22 |
| `rickmelo` / `rickdrum` | custom FM | **game08 only** |

`.hmp` vs `.hmq`: many songs ship two versions — `.hmp` (OPL2, fewer tracks) and `.hmq`
(OPL3, richer, more tracks). On OPL3 hardware the player prefers `.hmq` (falls back to
`.hmp`). The bank is the same for both. *This `.hmp`/`.hmq` preference is inferred, not
authoritative — see [Known issues](#known-issues).*

---

## Findings & hard-won knowledge

This was a long debugging journey. The non-obvious facts, so nobody relearns them:

### The instrument bank is everything
- Descent uses a **different bank per song** (`descent.sng`). Using one bank for all songs
  makes ~half the tracks go silent: a track whose program number is a `nosound` placeholder
  in the wrong bank produces no sound **and steals OPL voices** from the real tracks,
  thinning the whole song. This was the single biggest source of "missing tracks."
- **libADLMIDI / DXX-Rebirth ignore `descent.sng`'s bank columns entirely** — their parser
  reads only the song filename and stops at the first whitespace, then plays everything
  through one built-in bank. So they render the wrong instruments for most songs. Using the
  real per-song `.bnk` (as this player does) is more faithful.
- The `.bnk` files are AdLib `ADLIB-` format: header, a 128-entry name list (12 bytes each:
  `u16 index, u8 used, 9-byte name`), then 30-byte FM records. Program N → instrument N.

### HMP / HMQ format
- Magic `HMIMIDIP` at offset 0. Track count: LE u32 at `0x30`. Tempo: LE u32 at `0x38`.
  `deviceTrackMappings` region at `0x80` (not cleanly decodable; we don't rely on it).
  Tracks start at `0x308`; each track is a 12-byte header `[u32][len_u32][u32]` (len includes
  the header) followed by data; tracks are sequential.
- Delta times are **HMI little-endian variable-length** (MSB-terminated, least-significant
  byte first) — the opposite byte order from standard MIDI VLQ.
- Tick rate: `tick_hz = tempo * 1.6 * 1e6 / 1,605,632` (DXX-Rebirth's hardcoded Set-Tempo
  value `0x188000`). For tempo 120 that's ~120 Hz.
- `.hmq` is the same container, just the OPL3 arrangement (more tracks, GM-range programs).
  The released Descent source has **no `.hmq` handling** — the selection logic was in the
  stripped HMI sound code.

### The DOS/4GW sandbox (hmisandbox)
- **Heap sizing via `LSL`.** The Watcom CRT sizes its near-heap from the DS segment limit
  with `LSL`. A flat 4 GB DS yields `0xFFFFFFFF`, which the brk treats as its error sentinel
  → every `malloc` fails. Returning `EBX` low byte `0x3A` from INT 21h/30h selects a heap
  "type" that uses the `PSP[0x5c]` break base instead. (One of the strangest bugs here.)
- DOS/4GW programs run with **LDT** selectors: DS/SS/ES=0x14, CS=0x1C, PSP=0x24, env=0x2C.
- INT 21h handlers must honor the **current DS segment base** — SOS loads custom data
  selectors; treating pointers as flat corrupts the descriptor tables.
- INT 21h read/write use the **32-bit `ECX` count / `EAX` result** under DOS/4GW (not 16-bit
  `CX`/`AX`) — needed for files >64 KB (e.g. the intro `descent.hmp`, 72 KB).
- File handles 0-4 are reserved (stdin/out/err/aux/prn); guest file opens must return ≥ 5.
- The guest opens `HMIMDRV.386` uppercase but Linux is case-sensitive → resolve file opens
  case-insensitively (and try the literal path first).
- **IRQ0 injection:** the SOS sequencer advances from a PIT-timer ISR. We snapshot the full
  CPU context (`uc_context`), push an IRETD frame, run the installed INT 8 handler, then
  restore the context — so the ISR's memory effects (sequencer progress + OPL writes) persist
  but a faulting tick can't corrupt the main thread.
- `hmpsos.c` **must be built with `wcc386 -s`** — Watcom's stack-overflow probe false-trips
  when the sequencer callback runs inside the injected ISR.

### RetroWave serial protocol
- `/dev/ttyACM0`, **2,000,000 baud** (`B2000000`). 7-of-8 bit framing, frame `[0x00 … 0x02]`.
  Board byte `0x42`. Port0 write `{0x42,0x12,0xe1,reg,0xe3,val,0xfb,val}`; port1 (OPL3 second
  register set) `{0x42,0x12,0xe5,reg,0xe7,val,0xfb,val}`. Reset = `0xfe` then `0xff`.

### Dead ends (so you don't repeat them)
- **sos3 `HMIMIDIP013195` converter** (`hmp2hmi013195.py`): the bundled SOS libs only parse
  `HMI-MIDISONG` (sos4) or `HMIMIDIP013195` (sos3); neither matches Descent's `HMIMIDIP`.
  Shifting tracks `0x308→0x388` makes sos3 *load* the file, but playback was wrong (the
  format isn't a clean match). Abandoned in favor of feeding the driver directly.
- **midi2hmi pipeline**: `.hmp` → MIDI → HMI's own `midi2hmi.exe` → MIDISONG → `sosplay`.
  Works, but the simpler direct-feed path (`hmpsos`) is cleaner and avoids re-encoding.
- **ch9 remap / voice-management theories**: red herrings. ch9 is correctly percussion; the
  thinness was the wrong bank, not voice management.

---

## Known issues

- **`.hmp` vs `.hmq` is inferred, not authoritative.** We prefer `.hmq` on OPL3, validated
  against DOSBox-X for only one song (`game01`). A few songs sound slightly off; the file
  choice or our raw event-feed (vs HMI's full song sequencer) are the likely causes.
- **Recurring `#GP`** in the SOS callback path (a far `retf` at `sosw1cr ~0x13f07`) fires
  more with many active channels. It's auto-recovered (context restore) but may drop an
  occasional note.
- **No loop points.** HMI branch/loop events aren't wired; the player just repeats the whole
  song. `all` mode requires a `q` press to advance rather than auto-advancing.

### Getting authoritative ground truth
The definitive check is a **DRO capture from DOSBox-X** (the real game's exact OPL register
stream) diffed against our output — it would settle the `.hmp`/`.hmq` rule and per-song
accuracy. Disassembling Descent's binary for the file/bank-selection logic is the other
authoritative route.

---

## Credits & licensing

- **HMI Sound Operating System** + `HMIMDRV.386` by Human Machine Interfaces (driver binary
  from your Descent copy; not redistributable).
- **SOSPLAY** and the SOS headers/lib bundling by Vitaly Novichkov (Wohlstand), MIT.
- **RetroWave** serial protocol by SudoMaker, AGPLv3.
- **Unicorn Engine**, GPLv2.
- HMP parsing/timing facts derived from **DXX-Rebirth** (`common/misc/hmp.cpp`,
  `similar/main/songs.cpp`), GPLv2+, and **ScummVM** (`audio/midiparser_hmp.cpp`), GPLv3+.
- Descent `.hmp`/`.hmq`/`.bnk`/`descent.sng` data © Parallax/Interplay — **not
  redistributable**; supply your own.

See `STATUS.md` for the detailed engineering log, `SANDBOX_DESIGN.md` for the original
sandbox design, and `AUDIT.md` for why exact reproduction is hard.
