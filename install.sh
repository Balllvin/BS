#!/bin/sh
# Install bscode (BS, a bring-your-own-key terminal coding agent) from a GitHub release.
#   curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
#   sh install.sh           (in a folder with the release assets: installs those, no download)
# POSIX sh (dash, busybox ash, bash and zsh in sh mode all run it); `| sh` and `| bash` behave the same.
# Options (env): BSCODE_VERSION=1.0.0 (default: latest) · BSCODE_PREFIX=~/.local
#                BSCODE_REPO=Balllvin/BS · GITHUB_TOKEN / gh auth (optional)
#                BSCODE_ASSETS=dir (use release assets from this folder)
#                BSCODE_INSTALL_NODE=1 (Node.js older than 22.19: fetch a private Node 22 for bscode)
# What it does: downloads bscode-<v>.tgz, its install manifest and SHA256SUMS, checks both
# sha256s, unpacks the tarball into a staging dir under $BSCODE_PREFIX/lib/node_modules and runs
# `npm ci --omit=dev --ignore-scripts` there (exactly the versions and integrity hashes in the
# shipped npm-shrinkwrap.json; no dependency install scripts run), checks every installed file
# against the manifest (with the checker from the verified tarball) and smoke-tests it. Only then
# does it replace an existing install; on any failure nothing changes. No telemetry, no other
# hosts besides github.com (release assets) and registry.npmjs.org (dependencies).
set -eu
REPO="${BSCODE_REPO:-Balllvin/BS}"
VERSION="${BSCODE_VERSION:-latest}"
PREFIX="${BSCODE_PREFIX:-$HOME/.local}"
say() { printf '%s\n' "$*"; }
die() { say "install.sh: $*" >&2; exit 1; }

sha() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'; else shasum -a 256 "$1" | awk '{print $1}'; fi; }
node_ok() { command -v node >/dev/null 2>&1 && node -e 'const [a,b]=process.versions.node.split(".").map(Number);process.exit(a>22||(a===22&&b>=19)?0:1)' 2>/dev/null; }
TMP="$(mktemp -d)"; STAGE=""; trap 'rm -rf "$TMP" ${STAGE:+"$STAGE"}' EXIT

# Node.js >= 22.19. With BSCODE_INSTALL_NODE=1 a private Node 22 is downloaded from nodejs.org
# (checked against its SHASUMS256.txt) into $PREFIX/lib/bscode-node and used only by bscode.
NODE_WRAPPER=""
PRIVATE_NODE="$PREFIX/lib/bscode-node"
if ! node_ok && [ -x "$PRIVATE_NODE/bin/node" ]; then PATH="$PRIVATE_NODE/bin:$PATH"; export PATH; NODE_WRAPPER="$PRIVATE_NODE/bin/node"; fi
if ! node_ok; then
  found="none"; command -v node >/dev/null 2>&1 && found="$(node --version)"
  if [ "${BSCODE_INSTALL_NODE:-}" = 1 ]; then
    case "$(uname -s)" in Linux) os=linux;; Darwin) os=darwin;; *) die "BSCODE_INSTALL_NODE=1 supports Linux and macOS only";; esac
    case "$(uname -m)" in x86_64|amd64) arch=x64;; aarch64|arm64) arch=arm64;; *) die "no Node.js build for $(uname -m)";; esac
    nbase="https://nodejs.org/dist/latest-v22.x"
    say "Node.js $found is too old; downloading Node 22 ($os-$arch) from $nbase"
    curl -fsSL "$nbase/SHASUMS256.txt" -o "$TMP/SHASUMS256.txt" || die "could not download $nbase/SHASUMS256.txt"
    nfile="$(awk -v s="-$os-$arch.tar.gz" 'index($2, s) && $2 ~ /^node-v22\./ {print $2}' "$TMP/SHASUMS256.txt" | head -n1)"
    [ -n "$nfile" ] || die "no Node 22 build for $os-$arch in $nbase"
    curl -fsSL "$nbase/$nfile" -o "$TMP/$nfile" || die "could not download $nbase/$nfile"
    nwant="$(awk -v n="$nfile" '$2==n {print $1}' "$TMP/SHASUMS256.txt")"
    [ "$nwant" = "$(sha "$TMP/$nfile")" ] || die "checksum mismatch for $nfile"
    say "verified $nfile sha256 $nwant"
    rm -rf "$PRIVATE_NODE"; mkdir -p "$PRIVATE_NODE"
    tar -xzf "$TMP/$nfile" -C "$PRIVATE_NODE" --strip-components=1
    PATH="$PRIVATE_NODE/bin:$PATH"; export PATH; NODE_WRAPPER="$PRIVATE_NODE/bin/node"
    node_ok || die "the downloaded Node.js does not run here"
  else
    {
      say "install.sh: BS needs Node.js >= 22.19 (found $found). Any one of these fixes it:"
      if command -v fnm >/dev/null 2>&1; then say "  fnm install 22 && fnm use 22            (fnm is installed)"; fi
      if [ -n "${NVM_DIR:-}" ] || [ -s "$HOME/.nvm/nvm.sh" ]; then say "  nvm install 22 && nvm use 22            (nvm is installed)"; fi
      if command -v volta >/dev/null 2>&1; then say "  volta install node@22                   (volta is installed)"; fi
      if command -v brew >/dev/null 2>&1; then say "  brew install node@22 && brew link --overwrite node@22"; fi
      say "  curl -fsSL https://fnm.vercel.app/install | bash && fnm install 22   (no version manager yet)"
      say "  or let this script fetch a private Node 22 just for bscode (nodejs.org, sha256-checked):"
      if [ -f "$0" ]; then say "     BSCODE_INSTALL_NODE=1 sh $0"; else say "     curl -fsSL https://github.com/$REPO/releases/latest/download/install.sh | BSCODE_INSTALL_NODE=1 sh"; fi
      say "then run install.sh again."
    } >&2
    exit 1
  fi
