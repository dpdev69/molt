# Molt (`mo` / `molt`)

**Shed system cruft — fast, safe, zero-dependency native C++20 Linux cleaner, disk analyzer, AI cache auditor, and health monitor.**

Molt compiles into a single self-contained native binary (`mo`, with a `molt` symlink) using only C++20 and standard POSIX/Linux system calls—no Node.js, Python runtime, or third-party shared libraries required. Release binaries statically link `libstdc++` and `libgcc` so everything works out of the box across Linux distributions on both **`x86-64`** and **`aarch64` / Raspberry Pi**.

---

## Quick Install

### Option 1: One-Line Installer (`curl | bash`) — Recommended

Downloads the self-contained prebuilt binary for `amd64` or `arm64`, verifies its `SHA256` checksum, and installs `mo`, `molt`, shell completions, and the man page:

```bash
curl -fsSL https://raw.githubusercontent.com/dpdev69/molt/main/install.sh | bash
```

Install system-wide to `/usr/local/bin` or uninstall cleanly:

```bash
# System-wide install
curl -fsSL https://raw.githubusercontent.com/dpdev69/molt/main/install.sh | bash -s -- --system

# Uninstall (preserves ~/.config/molt and history)
curl -fsSL https://raw.githubusercontent.com/dpdev69/molt/main/install.sh | bash -s -- --uninstall
```

### Option 2: Debian / Ubuntu / Raspberry Pi (`apt` / `.deb`)

**Direct `.deb` install** from GitHub Releases (includes `mo`, `molt`, bash/zsh completions, and `man mo`):

```bash
# Replace amd64 with arm64 on Raspberry Pi / ARM64
curl -fsSLO https://github.com/dpdev69/molt/releases/latest/download/molt_1.0.0_amd64.deb
sudo apt install ./molt_1.0.0_amd64.deb
```

**APT Repository (`sudo apt install molt`)** *(when GitHub Pages APT repo is enabled on the release)*:

```bash
curl -fsSL https://dpdev69.github.io/molt/apt/molt.gpg | sudo gpg --dearmor -o /usr/share/keyrings/molt.gpg
echo "deb [signed-by=/usr/share/keyrings/molt.gpg] https://dpdev69.github.io/molt/apt stable main" | sudo tee /etc/apt/sources.list.d/molt.list
sudo apt update && sudo apt install molt
```

### Option 3: Build from Source

```bash
# Local clone + native optimized install (builds mo, runs all 10 tests, installs ~/.local/bin/{mo,molt})
make -j"$(nproc)" all test install

# Or run the bundled installer locally
./install.sh --from-source

# Low-RAM ARM / Raspberry Pi portable build
make -j2 ARCH_FLAGS= LTO_FLAGS= all test install

# Self-contained release packages (.deb + .tar.gz with static libstdc++/libgcc)
make -j"$(nproc)" ARCH_FLAGS= STATIC_STDLIB=1 all test deb tarball
```

---

## Interactive Terminal UI (`mo` / `molt`)

Just run `mo` (or `molt`) with no arguments in any terminal to launch the flicker-free interactive TUI:

```bash
mo
```

- **Full keyboard navigation**: Move with `↑`/`↓` or `j`/`k`, jump with `1`–`9` or `g`/`G`, open with `Enter`/`→`/`l`, go back with `←`/`Backspace`/`Esc`, quit with `q`.
- **Interactive Clean submenus & category checklist**: Pick `Safe`, `Weekly`, or `Deep` profiles, toggle session Freedesktop Trash mode, select/deselect individual cache categories with `Space` / `a` / `n`, and preview exact byte totals before confirming.
- **Searchable Package Uninstaller (`mo uninstall`)**: Live type-to-filter picker across `apt`, `brew`, `flatpak`, `snap`, and `~/.local/bin` that highlights `[PROTECTED]` essential packages and scans for leftover configs/caches before removal.
- **Interactive Disk Analyzer (`mo analyze`)**: Multi-threaded hardlink-deduped explorer with drill-down, sorting (`s`), snapshot diffing (`w`), and Trash action (`d`).
- **Schedule & Settings submenu**: Install, check, pause, or uninstall the weekly systemd timer, inspect history/whitelist/config, and toggle `trash_by_default` directly from the menu.

---

## Highlights

