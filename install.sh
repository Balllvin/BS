#!/bin/sh
# Install native bscode binary (BS v3.0.0+, zero runtime dependencies).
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
DOCS_DIR="$PREFIX/share/bscode"
DOCS="HARNESSES.md CREDITS.md NOTICE LICENSE README.md COMMANDS.md SECURITY.md CHANGELOG.md"
mkdir -p "$BIN_DIR" "$DOCS_DIR"

say() { printf '%s\n' "$*"; }
die() { say "install.sh: $*" >&2; exit 1; }
sha() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'; else shasum -a 256 "$1" | awk '{print $1}'; fi; }
pick_archive() {
  awk -v p="-$PLATFORM.tar.gz" '{f=$2; sub(/^\*/,"",f); if (length(f)>length(p) && substr(f,length(f)-length(p)+1)==p) {print f; exit}}' "$1"
}
valid_archive_name() {
  case "$1" in
    ""|-*|*/*|*..*|*" "*|*"	"*) return 1;;
    *"-$PLATFORM.tar.gz") return 0;;
    *) return 1;;
  esac
}
dl_url() {
  if [ -n "$TOKEN" ]; then
    esc_tok="$(printf '%s' "$TOKEN" | sed 's/\\/\\\\/g; s/"/\\"/g')"
    printf 'header = "Authorization: Bearer %s"\n' "$esc_tok" | curl -fsSL -K - "$1" -o "$2"
  else
    curl -fsSL "$1" -o "$2"
  fi
}
sign_and_install() {
  src="$1"
  doc_src="$2"
  tmp_bin="$BIN_DIR/.bscode-new-$$"
  cp "$src" "$tmp_bin"
  chmod 755 "$tmp_bin"
  if [ "$PLATFORM" = "darwin-arm64" ] && command -v codesign >/dev/null 2>&1; then
    codesign -s - -f "$tmp_bin" >/dev/null 2>&1 || { rm -f "$tmp_bin"; die "codesign failed for $tmp_bin"; }
  fi
  GOT_V="$(BSCODE_NO_UPDATE_CHECK=1 "$tmp_bin" --version)" || { rm -f "$tmp_bin"; die "smoke test failed"; }
  mv -f "$tmp_bin" "$BIN_DIR/bscode"
  for doc in $DOCS; do
    [ -f "$doc_src/$doc" ] && cp "$doc_src/$doc" "$DOCS_DIR/$doc"
  done
}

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
  sign_and_install "$bin" "$here"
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
  name="$(pick_archive "$ASSETS/SHA256SUMS")"
  valid_archive_name "$name" && [ -f "$ASSETS/$name" ] || die "$ASSETS has no valid release archive for $PLATFORM"
  say "using local release assets in $ASSETS ($name)"
  cp "$ASSETS/SHA256SUMS" "$ASSETS/$name" "$TMP/"
elif command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
  if [ "$VERSION" = latest ]; then TAG="$(gh release view -R "$REPO" --json tagName -q .tagName)"; else TAG="v${VERSION#v}"; fi
  gh release download "$TAG" -R "$REPO" -p "bscode-*-$PLATFORM.tar.gz" -p SHA256SUMS -D "$TMP" --clobber
  name="$(ls "$TMP"/bscode-*-"$PLATFORM".tar.gz | xargs -n1 basename | head -n1)"
  valid_archive_name "$name" || die "downloaded archive name invalid: $name"
else
  if [ "$VERSION" = latest ]; then base="https://github.com/$REPO/releases/latest/download"; else base="https://github.com/$REPO/releases/download/v${VERSION#v}"; fi
  dl_url "$base/SHA256SUMS" "$TMP/SHA256SUMS" || die "could not download from $base"
  name="$(pick_archive "$TMP/SHA256SUMS")"
  valid_archive_name "$name" || die "no valid binary archive for $PLATFORM in $base/SHA256SUMS"
  dl_url "$base/$name" "$TMP/$name"
fi

WANT="$(awk -v n="$name" '{f=$2; sub(/^\*/,"",f); if (f==n) print $1}' "$TMP/SHA256SUMS")"
[ -n "$WANT" ] || die "SHA256SUMS has no entry for $name"
GOT="$(sha "$TMP/$name")"
[ "$WANT" = "$GOT" ] || die "checksum mismatch for $name (expected $WANT, got $GOT)"
say "verified $name sha256 $GOT"

mkdir -p "$TMP/unpack"
tar -xzf "$TMP/$name" -C "$TMP/unpack"
[ -f "$TMP/unpack/bscode" ] && [ ! -L "$TMP/unpack/bscode" ] && [ -x "$TMP/unpack/bscode" ] || die "archive $name has no regular executable bscode binary"

sign_and_install "$TMP/unpack/bscode" "$TMP/unpack"
cleanup_legacy_node
say "installed: $GOT_V ($BIN_DIR/bscode · $(ls -lh "$BIN_DIR/bscode" | awk '{print $5}'))"
