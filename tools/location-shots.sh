#!/bin/sh
# Screenshots of a saved network location: the trail and the tab named as
# the sidebar names it, and the dialog that saves or edits it (icon, color,
# and the folder it opens in, picked by walking the server). One private
# Xvfb session (tools/gui-session.sh); FLO_TEST_FAKE_GVFS stands in for two
# connected SFTP servers. Nothing outside the run directory is touched.
#
#   tools/location-shots.sh [COLORS_TOML] [OUT_DIR]
set -eu
here=$(cd "$(dirname "$0")/.." && pwd -P)
out=${2:-$here/docs/screenshots}
mkdir -p "$out"
X="python3 $here/tools/xdrive.py"
d=78
setup=$(mktemp "$here/build/manual-runs/location-setup-XXXXXX.sh")
cat > "$setup" <<'SETUP'
#!/bin/sh
run=$1
h=$run/home
g="$run/runtime/gvfs/sftp:host=box,user=ana"
n="$run/runtime/gvfs/sftp:host=nas,user=ana"
mkdir -p "$g/home/ana/proj/site" "$g/home/ana/proj/api" "$g/home/ana/proj/docs" "$g/home/ana/Music" \
    "$g/home/ana/Videos" "$g/home/ana/backups" "$g/srv/www" "$n/home/ana/fotos" "$n/srv/media" \
    "$h/.config/gtk-3.0" "$h/.config/flo"
echo "export FLO_TEST_FAKE_GVFS=$run/runtime/gvfs" >> "$run/env.sh"
printf "file://%s/Documents\nfile://%s/Projects\nsftp://box/home/ana/proj Proyecto\n" "$h" "$h" > "$h/.config/gtk-3.0/bookmarks"
printf "[view]\nrail-pinned=true\n[network]\nlooks=server,green,sftp://box/home/ana/proj\n" > "$h/.config/flo/flo.conf"
SETUP
chmod +x "$setup"
r=$(FLO_SESSION_THEME=${1:-} FLO_SESSION_SETUP=$setup sh "$here/tools/gui-session.sh" start $d "" 2>/dev/null | tail -1)
export DISPLAY=":$d"
shot() { $X sleep "$2" shot "$r/raw-$1.png"; magick "$r/raw-$1.png" -crop 1100x700+0+20 +repage "$out/$1.png"; }
sleep 3
# The saved row opens its folder: the trail and the tab say "Proyecto".
$X click 82 535; shot location-trail 1.2
$X key ctrl+l sleep 0.3 key ctrl+a type "$r/runtime/gvfs/sftp:host=box,user=ana/home/ana/proj/site" key Return
shot location-trail-deep 1.2
# Edit…: name, icon, color and the folder, walked from the saved one.
$X button 3 82 535 sleep 0.8 click 137 368; shot location-edit-dialog 1.0
# Up to /home/ana, the cloud in blue, then into Music, renamed, saved.
$X click 400 381 sleep 0.8 click 391 244 sleep 0.2 click 554 313 move 600 300; shot location-pick-folder 0.6
$X click 400 443 sleep 0.8 click 550 169 key ctrl+a type "Music on box" click 762 634 sleep 1.0
$X click 82 535; shot location-saved 1.2
# A connected server that is not saved yet: "Save in the sidebar…".
$X button 3 82 569 sleep 0.8; shot location-save-menu 0.4
$X click 180 514; shot location-save-new 1.0
$X key Escape
sh "$here/tools/gui-session.sh" stop "$r"
echo "$r"
