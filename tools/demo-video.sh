#!/bin/sh
# Records a short tour of Flo in a private Xvfb session (tools/gui-session.sh)
# while sampling its memory from /proc every 200 ms. Writes RUN_DIR/tour.mp4
# (the window, 30 fps) and RUN_DIR/mem.tsv (seconds since the recording
# began, Flo's PSS and the PSS of Flo plus its helpers, in KiB). Nothing is
# deleted; every run stays in build/manual-runs.
#
#   tools/demo-video.sh COLORS_TOML
set -eu
here=$(cd "$(dirname "$0")/.." && pwd -P)
X="python3 $here/tools/xdrive.py"
d=74
r=$(FLO_SESSION_THEME=$1 FLO_SESSION_SCREEN=1280x800x24 sh "$here/tools/gui-session.sh" start $d 2>/dev/null | tail -1)
export DISPLAY=":$d"
sleep 3
pid=$(pgrep -n -f "^$here/build/flo $r/home")
pss() { awk '/^Pss:/ { print $2 }' "/proc/$1/smaps_rollup" 2>/dev/null || echo 0; }

ffmpeg -loglevel error -f x11grab -video_size 1100x720 -framerate 30 -i ":$d+0,0" \
  -c:v libx264 -preset veryfast -crf 16 -pix_fmt yuv420p "$r/tour.mp4" &
rec=$!
t0=$(date +%s.%N)
(
  while kill -0 "$pid" 2>/dev/null; do
    total=$(pss "$pid")
    main=$total
    for k in $(cat /proc/$pid/task/*/children 2>/dev/null); do total=$((total + $(pss "$k"))); done
    printf '%s\t%s\t%s\n' "$(awk -v a="$(date +%s.%N)" -v b="$t0" "BEGIN { printf \"%.2f\", a - b }")" "$main" "$total"
    sleep 0.2
  done
) > "$r/mem.tsv" &
sampler=$!

$X move 700 500 sleep 1.5
$X move 26 300 sleep 1.4 click 60 480 sleep 0.4 move 700 500 sleep 2.2
$X key ctrl+5 sleep 3.2
$X key ctrl+2 sleep 1.8
$X key ctrl+3 sleep 1.8
$X key ctrl+4 sleep 3.0
$X key ctrl+1 sleep 1.0 type "0049" sleep 1.8 key Escape sleep 0.8
$X key ctrl+shift+p sleep 1.6 key Escape sleep 0.6
$X key ctrl+5 sleep 2.5

kill -INT "$rec"; wait "$rec" || true
kill "$sampler" 2>/dev/null || true
sh "$here/tools/gui-session.sh" stop "$r"
echo "$r"
