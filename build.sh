#!/bin/bash
#
# build.sh — set up, build, and wire the sandboxed Descent player.
#
# YOU SUPPLY (from your own legitimate Descent copy — never committed):
#   private/hmimdrv.386     your Descent HMI driver                       [required]
#   private/descent.hog     your Descent archive (music is auto-extracted), OR
#   private/music/          a folder of pre-extracted .hmp/.hmq/.bnk + descent.sng
#
# This script handles everything else automatically:
#   • Unicorn Engine   — auto-installs via pip if missing
#   • OpenWatcom       — detected; if missing, prints how to get it (no auto-download)
#   • SOSPLAY/SOS lib  — auto-cloned from GitHub if missing
#   • builds ./hmisandbox and ./testd/hmpsos.exe
#   • copies your driver into place and extracts your music
#
# Re-run it any time — it is idempotent and prints exactly what is still missing.
# Env overrides:  UC=/path/to/unicorn   WATCOM=/path/to/watcom   SOSPLAY=/path/to/SOSPLAY
#
set -u
SB="$(cd "$(dirname "$0")" && pwd)"; cd "$SB"
PRIV="$SB/private"; THIRD="$SB/third_party"
say()  { printf '\n\033[1m==>\033[0m %s\n' "$*"; }
good() { printf '   \033[32m✓ %s\033[0m\n' "$*"; }
info() { printf '   \033[36m… %s\033[0m\n' "$*"; }
skip() { printf '   \033[33m• %s\033[0m\n' "$*"; }
die()  { printf '   \033[31m✗ %s\033[0m\n' "$*"; exit 1; }

mkdir -p "$PRIV" "$SB/testd"

# ── 0. Your own Descent files ────────────────────────────────────────────────
say "0/4  Your Descent files  (drop them in ./private/ — never committed)"
if   [ -f "$PRIV/hmimdrv.386" ];        then good "private/hmimdrv.386 found"
elif [ -f "$SB/testd/hmimdrv.386" ];    then good "testd/hmimdrv.386 found (legacy location)"
else skip "drop your Descent hmimdrv.386 into ./private/"
fi

# ── 1. Unicorn Engine (auto-pip) ─────────────────────────────────────────────
say "1/4  Unicorn Engine  (x86 CPU emulator the sandbox links)"
locate_uc() { python3 -c 'import os,unicorn;print(os.path.dirname(unicorn.__file__))' 2>/dev/null; }
[ -n "${UC:-}" ] || UC="$(locate_uc)"
if [ -z "${UC:-}" ] && [ ! -f /usr/include/unicorn/unicorn.h ]; then
    info "not found — installing via pip…"
    pip install --user unicorn >/dev/null 2>&1 \
      || pip install --break-system-packages unicorn >/dev/null 2>&1 || true
    UC="$(locate_uc)"
fi
UC_INC=""; UC_LIB=""; RUNLIB=""
if [ -n "${UC:-}" ] && [ -f "$UC/include/unicorn/unicorn.h" ]; then
    UC_INC="-I$UC/include"; UC_LIB="-L$UC/lib"; RUNLIB="$UC/lib"; good "Unicorn (pip): $UC"
elif [ -f /usr/include/unicorn/unicorn.h ]; then good "Unicorn (system)"
else die "Unicorn not found and pip install failed.
       Try:  pip install --break-system-packages unicorn
       or set UC=/path/to/unicorn (a dir with include/ and lib/)."
fi

# ── 2. Build hmisandbox ──────────────────────────────────────────────────────
say "2/4  hmisandbox  (the sandbox host + OPL3→RetroWave)"
g++ -std=c++17 -O2 -o hmisandbox hmisandbox.cpp $UC_INC $UC_LIB -lunicorn -lpthread \
    || die "hmisandbox failed to compile"
good "built ./hmisandbox"
[ -n "$RUNLIB" ] && echo "$RUNLIB" > .unicorn_libpath
LD_LIBRARY_PATH="${RUNLIB:-}" ./hmisandbox --self-test >/dev/null 2>&1 \
    && good "self-test passed (OPL trap pipeline OK)" || skip "self-test did not pass cleanly"

# ── 3. hmpsos.exe (DOS/4GW guest) — needs OpenWatcom + the SOS library ────────
say "3/4  hmpsos.exe  (DOS guest player; needs OpenWatcom + HMI SOS lib)"
WATCOM="${WATCOM:-$HOME/watcom}"
WCC="$WATCOM/binl64/wcc386"; [ -x "$WCC" ] || WCC="$WATCOM/binl/wcc386"

# Locate the SOS library (SOSPLAY); auto-clone if absent.
if [ -z "${SOSPLAY:-}" ]; then
    for d in "$THIRD/SOSPLAY" /tmp/SOSPLAY "$SB/SOSPLAY" "$HOME/SOSPLAY" "$HOME/src/SOSPLAY"; do
        [ -f "$d/sos/lib/sosw1cr.lib" ] && SOSPLAY="$d" && break
    done
