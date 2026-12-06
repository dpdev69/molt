#!/usr/bin/env bash
set -euo pipefail

# Molt (mo / molt) installer for Linux
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/dpdev69/molt/main/install.sh | bash
#   ./install.sh [--prefix DIR] [--system] [--version vX.Y.Z] [--from-source] [--uninstall]

MOLT_REPO="${MOLT_REPO:-dpdev69/molt}"
PREFIX="${PREFIX:-$HOME/.local}"
VERSION="latest"
VERSION_EXPLICIT=0
FROM_SOURCE=0
UNINSTALL=0
SYSTEM_INSTALL=0

usage() {
  cat <<'EOF'
Molt (mo / molt) Linux Installer

Usage:
  install.sh [OPTIONS]

Options:
  --prefix <dir>     Install prefix (default: ~/.local)
  --system           Install system-wide into /usr/local (uses sudo if needed)
  --version <tag>    Install a specific release tag (e.g. v1.0.0; default: latest)
  --from-source      Build locally with g++ & make instead of downloading a release binary
  --uninstall        Remove installed mo/molt binary, completions, and man page
  -h, --help         Show this help message

Environment:
  MOLT_REPO          GitHub repository slug (default: dpdev69/molt)
  PREFIX             Install prefix override (same as --prefix)
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)
      [[ $# -ge 2 ]] || { echo "Error: --prefix requires a directory" >&2; exit 2; }
      PREFIX="$2"
      shift 2
      ;;
    --system)
      PREFIX="/usr/local"
      SYSTEM_INSTALL=1
      shift
      ;;
    --version)
      [[ $# -ge 2 ]] || { echo "Error: --version requires a version tag" >&2; exit 2; }
      VERSION="$2"
      VERSION_EXPLICIT=1
      shift 2
      ;;
    --from-source)
      FROM_SOURCE=1
      shift
      ;;
    --uninstall)
      UNINSTALL=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1 (run with --help for usage)" >&2
      exit 2
      ;;
  esac
done

SUDO=""
if [[ "$SYSTEM_INSTALL" == "1" || ! -w "$(dirname "$PREFIX")" ]] && [[ "$(id -u)" -ne 0 ]]; then
  if [[ "$PREFIX" == "/usr/local" || "$PREFIX" == "/usr" ]]; then
    if command -v sudo >/dev/null 2>&1; then
      SUDO="sudo"
    else
      echo "Error: root privileges or sudo required to write to $PREFIX" >&2
      exit 1
    fi
  fi
fi

if [[ "$UNINSTALL" == "1" ]]; then
  echo "Uninstalling Molt from $PREFIX ..."
  $SUDO rm -f \
    "$PREFIX/bin/mo" \
    "$PREFIX/bin/molt" \
    "$PREFIX/share/man/man1/mo.1" \
    "$PREFIX/share/man/man1/molt.1" \
    "$PREFIX/share/bash-completion/completions/mo" \
    "$PREFIX/share/bash-completion/completions/molt" \
    "$PREFIX/share/zsh/site-functions/_mo"
  echo "Removed Molt binaries and shell assets from $PREFIX."
  echo "User config/history under ~/.config/molt and ~/.local/share/molt were preserved."
  exit 0
fi

OS="$(uname -s)"
if [[ "$OS" != "Linux" ]]; then
  echo "Error: Molt is a native Linux toolkit (detected OS: $OS)." >&2
  exit 1
fi

RAW_ARCH="$(uname -m)"
case "$RAW_ARCH" in
  x86_64|amd64) ARCH="amd64" ;;
  aarch64|arm64) ARCH="arm64" ;;
  *)
    echo "Unsupported architecture '$RAW_ARCH' for prebuilt binaries; switching to source build." >&2
    ARCH="$RAW_ARCH"
    FROM_SOURCE=1
    ;;
esac

install_assets() {
  local bin_src="$1"
  local man_src="${2:-}"

  $SUDO mkdir -p \
    "$PREFIX/bin" \
    "$PREFIX/share/bash-completion/completions" \
    "$PREFIX/share/zsh/site-functions"

  $SUDO install -m 0755 "$bin_src" "$PREFIX/bin/mo"
  $SUDO ln -sf mo "$PREFIX/bin/molt"

  local tmp_comp
  tmp_comp="$(mktemp -d)"
  "$bin_src" completion bash > "$tmp_comp/mo.bash"
  "$bin_src" completion zsh > "$tmp_comp/_mo"
  $SUDO install -m 0644 "$tmp_comp/mo.bash" "$PREFIX/share/bash-completion/completions/mo"
  $SUDO ln -sf mo "$PREFIX/share/bash-completion/completions/molt"
  $SUDO install -m 0644 "$tmp_comp/_mo" "$PREFIX/share/zsh/site-functions/_mo"
  rm -rf "$tmp_comp"

  if [[ -n "$man_src" && -f "$man_src" ]]; then
    $SUDO mkdir -p "$PREFIX/share/man/man1"
    $SUDO install -m 0644 "$man_src" "$PREFIX/share/man/man1/mo.1"
    $SUDO ln -sf mo.1 "$PREFIX/share/man/man1/molt.1"
  fi
}