fi
command -v npm >/dev/null 2>&1 || die "npm is required (it ships with Node.js)"

TOKEN="${GITHUB_TOKEN:-${GH_TOKEN:-}}"
# Assets next to this script (a downloaded release folder) are used as they are; BSCODE_ASSETS=dir
# points at another folder. Checksums are verified the same way.
ASSETS="${BSCODE_ASSETS:-}"
if [ -z "$ASSETS" ] && [ -f "$0" ]; then
  here="$(cd "$(dirname "$0")" && pwd)"
  if [ -f "$here/SHA256SUMS" ] && ls "$here"/bscode-*.tgz >/dev/null 2>&1; then ASSETS="$here"; fi
fi

# The slim manifest (~100KB vs ~10MB) is preferred; older releases only have the full one.
pick_manifest() { awk '/bscode-.*\.manifest\.slim\.json/{print $2; f=1; exit} END{if(!f) exit 1}' "$1" | tr -d '*' || awk '/bscode-.*\.manifest\.json/{print $2}' "$1" | tr -d '*' | head -n1; }
if [ -n "$ASSETS" ]; then
  [ -f "$ASSETS/SHA256SUMS" ] || die "$ASSETS has no SHA256SUMS"
  name="$(awk '/bscode-.*\.tgz/{print $2}' "$ASSETS/SHA256SUMS" | tr -d '*' | head -n1)"
  [ -f "$ASSETS/$name" ] || die "$ASSETS has no $name"
  if [ "$VERSION" != latest ] && [ "$name" != "bscode-${VERSION#v}.tgz" ]; then die "$ASSETS holds $name, not bscode-${VERSION#v}.tgz"; fi
  say "using local release assets in $ASSETS"
  cp "$ASSETS/SHA256SUMS" "$ASSETS/$name" "$TMP/"
  mname="$(pick_manifest "$ASSETS/SHA256SUMS")"
  if [ -n "$mname" ]; then [ -f "$ASSETS/$mname" ] || die "$ASSETS has no $mname"; cp "$ASSETS/$mname" "$TMP/"; fi
elif command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
  if [ "$VERSION" = latest ]; then TAG="$(gh release view -R "$REPO" --json tagName -q .tagName)"; else TAG="v${VERSION#v}"; fi
  gh release download "$TAG" -R "$REPO" -p 'bscode-*.tgz' -p 'bscode-*.manifest.slim.json' -p SHA256SUMS -D "$TMP" --clobber 2>/dev/null \
    || gh release download "$TAG" -R "$REPO" -p 'bscode-*.tgz' -p 'bscode-*.manifest.json' -p SHA256SUMS -D "$TMP" --clobber
