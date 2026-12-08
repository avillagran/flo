#!/usr/bin/env bash
set -euo pipefail

# Locally sign (and optionally notarize) a self-contained Flo.app bundle with
# your macOS Keychain "Developer ID Application" certificate and optionally
# upload the signed archive + SHA-256 checksum to GitHub Releases.
#
# Your private key never leaves your Mac's Keychain and no signing secrets are
# ever stored in the repository or GitHub Actions.
#
# Usage:
#   ./scripts/sign-macos-release.sh [options]
#
# Options:
#   --app PATH       Path to Flo.app bundle (default: dist/Flo.app)
#   --out DIR        Output directory for signed .tar.gz and .sha256 (default: dist)
#   --tag TAG        GitHub Release tag to upload to (default: v<PROJECT_VERSION>)
#   --repo OWNER/R   GitHub repository (default: avillagran/flo)
#   --install        Copy the signed Flo.app into /Applications/Flo.app
#   --no-upload      Skip uploading to GitHub Releases
#
# Optional environment variables:
#   DEVELOPER_ID     Codesign identity hash or name (auto-detected if omitted)
#   NOTARY_PROFILE   xcrun notarytool keychain profile name (skips notarization if unset)

fail() { printf 'sign-macos-release: %s\n' "$*" >&2; exit 1; }

[[ $(uname -s) == Darwin ]] || fail 'run this script on macOS'

script_dir=$(cd "$(dirname "$0")" && pwd)
repo_root=$(cd "$script_dir/.." && pwd)
default_ver=$(sed -n 's/^project(flo VERSION \([0-9.]*\).*/\1/p' "$repo_root/CMakeLists.txt")

app_src="$repo_root/dist/Flo.app"
out_dir="$repo_root/dist"
tag="v${default_ver}"
repo="avillagran/flo"
install_local=false
upload=true

while (($# > 0)); do
    case "$1" in
        --app) app_src="${2:?missing --app value}"; shift 2 ;;
        --out) out_dir="${2:?missing --out value}"; shift 2 ;;
        --tag) tag="${2:?missing --tag value}"; shift 2 ;;
        --repo) repo="${2:?missing --repo value}"; shift 2 ;;
        --install) install_local=true; shift ;;
        --no-upload) upload=false; shift ;;
        *) fail "unknown argument: $1" ;;
    esac
done

[[ -d "$app_src" ]] || fail "app bundle not found: $app_src (run scripts/package-macos.sh first)"

identity="${DEVELOPER_ID:-}"
if [[ -z "$identity" ]]; then
    identity=$(security find-identity -v -p codesigning | awk -F'"' '/Developer ID Application:/ { print $2; exit }')
fi
[[ -n "$identity" ]] || fail 'no "Developer ID Application" signing identity found in Keychain (set DEVELOPER_ID)'

printf 'Using signing identity: %s\n' "$identity"

stage=$(mktemp -d "${TMPDIR:-/tmp}/flo-sign.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT

app="$stage/Flo.app"
ditto "$app_src" "$app"
xattr -cr "$app" 2>/dev/null || true

# Verify bundle is self-contained before signing.
leaks=0
while IFS= read -r -d '' bin; do
    bad=$(otool -L "$bin" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local)/' || true)
    if [[ -n "$bad" ]]; then
        printf 'Unbundled dylib reference in %s:\n%s\n' "$bin" "$bad" >&2
        leaks=1
    fi
done < <(find "$app/Contents/MacOS" "$app/Contents/Frameworks" -type f -print0 2>/dev/null || true)
((leaks == 0)) || fail 'bundle has unbundled Homebrew/local dylib references'

sign_one() {
    codesign --force --options runtime --timestamp --sign "$identity" "$1"
}

printf 'Signing bundled Frameworks dylibs...\n'
while IFS= read -r -d '' dylib; do
    sign_one "$dylib"
done < <(find "$app/Contents/Frameworks" -type f \( -name '*.dylib' -o -name '*.so' \) -print0 2>/dev/null || true)

if [[ -f "$app/Contents/MacOS/flo-thumbnailer" ]]; then
    printf 'Signing flo-thumbnailer...\n'
    sign_one "$app/Contents/MacOS/flo-thumbnailer"
fi

if [[ -f "$app/Contents/MacOS/flo" ]]; then
    printf 'Signing flo...\n'
    sign_one "$app/Contents/MacOS/flo"
fi

printf 'Signing Flo.app bundle...\n'
sign_one "$app"

printf 'Verifying signature...\n'
codesign --verify --deep --strict --verbose=2 "$app"
codesign -dvv --requirements - "$app" 2>&1 | grep -E '^(Identifier|Authority|TeamIdentifier|Signature|designated|# designated)' || true

if [[ -n "${NOTARY_PROFILE:-}" ]]; then
    printf 'Submitting to Apple notarization (profile: %s)...\n' "$NOTARY_PROFILE"
    notary_zip="$stage/Flo-notary.zip"
    ditto -c -k --keepParent "$app" "$notary_zip"
    xcrun notarytool submit "$notary_zip" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$app"
    xcrun stapler validate "$app"
else
    printf 'Skipping Apple notarization (set NOTARY_PROFILE to enable).\n'
fi

mkdir -p "$out_dir"
ver="${tag#v}"
arch=$(uname -m)
name="flo-${ver}-macos-${arch}"
archive="$out_dir/${name}.tar.gz"
sha_file="${archive}.sha256"

# Copy signed bundle back to out_dir/Flo.app as well.
rm -rf "$out_dir/Flo.app"
ditto "$app" "$out_dir/Flo.app"

tar -czf "$archive" -C "$stage" Flo.app
(cd "$out_dir" && shasum -a 256 "$(basename "$archive")" > "$(basename "$sha_file")")
printf 'Created signed archive: %s (%s)\n' "$archive" "$(du -h "$archive" | awk '{print $1}')"
printf 'SHA-256: %s\n' "$(cat "$sha_file")"

if [[ "$install_local" == true ]]; then
    printf 'Installing signed bundle to /Applications/Flo.app...\n'
    pkill -x flo 2>/dev/null || true
    sleep 0.3
    rm -rf /Applications/Flo.app
    ditto "$app" /Applications/Flo.app
fi

if [[ "$upload" == true ]]; then
    command -v gh >/dev/null 2>&1 || fail 'gh CLI is required for upload (or pass --no-upload)'
    printf 'Uploading %s and %s to %s release %s...\n' \
        "$(basename "$archive")" "$(basename "$sha_file")" "$repo" "$tag"
    gh release upload "$tag" "$archive" "$sha_file" --clobber -R "$repo"
    printf 'Uploaded successfully.\n'
fi
