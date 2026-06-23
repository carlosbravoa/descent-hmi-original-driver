# Audit: Reproducing Descent's Exact OPL3 Output

## What we were trying to do vs. reality

The goal: make the standalone player produce the same OPL3 output Descent's own
HMI sound driver produced — proper instruments, correct note release, correct loop.

### Why we can't use "the original source"

- **Descent's released source** (videogamepreservation/descent, OpenSourcedGames/Descent)
  has the low-level sound code **removed** — Parallax didn't own the HMI copyright, so
  the FM driver was stripped before release. The released code only supports GM tracks.
- **HMI SOS source** (btb/hmi-sos, Wohlstand/SOSPLAY) ships only headers plus
  **pre-compiled `.lib` binaries**. The MIDI→OPL synthesis lives inside those binaries;
  the source for the FM driver was never published.

So there is no source-code copy of the exact FM driver anywhere. The only
reimplementation that exists is **libADLMIDI's HMI mode**, which the maintainer has
tuned specifically against Descent.

### The "notes sustain too long" symptom is a known, solved bug

libADLMIDI issue #223 ("Descent MIDI notes don't release") describes *exactly* the
symptom we hear: synth bass notes holding far too long on the FM tracks. The
maintainer fixed it. The fix has two parts:

1. **Correct volume model.** The Descent Int bank must use the **HMI** volume model
   (`VOLUME_HMI`, enum value **9**) together with the HMI frequency model. This governs
   how note-off/release and volume scaling behave — the wrong model is what makes notes
   ring out.
2. **Correct bank.** libADLMIDI ships the official, properly tuned Descent banks as
   WOPLX files (e.g. `fatman-2op-non-gm-descent-int.woplx`), which embed
   `VOLUME_MODEL=9`, `DEEP_TREMOLO=1`, `DEEP_VIBRATO=1`.

## The bug in our player

We were hand-converting the raw `intmelo.bnk` / `intdrum.bnk` into a WOPL blob and
hardcoding `volume_model = 0x0A` (**10 = VOLUME_HMI_OLD**) — the *older*, wrong HMI
variant, off by one from the correct `9 = VOLUME_HMI`. Combined with the fragility of
the hand-rolled WOPL (the 62-byte instrument bug we already hit), this is why notes
sustained wrong and instruments were off.

## The fix

Stop hand-converting banks. Use libADLMIDI's **built-in** Descent bank, which is the
maintainer's correct, tested data:

- `adl_setBank()` to the embedded "HMI (Descent:: Int)" bank, **or**
- `adl_openBankData()` with the shipped `fatman-2op-non-gm-descent-int.woplx`.

Then either:
- Let the bank's own volume model apply (`ADLMIDI_VolumeModel_AUTO`), which selects
  `VOLUME_HMI` from the bank metadata, **or**
- Explicitly call `adl_setVolumeRangeModel(adl, ADLMIDI_VolumeModel_HMI)`.

This is the closest possible reproduction without the original binary driver — and it
is exactly what chip-player-js and DXX-Rebirth use. The remaining tiny differences
(documented in issue #223) are inherent: even DXX-Rebirth notes "it can be bugs in the
original game engine" that a clean reimplementation won't replicate bit-for-bit.

## Recommendation

`hmpplay_opl3` should:
1. Drop the custom BNK→WOPL converter entirely.
2. Use the embedded Descent banks (`--bank int`, `--bank d2`, etc.) selected by
   `adl_setBank()`.
3. Default the volume model to `ADLMIDI_VolumeModel_AUTO` so the bank's own
   `VOLUME_MODEL=9` (HMI) is honored, with an option to force it.

This removes ~150 lines of fragile conversion code and uses the data the libADLMIDI
author specifically tuned for Descent.