elif [ -n "$TOKEN" ]; then
  api="https://api.github.com/repos/$REPO/releases"
  if [ "$VERSION" = latest ]; then url="$api/latest"; else url="$api/tags/v${VERSION#v}"; fi
  curl -fsSL -H "Authorization: Bearer $TOKEN" "$url" > "$TMP/rel.json"
  TAG="$(node -e 'console.log(JSON.parse(require("fs").readFileSync(process.argv[1])).tag_name)' "$TMP/rel.json")"
  for want in "bscode-${TAG#v}.tgz" "bscode-${TAG#v}.manifest.slim.json" "bscode-${TAG#v}.manifest.json" SHA256SUMS; do
    case "$want" in *.slim.json) [ -f "$TMP/bscode-${TAG#v}.manifest.slim.json" ] && continue ;; *.manifest.json) [ -f "$TMP/bscode-${TAG#v}.manifest.slim.json" ] && continue ;; esac
    id="$(node -e 'const r=JSON.parse(require("fs").readFileSync(process.argv[1]));const a=r.assets.find(a=>a.name===process.argv[2]);if(!a)process.exit(1);console.log(a.id)' "$TMP/rel.json" "$want")" || { [ "${want##*manifest}" != "$want" ] && continue; die "release $TAG has no $want"; }
    curl -fsSL -H "Authorization: Bearer $TOKEN" -H 'Accept: application/octet-stream' "https://api.github.com/repos/$REPO/releases/assets/$id" -o "$TMP/$want"
  done
else
  if [ "$VERSION" = latest ]; then base="https://github.com/$REPO/releases/latest/download"; else base="https://github.com/$REPO/releases/download/v${VERSION#v}"; fi
  curl -fsSL "$base/SHA256SUMS" -o "$TMP/SHA256SUMS" || die "could not download from $base (check network, or run 'gh auth login' / set GITHUB_TOKEN)"
  name="$(awk '/bscode-.*\.tgz/{print $2}' "$TMP/SHA256SUMS" | tr -d '*' | head -n1)"
  curl -fsSL "$base/$name" -o "$TMP/$name"
  mname="$(pick_manifest "$TMP/SHA256SUMS")"
  [ -z "$mname" ] || curl -fsSL "$base/$mname" -o "$TMP/$mname"
fi

check() {
  WANT="$(awk -v n="$(basename "$1")" '{f=$2; sub(/^\*/,"",f); if (f==n) print $1}' "$TMP/SHA256SUMS")"
  [ -n "$WANT" ] || die "SHA256SUMS has no entry for $(basename "$1")"
  GOT="$(sha "$1")"
  [ "$WANT" = "$GOT" ] || die "checksum mismatch for $(basename "$1") (expected $WANT, got $GOT)"
  say "verified $(basename "$1") sha256 $GOT"
}
TGZ="$(ls "$TMP"/bscode-*.tgz | head -n1)"
check "$TGZ"
MANIFEST="$(ls "$TMP"/bscode-*.manifest.slim.json 2>/dev/null | head -n1 || ls "$TMP"/bscode-*.manifest.json 2>/dev/null | head -n1 || true)"
[ -z "$MANIFEST" ] || check "$MANIFEST"

# Reproducible install: unpack the verified tarball into a staging dir and install dependencies.
# Over an existing install the dependency tree is cloned (instant on APFS/CoW filesystems) and
# `npm install` only fetches what the new shrinkwrap changed; on a fresh install `npm ci` builds
# the whole tree from the shipped npm-shrinkwrap.json (exact versions + integrity hashes).
LIB="$PREFIX/lib/node_modules"
mkdir -p "$LIB" "$PREFIX/bin"
STAGE="$(mktemp -d "$LIB/.bscode-stage-XXXXXX")"
tar -xzf "$TGZ" -C "$STAGE" --strip-components=1
[ -f "$STAGE/npm-shrinkwrap.json" ] || die "the package has no npm-shrinkwrap.json"
OLD_SHRINK=""
if [ -d "$LIB/bscode/node_modules" ]; then
  say "reusing installed dependencies"
  cp -c "$LIB/bscode/node_modules" "$STAGE/node_modules" 2>/dev/null \
    || cp --reflink -a "$LIB/bscode/node_modules" "$STAGE/node_modules" 2>/dev/null \
    || cp -al "$LIB/bscode/node_modules" "$STAGE/node_modules" 2>/dev/null \
    || cp -a "$LIB/bscode/node_modules" "$STAGE/node_modules" || die "could not copy node_modules"
  rm -f "$STAGE/node_modules/.package-lock.json" # npm rewrites it; a hardlink would hit the old tree
  [ -f "$LIB/bscode/npm-shrinkwrap.json" ] && OLD_SHRINK="$LIB/bscode/npm-shrinkwrap.json"
  say "updating changed dependencies with npm install (--ignore-scripts)"
  (cd "$STAGE" && npm install --omit=dev --ignore-scripts --no-audit --no-fund --no-update-notifier --loglevel=error) || die "npm install failed; nothing was changed"
