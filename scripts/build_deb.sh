#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-build/mo}"
VERSION="${2:-1.0.0}"
STATIC_STDLIB="${3:-0}"
ARCH="${4:-$(dpkg --print-architecture 2>/dev/null || uname -m | sed 's/x86_64/amd64/;s/aarch64/arm64/')}"

if [[ ! -x "$BIN" ]]; then
  echo "Error: executable binary not found: $BIN" >&2
  exit 1
fi

if ! command -v dpkg-deb >/dev/null 2>&1; then
  echo "Error: dpkg-deb is required to build .deb packages." >&2
  exit 1
fi

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
chmod 0755 "$STAGE"

mkdir -p \
  "$STAGE/DEBIAN" \
  "$STAGE/usr/bin" \
  "$STAGE/usr/share/bash-completion/completions" \
  "$STAGE/usr/share/zsh/vendor-completions" \
  "$STAGE/usr/share/man/man1" \
  "$STAGE/usr/share/doc/molt"

install -m 0755 "$BIN" "$STAGE/usr/bin/mo"
ln -sf mo "$STAGE/usr/bin/molt"

"$BIN" completion bash > "$STAGE/usr/share/bash-completion/completions/mo"
chmod 0644 "$STAGE/usr/share/bash-completion/completions/mo"
ln -sf mo "$STAGE/usr/share/bash-completion/completions/molt"

"$BIN" completion zsh > "$STAGE/usr/share/zsh/vendor-completions/_mo"
chmod 0644 "$STAGE/usr/share/zsh/vendor-completions/_mo"

gzip -9 -n -c packaging/man/mo.1 > "$STAGE/usr/share/man/man1/mo.1.gz"
chmod 0644 "$STAGE/usr/share/man/man1/mo.1.gz"
ln -sf mo.1.gz "$STAGE/usr/share/man/man1/molt.1.gz"

cat > "$STAGE/usr/share/doc/molt/copyright" <<'EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: molt

Files: *
Copyright: 2026 Molt Contributors
License: MIT
 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights
 to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:
 .
 The above copyright notice and this permission notice shall be included in all
 copies or substantial portions of the Software.
 .
 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 SOFTWARE.

Comment:
 Inspired by tw93/Mole (Tw93). Molt is an independent, clean-room native Linux
 C++20 implementation with no shared source code or affiliation.
EOF
chmod 0644 "$STAGE/usr/share/doc/molt/copyright"

INSTALLED_SIZE="$(du -sk "$STAGE/usr" | awk '{print $1}')"
if [[ "$STATIC_STDLIB" == "1" ]]; then
  DEPENDS="libc6"
else
  DEPENDS="libc6, libstdc++6"
fi

cat > "$STAGE/DEBIAN/control" <<EOF
Package: molt
Version: ${VERSION}
Section: utils
Priority: optional
Architecture: ${ARCH}
Maintainer: dpdev69 <4314475+dpdev69@users.noreply.github.com>
Installed-Size: ${INSTALLED_SIZE}
Depends: ${DEPENDS}
Description: Fast, safe native C++20 Linux system cleaner, disk analyzer & monitor
 Molt (mo / molt) is a self-contained native Linux C++20 toolkit for safely
 cleaning user/system/AI caches, analyzing disk usage with hardlink
 deduplication, purging stale build artifacts, uninstalling packages with
 leftover cleanup, and monitoring live system health via TUI or offline Web UI.
EOF

mkdir -p build
OUT="build/molt_${VERSION}_${ARCH}.deb"
if dpkg-deb --help 2>&1 | grep -q -- '--root-owner-group'; then
  dpkg-deb --root-owner-group --build "$STAGE" "$OUT" >/dev/null
else
  dpkg-deb --build "$STAGE" "$OUT" >/dev/null
fi

echo "Built $OUT ($(du -h "$OUT" | awk '{print $1}'))"
