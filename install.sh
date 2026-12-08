#!/bin/sh
# Install the latest Flo release on Linux (~/.local) or macOS (/Applications/Flo.app + ~/.local/bin/flo).
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/avillagran/flo/main/install.sh | sh
#   curl -fsSL https://raw.githubusercontent.com/avillagran/flo/main/install.sh | sh -s -- v0.0.2
set -eu

repo="avillagran/flo"
prefix="${FLO_PREFIX:-$HOME/.local}"
app_dir="${FLO_APP_DIR:-/Applications}"

die() { printf 'flo install: %s\n' "$*" >&2; exit 1; }

for cmd in curl tar; do
  command -v "$cmd" >/dev/null 2>&1 || die "missing required tool: $cmd"
done

verify_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum -c "$1"
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 -c "$1"
  else
    die "missing required checksum tool: sha256sum or shasum"
  fi
}

os_raw=$(uname -s)
arch_raw=$(uname -m)

case "$os_raw" in
  Linux)
    os="linux"
    case "$arch_raw" in
      x86_64|aarch64) arch="$arch_raw" ;;
      arm64) arch="aarch64" ;;
      *) die "unsupported Linux architecture: $arch_raw (prebuilt binaries are x86_64 and aarch64)" ;;
    esac
    ;;
  Darwin)
    os="macos"
    case "$arch_raw" in
      arm64|aarch64) arch="arm64" ;;
      x86_64) arch="x86_64" ;;
      *) die "unsupported macOS architecture: $arch_raw" ;;
    esac
    ;;
  *)
    die "unsupported operating system: $os_raw"
    ;;
esac

tag="${1:-${FLO_VERSION:-}}"
if [ -z "$tag" ]; then
  tag=$(curl -fsSL "https://api.github.com/repos/$repo/releases/latest" \
    | sed -n 's/.*"tag_name": *"\([^"]*\)".*/\1/p')
  [ -n "$tag" ] || die "could not determine latest release tag"
fi
case "$tag" in v*) ;; *) tag="v$tag" ;; esac

ver="${tag#v}"
name="flo-$ver-$os-$arch"
base="https://github.com/$repo/releases/download/$tag"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

printf 'Downloading %s (%s)...\n' "$name" "$tag"
curl -fsSL "$base/$name.tar.gz" -o "$tmp/$name.tar.gz"
curl -fsSL "$base/$name.tar.gz.sha256" -o "$tmp/$name.tar.gz.sha256"

(cd "$tmp" && verify_sha256 "$name.tar.gz.sha256")

if [ "$os" = "linux" ] && command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
  gh attestation verify "$tmp/$name.tar.gz" --repo "$repo"
fi

tar -xzf "$tmp/$name.tar.gz" -C "$tmp"

if [ "$os" = "macos" ]; then
  [ -d "$tmp/Flo.app" ] || die "expected Flo.app inside $name.tar.gz"
  mkdir -p "$app_dir" "$prefix/bin"
  rm -rf "$app_dir/Flo.app"
  ditto "$tmp/Flo.app" "$app_dir/Flo.app"
  ln -sf "$app_dir/Flo.app/Contents/MacOS/flo" "$prefix/bin/flo"
  printf 'Installed %s to %s/Flo.app (CLI symlink: %s/bin/flo)\n' \
    "$("$prefix/bin/flo" --version)" "$app_dir" "$prefix"
else
  mkdir -p "$prefix/bin" "$prefix/share/applications" "$prefix/share/icons/hicolor/scalable/apps"
  install -m 0755 "$tmp/$name/bin/flo" "$prefix/bin/flo.new"
  install -m 0755 "$tmp/$name/bin/flo-thumbnailer" "$prefix/bin/flo-thumbnailer.new"
  mv "$prefix/bin/flo.new" "$prefix/bin/flo"
  mv "$prefix/bin/flo-thumbnailer.new" "$prefix/bin/flo-thumbnailer"
  install -m 0644 "$tmp/$name/share/applications/flo.desktop" "$prefix/share/applications/flo.desktop"
  install -m 0644 "$tmp/$name/share/icons/hicolor/scalable/apps/flo.svg" "$prefix/share/icons/hicolor/scalable/apps/flo.svg"
  printf 'Installed %s to %s\n' "$("$prefix/bin/flo" --version)" "$prefix/bin/flo"
fi

case ":${PATH:-}:" in
  *":$prefix/bin:"*) ;;
  *) printf 'Note: add %s/bin to your PATH to run `flo` from the terminal.\n' "$prefix" ;;
esac
