#!/bin/sh
# Install the latest Flo release into ~/.local (or $FLO_PREFIX).
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/avillagran/flo/main/install.sh | sh
#   curl -fsSL https://raw.githubusercontent.com/avillagran/flo/main/install.sh | sh -s -- v0.0.2
set -eu

repo="avillagran/flo"
prefix="${FLO_PREFIX:-$HOME/.local}"

die() { printf 'flo install: %s\n' "$*" >&2; exit 1; }

for cmd in curl tar sha256sum; do
  command -v "$cmd" >/dev/null 2>&1 || die "missing required tool: $cmd"
done

arch=$(uname -m)
case "$arch" in
  x86_64|aarch64) ;;
  arm64) arch=aarch64 ;;
  *) die "unsupported architecture: $arch (prebuilt binaries are x86_64 and aarch64)" ;;
esac

tag="${1:-${FLO_VERSION:-}}"
if [ -z "$tag" ]; then
  tag=$(curl -fsSL "https://api.github.com/repos/$repo/releases/latest" \
    | sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p')
  [ -n "$tag" ] || die "could not determine latest release tag"
fi
case "$tag" in v*) ;; *) tag="v$tag" ;; esac

ver="${tag#v}"
name="flo-$ver-linux-$arch"
base="https://github.com/$repo/releases/download/$tag"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

printf 'Downloading %s (%s)...\n' "$name" "$tag"
curl -fsSL "$base/$name.tar.gz" -o "$tmp/$name.tar.gz"
curl -fsSL "$base/$name.tar.gz.sha256" -o "$tmp/$name.tar.gz.sha256"

(cd "$tmp" && sha256sum -c "$name.tar.gz.sha256")

if command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
  gh attestation verify "$tmp/$name.tar.gz" --repo "$repo"
fi

tar -xzf "$tmp/$name.tar.gz" -C "$tmp"

mkdir -p "$prefix/bin" "$prefix/share/applications" "$prefix/share/icons/hicolor/scalable/apps"
install -m 0755 "$tmp/$name/bin/flo" "$prefix/bin/flo.new"
install -m 0755 "$tmp/$name/bin/flo-thumbnailer" "$prefix/bin/flo-thumbnailer.new"
mv "$prefix/bin/flo.new" "$prefix/bin/flo"
mv "$prefix/bin/flo-thumbnailer.new" "$prefix/bin/flo-thumbnailer"
install -m 0644 "$tmp/$name/share/applications/flo.desktop" "$prefix/share/applications/flo.desktop"
install -m 0644 "$tmp/$name/share/icons/hicolor/scalable/apps/flo.svg" "$prefix/share/icons/hicolor/scalable/apps/flo.svg"

printf 'Installed %s to %s\n' "$("$prefix/bin/flo" --version)" "$prefix/bin/flo"
case ":${PATH:-}:" in
  *":$prefix/bin:"*) ;;
  *) printf 'Note: add %s/bin to your PATH to run `flo` from the terminal.\n' "$prefix" ;;
esac
