# Setup

Cloning the repo gives you **source + docs only** — no binaries and no game data (both
intentionally absent, for licensing). You supply two files from your own legitimate copy
of Descent; `./build.sh` fetches and builds everything else.

## 1. Drop your own files into `private/`

`private/` is gitignored — nothing in it is ever committed.

```bash
mkdir -p private
cp /path/to/descent/hmimdrv.386   private/      # the HMI driver     (required)
cp /path/to/descent.hog           private/      # your game archive  (music is extracted)
```

Already have the music extracted somewhere? Drop that folder as `private/music/` instead
of the `.hog` — it must contain the `.hmp`/`.hmq` songs, the `.bnk` banks, and
`descent.sng`.

## 2. Run the build

```bash
./build.sh
```

It prints a ✓ / • for each step and does the rest automatically:

- **Unicorn Engine** — auto-installed via `pip` if missing.
- **OpenWatcom** — detected; if absent it prints the one-time download step (the *only*
  manual install — see below).
- **SOSPLAY** (the HMI SOS library) — auto-cloned from GitHub into `third_party/`.
- **hmisandbox** + **hmpsos.exe** — compiled.
- **your driver + music** — copied into place / extracted with `hogtool`.

`./build.sh` is idempotent: re-run it after adding anything and it tells you exactly what
is still missing.

## 3. Play

```bash
./play_descent.sh private/music            # list the soundtrack + per-song banks
./play_descent.sh private/music game12     # one song
./play_descent.sh private/music all        # whole soundtrack
```

Transport during playback: `n`/Space/→ next, `p`/← previous, `q`/ESC quit,
`0`-`9` / `a`-`f` mute a channel.

## The one manual prerequisite: OpenWatcom

`hmpsos.exe` is a DOS/4GW program built with the Open Watcom C compiler. Download the
snapshot once and extract it to `~/watcom` (or set `WATCOM=/path`):

```bash
# github.com/open-watcom/open-watcom-v2 → Current-build → ow-snapshot.tar.xz
mkdir -p ~/watcom && tar -xJf ow-snapshot.tar.xz -C ~/watcom
```

`build.sh` does not auto-download it (it's ~100 MB) — it just detects it and prints this
step if it's missing.

## Notes

- **`hogtool`** (the `.hog` extractor) is built automatically from the sibling
  `descent-hmp-player` repo if that's checked out next to this one. If it isn't, either
  build `hogtool` yourself or drop a pre-extracted `private/music/` folder.
- **What never leaves your machine:** `hmimdrv.386`, your game music, and the
  locally-built `hmpsos.exe` (which links the HMI SOS library) are all non-redistributable.
  They live under `private/` and `testd/`, both gitignored. The repo carries only our own
  source.

See `README.md` for how it all works and the findings.