build_from_source() {
  local src_dir="$1"
  for tool in g++ make; do
    if ! command -v "$tool" >/dev/null 2>&1; then
      echo "Error: '$tool' is required to build Molt from source." >&2
      exit 1
    fi
  done

  local jobs mem_mb extra_flags=()
  jobs="$(nproc 2>/dev/null || echo 2)"
  mem_mb="$(awk '/MemTotal:/ {print int($2/1024)}' /proc/meminfo 2>/dev/null || echo 4096)"
  if (( mem_mb < 2048 )); then
    jobs=2
    extra_flags=(ARCH_FLAGS= LTO_FLAGS=)
    echo "Low-RAM host detected (${mem_mb} MB) — building portable binary with -j2 (no LTO)."
  fi

  echo "Building Molt from source in $src_dir ..."
  make -C "$src_dir" clean >/dev/null
  make -C "$src_dir" -j"$jobs" "${extra_flags[@]}" all
  install_assets "$src_dir/build/mo" "$src_dir/packaging/man/mo.1"
}

SCRIPT_DIR=""
if [[ -n "${BASH_SOURCE[0]:-}" && -f "${BASH_SOURCE[0]}" ]]; then
  SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi

# If invoked directly inside a local Molt source checkout (without explicit --version), build & install locally
if [[ "$FROM_SOURCE" == "1" ]] || { [[ "$VERSION_EXPLICIT" == "0" && -n "$SCRIPT_DIR" && -f "$SCRIPT_DIR/Makefile" && -f "$SCRIPT_DIR/src/main.cpp" ]]; }; then
  if [[ -n "$SCRIPT_DIR" && -f "$SCRIPT_DIR/Makefile" && -f "$SCRIPT_DIR/src/main.cpp" ]]; then
    build_from_source "$SCRIPT_DIR"
  else
    command -v git >/dev/null 2>&1 || { echo "Error: git is required for --from-source outside a local clone." >&2; exit 1; }
    TMP_SRC="$(mktemp -d)"
    trap 'rm -rf "$TMP_SRC"' EXIT
    git clone --depth 1 "https://github.com/${MOLT_REPO}.git" "$TMP_SRC/molt"
    build_from_source "$TMP_SRC/molt"
  fi
else
  command -v curl >/dev/null 2>&1 || { echo "Error: curl is required to download releases." >&2; exit 1; }
  command -v tar >/dev/null 2>&1 || { echo "Error: tar is required to extract releases." >&2; exit 1; }

  TMP_DIR="$(mktemp -d)"
  trap 'rm -rf "$TMP_DIR"' EXIT

  if [[ "$VERSION" == "latest" ]]; then
    LATEST_URL="$(curl -fsSL -o /dev/null -w '%{url_effective}' "https://github.com/${MOLT_REPO}/releases/latest")"
    VERSION="${LATEST_URL##*/}"
    if [[ -z "$VERSION" || "$VERSION" == "releases" || "$VERSION" == "latest" ]]; then
      echo "No published GitHub Release found for ${MOLT_REPO}; falling back to building from source." >&2
      command -v git >/dev/null 2>&1 || { echo "Error: git required for source fallback." >&2; exit 1; }
      git clone --depth 1 "https://github.com/${MOLT_REPO}.git" "$TMP_DIR/molt"
      build_from_source "$TMP_DIR/molt"
      VERSION="source"
    fi
  fi

  if [[ "$VERSION" != "source" ]]; then
    VER_NUM="${VERSION#v}"
    TARBALL="molt-${VER_NUM}-linux-${ARCH}.tar.gz"
    BASE_URL="https://github.com/${MOLT_REPO}/releases/download/${VERSION}"

    echo "Downloading ${TARBALL} (${VERSION})..."
    curl -fsSL "${BASE_URL}/${TARBALL}" -o "$TMP_DIR/${TARBALL}"
    curl -fsSL "${BASE_URL}/SHA256SUMS" -o "$TMP_DIR/SHA256SUMS"

    if command -v sha256sum >/dev/null 2>&1; then
      echo "Verifying SHA256 checksum..."
      (cd "$TMP_DIR" && grep " ${TARBALL}\$" SHA256SUMS | sha256sum -c -)
    fi

    tar -C "$TMP_DIR" -xzf "$TMP_DIR/${TARBALL}"
    EXTRACTED="$TMP_DIR/molt-${VER_NUM}-linux-${ARCH}"
    install_assets "$EXTRACTED/mo" "$EXTRACTED/man/mo.1"
  fi
fi

echo ""
echo "Installed Molt successfully:"
echo "  Binary:  $PREFIX/bin/mo"
echo "  Alias:   $PREFIX/bin/molt"
"$PREFIX/bin/mo" --version

case ":$PATH:" in
  *":$PREFIX/bin:"*) ;;
  *)
    echo ""
    echo "Note: $PREFIX/bin is not currently in your PATH. Add this to ~/.bashrc or ~/.zshrc:"
    echo "  export PATH=\"$PREFIX/bin:\$PATH\""
    ;;
esac
echo ""
echo "Run 'mo' (or 'molt') to launch the interactive menu, or 'mo --help' for CLI commands."
