#!/bin/sh
# make-film.sh INPUT OUTPUT.pbf [FPS] [WIDTH] - convert a 4:3 video to a PBF film for pbfilm (host side).
#   Scales to WIDTH (default 540, the whole pixel-mode width) x 3/4 of it, rounded up to a multiple of 8
#   with white rows, grey, light temporal denoise (film grain would otherwise flicker every pixel),
#   then pbf-encode dithers and delta-codes it. FPS default 12: hand-drawn animation is mostly
#   drawn on twos (12 drawings a second at 24 fps), so 12 keeps every drawing.
#   Needs ffmpeg and a C compiler. PBF_PRE: filters before scaling (e.g. crop=484:380:58:48 to cut a
#   film scan's sprocket holes and soundtrack); PBF_FILTER: filters on the grey picture (e.g.
#   eq=contrast=1.3). PBF_ASPECT: picture width/height after PBF_PRE (default 4/3).
#   PBF_SIDEWAYS=1: full screen with the PaperS3 held sideways (pbgfx=3): the picture is up to
#   960x540, turned a quarter clockwise into the 540x960 portrait panel (2 = anticlockwise).
#   WIDTH is then ignored. PBF_HYST: pbf-encode's dither hysteresis in grey levels (default 16);
#   PBF_CUT: its scene-cut threshold (default 40, 0 = no cleans).
set -eu
[ $# -ge 2 ] || { echo "usage: $0 INPUT OUTPUT.pbf [FPS] [WIDTH]" >&2; exit 2; }
in=$1 out=$2 fps=${3:-12} w=${4:-540}
here=$(cd "$(dirname "$0")" && pwd)
enc=${TMPDIR:-/tmp}/pbf-encode.$$
trap 'rm -f "$enc"' EXIT
cc -O2 -Wall -o "$enc" "$here/pbf-encode.c"
side=${PBF_SIDEWAYS:-0}
if [ "$side" != 0 ]; then
    # Picture size in its own orientation: 540 high, width from the aspect ratio, at most 960.
    set -- $(awk -v a="${PBF_ASPECT:-4/3}" 'BEGIN{n=split(a,p,"/");r=n>1?p[1]/p[2]:p[1];h=540;w=int(h*r+0.5)
        if(w>960){w=960;h=int(w/r+0.5)};w-=w%2;h-=h%2;print w, h}')
    fw=$1 fh=$2 fwp=$(( ($1 + 7) / 8 * 8 ))
    # Turned: portrait columns = picture rows (fh <= 540), portrait height = picture width.
    ffmpeg -v error -i "$in" -an -vf "${PBF_PRE:+$PBF_PRE,}fps=$fps,scale=$fw:$fh:flags=lanczos,format=gray,hqdn3d=3:3:6:6${PBF_FILTER:+,$PBF_FILTER},transpose=$side,pad=$fh:$fwp:0:$(( (fwp - fw) / 2 )):white" \
        -f rawvideo -pix_fmt gray - | "$enc" "$fh" "$fwp" "$fps" "${PBF_HYST:-16}" "${PBF_CUT:-40}" > "$out"
    exit
fi
# Height from the aspect ratio; past the window's 432 rows, the width shrinks instead (centered by pbfilm).
set -- $(awk -v w="$w" -v a="${PBF_ASPECT:-4/3}" 'BEGIN{n=split(a,p,"/");r=n>1?p[1]/p[2]:p[1];h=int(w/r+0.5)
    if(h>432){h=432;w=int(h*r+0.5);w-=w%2};h-=h%2;print w, h}')
w=$1 h=$2
hp=$(( (h + 7) / 8 * 8 ))
ffmpeg -v error -i "$in" -an -vf "${PBF_PRE:+$PBF_PRE,}fps=$fps,scale=$w:$h:flags=lanczos,format=gray,hqdn3d=3:3:6:6${PBF_FILTER:+,$PBF_FILTER},pad=$w:$hp:0:$(( (hp - h) / 2 )):white" \
    -f rawvideo -pix_fmt gray - | "$enc" "$w" "$hp" "$fps" "${PBF_HYST:-16}" "${PBF_CUT:-40}" > "$out"