fi
if [ -z "${SOSPLAY:-}" ]; then
    info "SOSPLAY (HMI SOS library) not found — cloning from GitHub…"
    git clone --depth=1 https://github.com/Wohlstand/SOSPLAY "$THIRD/SOSPLAY" >/dev/null 2>&1 \
        && SOSPLAY="$THIRD/SOSPLAY" || true
fi

if [ ! -x "$WCC" ]; then
    skip "OpenWatcom not found at WATCOM=$WATCOM."
    skip "Install once (~100 MB): get the OpenWatcom v2 snapshot from"
    skip "  https://github.com/open-watcom/open-watcom-v2  (Current-build → ow-snapshot.tar.xz)"
    skip "  extract it to ~/watcom  (or set WATCOM=/path), then re-run.  See SETUP.md."
elif [ -z "${SOSPLAY:-}" ] || [ ! -f "$SOSPLAY/sos/lib/sosw1cr.lib" ]; then
    skip "HMI SOS library unavailable (SOSPLAY clone failed?). Clone it yourself and set SOSPLAY=/path:"
    skip "  git clone https://github.com/Wohlstand/SOSPLAY"
else
    good "OpenWatcom: $WATCOM"
    good "HMI SOS:    $SOSPLAY"
    ( cd "$SOSPLAY"
      export WATCOM PATH="$(dirname "$WCC"):$PATH" INCLUDE="$WATCOM/h"
      cp "$SB/hmpsos.c" .
      # -s is REQUIRED: it disables Watcom's stack probe, which false-trips in our ISR.
      wcc386 -q -s -i=sos/include -bt=dos4g -dDPMI hmpsos.c >/dev/null \
          && wlink option quiet n hmpsos d all libp sos/lib libr sosw1cr f hmpsos system dos4g >/dev/null \
          && cp -f hmpsos.exe "$SB/testd/"
    ) && good "built testd/hmpsos.exe" || skip "hmpsos.exe build failed (see errors above)"
    [ -f "$SOSPLAY/midi2hmi.exe" ] && cp -f "$SOSPLAY/midi2hmi.exe" "$SB/testd/" 2>/dev/null && good "staged midi2hmi.exe"
fi

# ── 4. Your music: driver into place, extract from descent.hog if needed ──────
say "4/4  Music + driver"
[ -f "$PRIV/hmimdrv.386" ] && cp -f "$PRIV/hmimdrv.386" "$SB/testd/"
have_drv=0; [ -f "$SB/testd/hmimdrv.386" ] && have_drv=1
[ "$have_drv" = 1 ] && good "driver in place (testd/hmimdrv.386)" || skip "no hmimdrv.386 yet (drop it in ./private/)"

# Find or build hogtool (our GPLv2 extractor; source lives in the sibling repo).
HOG=""
for h in "$SB/hogtool" "$(command -v hogtool 2>/dev/null || true)" "$SB/../descent-hmp-player/hogtool"; do
    [ -n "$h" ] && [ -x "$h" ] && HOG="$h" && break
done
if [ -z "$HOG" ] && [ -f "$SB/../descent-hmp-player/hogtool.c" ]; then
    gcc -O2 -o "$SB/hogtool" "$SB/../descent-hmp-player/hogtool.c" 2>/dev/null && HOG="$SB/hogtool"
fi

MUSIC=""
if ls "$PRIV/music"/*.hmp >/dev/null 2>&1; then
    MUSIC="$PRIV/music"; good "music: private/music/ ($(ls "$PRIV/music"/*.hm* 2>/dev/null | wc -l) songs)"
elif [ -f "$PRIV/descent.hog" ] && [ -n "$HOG" ]; then
    info "extracting music from private/descent.hog…"
    mkdir -p "$PRIV/music"
    "$HOG" extract "$PRIV/descent.hog" -o "$PRIV/music" >/dev/null 2>&1 \
        && { MUSIC="$PRIV/music"; good "extracted to private/music/"; } \
        || skip "extraction failed — check private/descent.hog"
elif [ -f "$PRIV/descent.hog" ]; then
    skip "have private/descent.hog but no hogtool — build it (sibling repo) then re-run"
else
    skip "drop your descent.hog (or a pre-extracted music/ folder) into ./private/"
fi

# ── Summary ──────────────────────────────────────────────────────────────────
echo
if [ -x hmisandbox ] && [ -f testd/hmpsos.exe ] && [ "$have_drv" = 1 ] && [ -n "$MUSIC" ]; then
    rel="${MUSIC#$SB/}"
    say "Ready! Play the soundtrack:"
    echo "   ./play_descent.sh $rel              # list songs + per-song banks"
    echo "   ./play_descent.sh $rel game12       # one song"
    echo "   ./play_descent.sh $rel all          # whole soundtrack (n/p/q transport)"
else
    say "Almost there — remaining steps, then re-run ./build.sh:"
    [ -x hmisandbox ]       || echo "   • hmisandbox didn't build (see errors above)"
    [ -f testd/hmpsos.exe ] || echo "   • install OpenWatcom (see step 3 / SETUP.md) to build hmpsos.exe"
    [ "$have_drv" = 1 ]     || echo "   • drop your Descent hmimdrv.386 into ./private/"
    [ -n "$MUSIC" ]         || echo "   • drop your descent.hog (or music/) into ./private/"
fi
exit 0
