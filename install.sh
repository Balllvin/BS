#!/bin/sh
# Install native bscode binary (BS v2.0.0+, zero runtime dependencies).
#   curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
#   BSCODE_ASSETS=/path/to/assets sh install.sh
#   sh install.sh --local    (from repo checkout after `make`)
set -eu

LOCAL_INSTALL=0
for arg in "$@"; do
  if [ "$arg" = "--local" ]; then LOCAL_INSTALL=1; fi
done

REPO="${BSCODE_REPO:-Balllvin/BS}"
VERSION="${BSCODE_VERSION:-latest}"
PREFIX="${BSCODE_PREFIX:-$HOME/.local}"
BIN_DIR="$PREFIX/bin"
mkdir -p "$BIN_DIR"

say() { printf '%s\n' "$*"; }
die() { say "install.sh: $*" >&2; exit 1; }
sha() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'; else shasum -a 256 "$1" | awk '{print $1}'; fi; }

case "$(uname -s)" in
  Linux) os=linux;;
  Darwin) os=darwin;;
  *) die "unsupported OS: $(uname -s)";;
esac
case "$(uname -m)" in
  x86_64|amd64) arch=x86_64;;
  aarch64|arm64) arch=arm64;;
  *) die "unsupported arch: $(uname -m)";;
esac
PLATFORM="$os-$arch"

cleanup_legacy_node() {
  if [ -d "$PREFIX/lib/node_modules/bscode" ]; then
    say "removing legacy Node.js bscode install ($PREFIX/lib/node_modules/bscode)"
    rm -rf "$PREFIX/lib/node_modules/bscode"
  fi
  if [ -d "$PREFIX/lib/bscode-node" ]; then
    rm -rf "$PREFIX/lib/bscode-node"
  fi
}

if [ "$LOCAL_INSTALL" = 1 ]; then
  here="$(cd "$(dirname "$0")" && pwd)"
  bin="$here/build/bscode"
  [ -x "$bin" ] || die "$bin missing; run make first"
  tmp_bin="$BIN_DIR/.bscode-new-$$"
  cp "$bin" "$tmp_bin"
  chmod 755 "$tmp_bin"
  GOT_V="$(BSCODE_NO_UPDATE_CHECK=1 "$tmp_bin" --version)" || { rm -f "$tmp_bin"; die "smoke test failed"; }
  rm -f "$BIN_DIR/bscode"
  mv -f "$tmp_bin" "$BIN_DIR/bscode"
  mkdir -p "$HOME/.bs/docs"
  for doc in CHANGELOG.md COMMANDS.md README.md SECURITY.md CREDITS.md; do
    [ -f "$here/$doc" ] && cp "$here/$doc" "$HOME/.bs/docs/$doc"
  done
  cleanup_legacy_node
  say "installed local build: $GOT_V ($(ls -lh "$BIN_DIR/bscode" | awk '{print $5}'))"
  exit 0
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
TOKEN="${GITHUB_TOKEN:-${GH_TOKEN:-}}"
ASSETS="${BSCODE_ASSETS:-}"
if [ -z "$ASSETS" ] && [ -f "$0" ]; then
  here="$(cd "$(dirname "$0")" && pwd)"
  if [ -f "$here/SHA256SUMS" ] && ls "$here"/bscode-*-"$PLATFORM".tar.gz >/dev/null 2>&1; then ASSETS="$here"; fi
fi

if [ -n "$ASSETS" ]; then
  [ -f "$ASSETS/SHA256SUMS" ] || die "$ASSETS has no SHA256SUMS"
  name="$(awk -v p="-$PLATFORM.tar.gz" 'index($2, p) {print $2}' "$ASSETS/SHA256SUMS" | tr -d '*' | head -n1)"
  [ -n "$name" ] && [ -f "$ASSETS/$name" ] || die "$ASSETS has no release archive for $PLATFORM"
  say "using local release assets in $ASSETS ($name)"
  cp "$ASSETS/SHA256SUMS" "$ASSETS/$name" "$TMP/"
elif command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
  if [ "$VERSION" = latest ]; then TAG="$(gh release view -R "$REPO" --json tagName -q .tagName)"; else TAG="v${VERSION#v}"; fi
  gh release download "$TAG" -R "$REPO" -p "bscode-*-$PLATFORM.tar.gz" -p SHA256SUMS -D "$TMP" --clobber
  name="$(ls "$TMP"/bscode-*-"$PLATFORM".tar.gz | xargs -n1 basename | head -n1)"
else
  if [ "$VERSION" = latest ]; then base="https://github.com/$REPO/releases/latest/download"; else base="https://github.com/$REPO/releases/download/v${VERSION#v}"; fi
  curl -fsSL "$base/SHA256SUMS" -o "$TMP/SHA256SUMS" || die "could not download from $base"
  name="$(awk -v p="-$PLATFORM.tar.gz" 'index($2, p) {print $2}' "$TMP/SHA256SUMS" | tr -d '*' | head -n1)"
  [ -n "$name" ] || die "no binary archive for $PLATFORM in $base/SHA256SUMS"
  curl -fsSL "$base/$name" -o "$TMP/$name"
fi

WANT="$(awk -v n="$name" '{f=$2; sub(/^\*/,"",f); if (f==n) print $1}' "$TMP/SHA256SUMS")"
[ -n "$WANT" ] || die "SHA256SUMS has no entry for $name"
GOT="$(sha "$TMP/$name")"
[ "$WANT" = "$GOT" ] || die "checksum mismatch for $name (expected $WANT, got $GOT)"
say "verified $name sha256 $GOT"

mkdir -p "$TMP/unpack"
tar -xzf "$TMP/$name" -C "$TMP/unpack"
[ -x "$TMP/unpack/bscode" ] || die "archive $name has no executable bscode binary"

tmp_bin="$BIN_DIR/.bscode-new-$$"
cp "$TMP/unpack/bscode" "$tmp_bin"
chmod 755 "$tmp_bin"
GOT_V="$(BSCODE_NO_UPDATE_CHECK=1 "$tmp_bin" --version)" || { rm -f "$tmp_bin"; die "smoke test failed"; }
rm -f "$BIN_DIR/bscode"
mv -f "$tmp_bin" "$BIN_DIR/bscode"
cleanup_legacy_node
say "installed: $GOT_V ($BIN_DIR/bscode · $(ls -lh "$BIN_DIR/bscode" | awk '{print $5}'))"
