#!/bin/bash
# Standalone Descent OPL3 music player (real HMI driver via hmisandbox -> RetroWave).
#
#   play_descent.sh <music_dir> [song|all] [device]
#     <music_dir> : dir with the .hmp songs, the .bnk banks, and descent.sng
#     song        : e.g. game12 (or game12.hmp). Omit to list; "all" plays them in order.
#     device      : ttyACM0 (RetroWave) or - (dry-run). Default ttyACM0.
#
# The per-song instrument banks come from descent.sng (Descent's own song list).
set -e
DIR="${1:?usage: play_descent.sh <music_dir> [song|all] [ttyACM0|-]}"
SEL="$2"; DEV="${3:-ttyACM0}"
SB="$(cd "$(dirname "$0")" && pwd)"
# Unicorn runtime lib dir: from build.sh (.unicorn_libpath), else a sensible default.
RUNLIB="$(cat "$SB/.unicorn_libpath" 2>/dev/null)"
[ -n "$RUNLIB" ] || RUNLIB="$(echo ~/.local/lib/python3.*/site-packages/unicorn/lib | awk '{print $1}')"
SNG="$DIR/descent.sng"
[ -f "$SNG" ] || { echo "No descent.sng in $DIR — extract it from descent.hog first."; exit 1; }

play_one() {   # song.hmp(from .sng) mel drm
    # Many songs ship an OPL3 version (.hmq, richer/more tracks) plus an OPL2 one (.hmp);
    # on an OPL3 chip (the RetroWave) Descent loads .hmq when present. Same bank either way.
    local base="${1%.hmp}" file="$1"
    [ -f "$DIR/$base.hmq" ] && file="$base.hmq"
    echo ">>> $file   banks: $2 / $3   ([n/Space] next  [p/←] prev  [q/ESC] quit)"
    LD_LIBRARY_PATH="$RUNLIB" "$SB/hmisandbox" -d "$DEV" "$SB/testd/hmpsos.exe" \
        "$DIR/$file" "$DIR/$2" "$DIR/$3"
    # returns the guest's transport code: 0=next, 2=prev, 3=quit (1=error)
}

if [ -z "$SEL" ]; then
    echo "Songs in $DIR (from descent.sng; * = OPL3 .hmq used):"
    while IFS=$'\t' read -r hmp mel drm; do
        [ -n "$hmp" ] || continue
        base="${hmp%.hmp}"; tag=" "; [ -f "$DIR/$base.hmq" ] && tag="*"
        printf "  %s %-12s -> %s / %s\n" "$tag" "$base" "$mel" "$drm"
    done < <(tr -d '\r' < "$SNG")
    echo; echo "Play one:  $0 $DIR game12"
    echo "Play all:  $0 $DIR all"
    exit 0
fi

if [ "$SEL" = all ]; then
    # Read the whole list into an array FIRST (not a pipe), so each hmpsos run keeps
    # the keyboard as its stdin (a piped while-loop would feed the song list to it as
    # keypresses). Each track loops until you press a transport key; the guest's exit
    # code drives navigation: 0=next, 2=prev, 3=quit.
    mapfile -t LINES < <(tr -d '\r' < "$SNG" | awk -F'\t' 'NF>=3{print $1"\t"$2"\t"$3}')
    n=${#LINES[@]}
    echo "Playing $n tracks.   [n/Space] next   [p/←] prev   [q/ESC] quit"
    idx=0
    while [ "$idx" -ge 0 ] && [ "$idx" -lt "$n" ]; do
        IFS=$'\t' read -r hmp mel drm <<< "${LINES[$idx]}"
        rc=0
        [ -f "$DIR/$hmp" ] && { play_one "$hmp" "$mel" "$drm" || rc=$?; }
        case "$rc" in
            2) idx=$((idx - 1)); [ "$idx" -lt 0 ] && idx=0 ;;  # prev (clamp at first)
            3) echo "Quit."; break ;;                          # quit the playlist
            *) idx=$((idx + 1)) ;;                             # next / song ended
        esac
    done
else
    base="${SEL%.hmp}.hmp"
    line=$(tr -d '\r' < "$SNG" | awk -F'\t' -v s="$base" '$1==s{print;exit}')
    [ -n "$line" ] || { echo "'$base' not in descent.sng"; exit 1; }
    play_one "$(echo "$line"|cut -f1)" "$(echo "$line"|cut -f2)" "$(echo "$line"|cut -f3)" || true
fi
