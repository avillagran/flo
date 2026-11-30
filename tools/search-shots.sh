#!/bin/sh
# Screenshots of search and Default applications in one private Xvfb
# session (tools/gui-session.sh): a filter with no matches in the home
# folder, the same glob searched in the subfolders (Enter), and
# Preferences > Default applications with "Use Flo for everything" and
# Omarchy's Super+Shift+F (a fixture bindings.lua in the private home).
# Nothing outside the run directory is touched.
#
#   tools/search-shots.sh [COLORS_TOML] [OUT_DIR]
set -eu
here=$(cd "$(dirname "$0")/.." && pwd -P)
out=${2:-$here/docs/screenshots}
mkdir -p "$out" "$here/build/manual-runs"
X="python3 $here/tools/xdrive.py"
d=76
setup=$(mktemp "$here/build/manual-runs/search-setup-XXXXXX.sh")
cat > "$setup" <<'SETUP'
#!/bin/sh
h=$1/home
mkdir -p "$h/Videos/Lisbon 2026" "$h/Videos/talks" "$h/Downloads" "$h/.config/hypr"
for f in "Videos/Lisbon 2026/tram-28.mp4" "Videos/Lisbon 2026/alfama.MP4" "Videos/talks/flo-demo.mp4" \
         "Videos/talks/notes-mp4.txt" "Downloads/screen-recording.mp4" "Downloads/clip.mp4.part"; do
  head -c 2048 /dev/zero > "$h/$f"
done
printf -- '-- Keep only your personal keybinding overrides here.\n' > "$h/.config/hypr/bindings.lua"
SETUP
chmod +x "$setup"
r=$(FLO_SESSION_THEME=${1:-} FLO_SESSION_SETUP=$setup sh "$here/tools/gui-session.sh" start $d "" 2>/dev/null | tail -1)
export DISPLAY=":$d"
shot() { $X sleep "$2" shot "$r/raw-$1.png"; magick "$r/raw-$1.png" -crop 1100x700+0+20 +repage "$out/$1.png"; }
sleep 3
# The filter finds nothing in the home folder itself and says Enter searches below.
$X key ctrl+2 sleep 0.4 key ctrl+f sleep 0.3 type "*.mp4"; shot filter-no-matches 1
$X key Return; shot search-glob 2.5
$X key Escape sleep 0.5
# Preferences > Default applications.
$X key ctrl+comma sleep 0.5 key End sleep 0.2 key Right; shot preferences-defaults 1
$X key Escape sleep 0.2 key Escape
sh "$here/tools/gui-session.sh" stop "$r"
echo "$r"
