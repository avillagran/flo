#!/usr/bin/env bash
set -euo pipefail

# Assemble a self-contained Flo.app bundle for macOS with all non-system
# Homebrew dynamic libraries bundled under Contents/Frameworks/ and rewritten
# to @executable_path/../Frameworks/ so Flo.app runs on other Macs without
# Homebrew installed.
#
# Usage:
#   ./scripts/package-macos.sh [BUILD_DIR] [OUT_DIR]

fail() { printf 'package-macos: %s\n' "$*" >&2; exit 1; }

[[ $(uname -s) == Darwin ]] || fail 'run this script on macOS'

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)
build_dir="${1:-$repo_root/build}"
out_dir="${2:-$repo_root/dist}"

for cmd in dylibbundler otool install_name_tool; do
    command -v "$cmd" >/dev/null 2>&1 || fail "missing required tool: $cmd"
done

[[ -x "$build_dir/flo" ]] || fail "missing binary: $build_dir/flo"
[[ -x "$build_dir/flo-thumbnailer" ]] || fail "missing binary: $build_dir/flo-thumbnailer"
[[ -f "$build_dir/macos/Info.plist" ]] || fail "missing generated Info.plist: $build_dir/macos/Info.plist"

mkdir -p "$out_dir"
app="$out_dir/Flo.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" "$app/Contents/Frameworks"

cp "$build_dir/macos/Info.plist" "$app/Contents/Info.plist"
cp "$build_dir/flo" "$app/Contents/MacOS/flo"
cp "$build_dir/flo-thumbnailer" "$app/Contents/MacOS/flo-thumbnailer"
chmod 0755 "$app/Contents/MacOS/flo" "$app/Contents/MacOS/flo-thumbnailer"

# Generate Flo.icns from packaging/flo.svg when rsvg-convert and iconutil exist.
svg="$repo_root/packaging/flo.svg"
if [[ -f "$svg" ]] && command -v rsvg-convert >/dev/null 2>&1 && command -v iconutil >/dev/null 2>&1; then
    icon_stage=$(mktemp -d "${TMPDIR:-/tmp}/flo-icon.XXXXXXXX")
    trap 'rm -rf -- "$icon_stage"' EXIT
    iconset="$icon_stage/Flo.iconset"
    mkdir -p "$iconset"
    for sz in 16 32 128 256 512; do
        rsvg-convert -w "$sz" -h "$sz" "$svg" -o "$iconset/icon_${sz}x${sz}.png"
        sz2=$((sz * 2))
        rsvg-convert -w "$sz2" -h "$sz2" "$svg" -o "$iconset/icon_${sz}x${sz}@2x.png"
    done
    iconutil -c icns "$iconset" -o "$app/Contents/Resources/Flo.icns"
    printf 'Generated %s\n' "$app/Contents/Resources/Flo.icns"
else
    printf 'Warning: rsvg-convert or iconutil missing; skipping Flo.icns generation.\n' >&2
fi

# Bundle every non-system dylib referenced by flo and flo-thumbnailer.
dylibbundler -od -b \
    -x "$app/Contents/MacOS/flo" \
    -x "$app/Contents/MacOS/flo-thumbnailer" \
    -d "$app/Contents/Frameworks" \
    -p '@executable_path/../Frameworks/'

# Verify that zero /opt/homebrew or /usr/local references remain anywhere.
leaks=0
while IFS= read -r -d '' bin; do
    bad=$(otool -L "$bin" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local)/' || true)
    if [[ -n "$bad" ]]; then
        printf 'Unbundled dylib reference in %s:\n%s\n' "$bin" "$bad" >&2
        leaks=1
    fi
done < <(find "$app/Contents/MacOS" "$app/Contents/Frameworks" -type f -print0)

((leaks == 0)) || fail 'found external Homebrew/local dylib references after bundling'

# Sanity-check Info.plist and execution from the self-contained bundle.
plutil -lint "$app/Contents/Info.plist" >/dev/null
ver=$("$app/Contents/MacOS/flo" --version)
printf 'Packaged %s at %s (%s, %d bundled dylibs)\n' \
    "$ver" "$app" "$(du -sh "$app" | awk '{print $1}')" \
    "$(find "$app/Contents/Frameworks" -type f -name '*.dylib' | wc -l | tr -d ' ')"