- **Single self-contained native C++20 binary**: Local native builds weigh **585 KB** (stripped, `-Os -flto -fno-rtti`); portable release builds statically bundle `libstdc++` and `libgcc` (`~413 KB` compressed `.deb` / `~521 KB` `.tar.gz`, `Depends: libc6` only) for zero runtime library friction.
- **Parallel hardlink-deduped disk analyzer**: Multi-threaded directory traversal tracking `(st_dev, st_ino)` pairs so hardlinked files are never double-counted, with interactive TUI drill-down and `--diff` snapshots.
- **Safe system & project cleanup**: Parallelized cache scanning (`safe`, `weekly`, `deep`), project build-artifact purging (`node_modules`, `target`, `venv`, etc.), stale installer cleanup, package removal with leftover scanning, and safe maintenance tasks.
- **AI tool cache auditor**: Inspects and cleans caches from AI coding agents and local model runtimes (Antigravity, Claude Code, Hermes, Ollama, Hugging Face, OpenCode) while preserving credentials, configs, and active session state.
- **Live system health monitor**: Real-time CPU, memory, disk, network, thermal, and top-process telemetry (`mo status --watch`), health scoring, and system diagnostics (`mo doctor`).
- **Embedded offline Web UI**: Local-only (`127.0.0.1:8765`) dashboard bundled directly into the binary with pre-gzipped static assets—zero external CDN requests and per-session CSRF token protection.

---

## Performance & Footprint

Measured on Linux `x86-64` (native build with `-Os -march=native -flto=auto` + stripped binary):

| Metric / Command | Result | Notes |
| :--- | :---: | :--- |
| Native stripped binary (`mo`) | **585 KB** | Includes interactive TUI + embedded offline Web UI (pre-gzipped CSS & JS) |
| `mo purge --dry-run --json` | **~1 ms** | Instant project artifact scan |
| `mo ai --dry-run --json` | **~8 ms** | AI agent & local ML cache audit |
| `mo analyze ~ --no-tui --depth 2 --json` | **~20 ms** | Parallel traversal with hardlink deduplication |
| `mo doctor --json` | **~62 ms** | 8 host & safety diagnostics |
| `mo status --json` | **~197 ms** | Overlaps probes with the 150 ms CPU sample window |
| `mo clean --profile safe --dry-run --json` | **~431 ms** | Parallel category scanning (`--verbose` adds `apt-get -s autoremove`) |

---

## Safety Architecture

Molt is designed around defense-in-depth so both interactive and scheduled cleanups stay predictable:

- **Dry-run preview (`-n, --dry-run`)**: Inspect every candidate path and reclaimed byte estimate before modifying anything on disk.
- **Non-TTY confirmation guard**: Destructive operations running non-interactively (scripts, pipes, timers) require an explicit `-y, --yes` flag.
- **Symlink-escape protection**: Canonicalizes path prefixes, rejects symlink escapes outside intended roots, and refuses to blindly follow symlinks during recursive deletion.
- **Freedesktop Trash support (`--trash`)**: Move deleted items to `~/.local/share/Trash` instead of permanent unlinking (or enable by default via `trash_by_default` in `~/.config/molt/config.json`).
- **Built-in OS & AI-state guardrails**: Hard-protects critical OS roots (`/`, `/etc`, `/srv`, `/var`, etc.), sensitive user directories (`~/.ssh`, `~/.gnupg`, `~/.pki`), active `$PATH` directories inside `/tmp`, lockfiles, and AI tool credentials/state files.
- **User-defined hard protection (`~/.config/molt/protected.txt`)**: Add your own protected subtrees (one path per line; supports `~` expansion and `#` comments). Paths listed here are enforced identically to built-in guardrails and are refused even under `mo purge --yes` or `/tmp` cleanup:
  ```text
  # Never delete anything inside these subtrees
  ~/important-data
  /srv/production
  ```
- **Cleanup whitelist (`~/.config/molt/whitelist.txt`)**: Skip specific paths during scans via `mo whitelist add <path>`, `mo whitelist list`, and `mo whitelist remove <path>`.

---

## Commands