else
  say "installing dependencies with npm ci from the shipped npm-shrinkwrap.json (--ignore-scripts)"
  (cd "$STAGE" && npm ci --omit=dev --ignore-scripts --no-audit --no-fund --no-update-notifier --loglevel=error) || die "npm ci failed; nothing was changed"
fi
chmod 755 "$STAGE/dist/cli.js"
if [ -n "$MANIFEST" ]; then
  # Verify with the checker shipped in the verified tarball; --ignore-scripts means the
  # dependency install could not have run code that touches it. Reused installs only hash the
  # app and the packages that changed; a fresh install verifies every file.
  if [ -f "$STAGE/dist/selfcheck.js" ]; then
    if [ -n "$OLD_SHRINK" ]; then
      node "$STAGE/dist/selfcheck.js" "$STAGE" "$MANIFEST" --old-shrinkwrap "$OLD_SHRINK" || die "installed files do not match the release manifest; nothing was changed"
    else
      node "$STAGE/dist/selfcheck.js" "$STAGE" "$MANIFEST" || die "installed files do not match the release manifest; nothing was changed"
    fi
  else
    tar -xzf "$TGZ" -C "$TMP" package/dist/integrity.js
    node --input-type=module -e '
      const [chk, root, mf] = process.argv.slice(1);
      const { verifyTree, summarizeVerify, fixNativeHelpers } = await import(chk);
      const m = JSON.parse((await import("node:fs")).readFileSync(mf, "utf8"));
      fixNativeHelpers(root);
      const r = verifyTree(root, m);
      console.log((r.ok ? "verified install: " : "MISMATCH: ") + summarizeVerify(r) + " · root " + m.root.slice(0, 16) + "…");
      for (const f of [...r.mismatched, ...r.missing, ...r.extra].slice(0, 20)) console.log("  " + f);
      process.exit(r.ok ? 0 : 1);
    ' "$TMP/package/dist/integrity.js" "$STAGE" "$MANIFEST" || die "installed files do not match the release manifest; nothing was changed"
  fi
else
  say "warning: this release has no install manifest; only the tarball checksum was verified"
fi
GOT_V="$(BSCODE_NO_UPDATE_CHECK=1 node "$STAGE/dist/cli.js" --version)" || die "smoke test failed; nothing was changed"
# Activate: swap the staged tree in, then link the command.
if [ -e "$LIB/bscode" ]; then mv "$LIB/bscode" "$LIB/.bscode-old-$$"; fi
mv "$STAGE" "$LIB/bscode"; STAGE=""
rm -rf "$LIB/.bscode-old-$$"
if [ -n "${NODE_WRAPPER:-}" ]; then
  printf '#!/bin/sh\nexec "%s" "%s" "$@"\n' "$NODE_WRAPPER" "$LIB/bscode/dist/cli.js" > "$PREFIX/bin/bscode"
  chmod 755 "$PREFIX/bin/bscode"
else
  rm -f "$PREFIX/bin/bscode"
  ln -s ../lib/node_modules/bscode/dist/cli.js "$PREFIX/bin/bscode"
fi
if [ -n "$MANIFEST" ]; then
  mkdir -p "${BS_HOME:-$HOME/.bs}/cache" && chmod 700 "${BS_HOME:-$HOME/.bs}" 2>/dev/null || true
  cp "$MANIFEST" "${BS_HOME:-$HOME/.bs}/cache/" 2>/dev/null || true
fi
say "installed: $GOT_V"
case ":$PATH:" in *":$PREFIX/bin:"*) ;; *) say "add $PREFIX/bin to your PATH to run bscode";; esac
say "start with: bscode   (you will be asked for an OpenRouter key once)"
