#!/bin/sh
# Screenshots of the home trail, the rail without repeated bookmarks and a
# saved network location (its menu and its edit dialog), in one private
# Xvfb session (tools/gui-session.sh). FLO_TEST_FAKE_GVFS stands in for a
# connected SFTP server. Nothing outside the run directory is touched.
#
#   tools/network-shots.sh [COLORS_TOML] [OUT_DIR]
set -eu
here=$(cd "$(dirname "$0")/.." && pwd -P)
out=${2:-$here/docs/screenshots}
mkdir -p "$out"
X="python3 $here/tools/xdrive.py"
d=76
setup=$(mktemp "$here/build/manual-runs/network-setup-XXXXXX.sh")
cat > "$setup" <<'SETUP'
#!/bin/sh
run=$1
h=$run/home
mkdir -p "$run/runtime/gvfs/sftp:host=box,user=ana/home/ana/proj/site" "$h/Projects/flo/src" "$h/.config/gtk-3.0" "$h/.config/flo"
echo "export FLO_TEST_FAKE_GVFS=$run/runtime/gvfs" >> "$run/env.sh"
# Documents is a place and a bookmark: the rail lists it once.
printf "file://%s/Documents\nfile://%s/Projects\nsftp://box/home/ana/proj Proyecto\n" "$h" "$h" > "$h/.config/gtk-3.0/bookmarks"
printf "[view]\nrail-pinned=true\n[network]\nlooks=server,green,sftp://box/home/ana/proj\n" > "$h/.config/flo/flo.conf"
SETUP
chmod +x "$setup"
r=$(FLO_SESSION_THEME=${1:-} FLO_SESSION_SETUP=$setup sh "$here/tools/gui-session.sh" start $d "" 2>/dev/null | tail -1)
export DISPLAY=":$d"
shot() { $X sleep "$2" shot "$r/raw-$1.png"; magick "$r/raw-$1.png" -crop 1100x700+0+20 +repage "$out/$1.png"; }
sleep 3
# Home: the house and the user name in the trail and the tab; Documents
# is listed once (Places), Projects under Bookmarks.
shot home-trail 0.5
$X key ctrl+l sleep 0.3 key ctrl+a type "$r/home/Projects/flo/src" key Return; shot home-trail-deep 1.2
# Inside the connected server: the saved row offers "Open here from now on".
$X key ctrl+l sleep 0.3 key ctrl+a type "$r/runtime/gvfs/sftp:host=box,user=ana/home/ana/proj/site" key Return sleep 1.2
$X button 3 82 535 sleep 0.8 move 200 425; shot network-icon-menu 0.9
$X key Escape sleep 0.3 key Escape sleep 0.3 button 3 82 535 sleep 0.7 click 200 397 sleep 0.8
$X button 3 82 535; shot network-saved-menu 0.9
$X move 200 453; shot network-color-menu 0.9
$X key Escape sleep 0.3 key Escape sleep 0.3 button 3 82 535 sleep 0.7 click 137 396; shot network-edit-dialog 0.9
$X key Escape
sh "$here/tools/gui-session.sh" stop "$r"
echo "$r"