| Command | Description |
| :--- | :--- |
| `mo` / `molt` | Open the interactive TUI main menu (when attached to a TTY) |
| `mo clean` | Scan and clean user/system caches (`--profile safe\|weekly\|deep`, `--category`, `--exclude`, `--verbose`) |
| `mo ai` | Audit and clean AI agent & local ML tool caches (`--include`, `--dry-run`) |
| `mo analyze [path]` | Parallel, hardlink-deduped interactive disk space explorer (`--depth`, `--top`, `--diff`) |
| `mo purge [paths...]` | Find and remove stale project build artifacts (`node_modules`, `target`, `venv`, etc.; `--min-age`, `--paths`) |
| `mo installer` | Find and remove stale installers (`.deb`, `.AppImage`, archives; `--min-age`) |
| `mo uninstall [pkg]` | Searchable interactive package uninstaller & leftover config/cache scanner |
| `mo optimize` | Safe system maintenance (systemd journal vacuum, font/icon/desktop caches; `--safe`) |
| `mo status` | System health score, CPU/RAM/disk/network telemetry, and top processes (`-w, --watch`) |
| `mo history` | Show past cleanup runs and total space reclaimed (`--last N`) |
| `mo doctor` | Run system diagnostics and safety verification checks |
| `mo whitelist [cmd]` | Manage cleanup whitelist paths (`list \| add <path> \| remove <path>`) |
| `mo config` | Display active Molt configuration (`~/.config/molt/config.json`) |
| `mo schedule [cmd]` | Manage the weekly systemd user timer (`status \| install \| uninstall \| enable \| disable`) |
| `mo completion [shell]` | Print shell completion script (`bash \| zsh`) for `mo` and `molt` |
| `mo ui` | Launch the embedded offline local Web UI (`--host`, `--port`, default `127.0.0.1:8765`) |

Common flags supported across commands: `-n, --dry-run`, `-y, --yes`, `--json`, `--trash`, `--no-tui`, `--verbose`, `-v, --version`, `-h, --help`.

---

## JSON Automation & Scheduled Cleanups

Every operational command supports `--json` for clean scripting, monitoring, and CI pipelines:

```bash
# Preview a safe cache cleanup and inspect reclaimable bytes
mo clean --profile safe --dry-run --json | jq '{total_bytes, total_files, categories: (.categories | length)}'

# Check system health score and alerts
mo status --json | jq '{health_score, alerts}'

# Audit AI tool caches without deleting anything
mo ai --dry-run --json | jq '.items[] | {tool, path, bytes, safe_to_clean}'

# Run a non-interactive disk usage summary
mo analyze ~ --depth 2 --top 10 --json | jq '.children[] | {name, bytes, pct}'

# Verify diagnostics and safety posture
mo doctor --json | jq '{overall_status, checks: (.checks | length)}'
```

### Weekly Systemd User Timer

Install and enable an unattended low-priority weekly cleanup (`Sun 04:15` with `Nice=15` and `IOSchedulingClass=idle`, running `clean --profile weekly --yes --json` and `optimize --safe --yes --json`):

```bash
# Preview unit installation without modifying systemd
mo schedule install --dry-run

# Install and enable ~/.config/systemd/user/molt-weekly-cleanup.{service,timer}
mo schedule install

# Inspect schedule state (also supports --json)
mo schedule status

# Temporarily pause or fully remove the timer
mo schedule disable
mo schedule uninstall
```

### Embedded Web UI

```bash
mo ui
# Serving local dashboard on http://127.0.0.1:8765 (CSRF-protected, offline)
```

---

## Configuration Files

Molt respects `$XDG_CONFIG_HOME` (defaulting to `~/.config/molt`):

| File | Purpose |
| :--- | :--- |
| `~/.config/molt/config.json` | Defaults for trash behavior, journal vacuum limits, age thresholds, and weekly categories |
| `~/.config/molt/protected.txt` | User-defined hard-protected subtrees (never deleted, even with `--yes`) |
| `~/.config/molt/whitelist.txt` | Paths excluded from cleanup scans (managed via `mo whitelist`) |

---

## Inspiration & Attribution

Molt was inspired by [**tw93/Mole**](https://github.com/tw93/Mole) by Tw93, which pioneered the original macOS cleaner concept and clean CLI/TUI experience.

This project is an **independent, clean-room native Linux C++20 implementation**. It shares no source code with `tw93/Mole` and has no affiliation with Tw93.

---

## License

Released under the [MIT License](LICENSE).
