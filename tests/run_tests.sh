#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MO="${1:-${SCRIPT_DIR}/../build/mo}"
TEST_DIR="/tmp/mole-test-$$"
PATH_TMP_DIR="/tmp/test-pathguard-$$"
TEST_TAG="mole-test-$$"
UI_PID=""
PASS_COUNT=0
FAIL_COUNT=0

if [[ ! -x "$MO" ]]; then
  echo "FAIL: binary not found or not executable: $MO" >&2
  exit 1
fi

for dep in jq curl dd ln; do
  if ! command -v "$dep" >/dev/null 2>&1; then
    echo "FAIL: required test dependency missing: $dep" >&2
    exit 1
  fi
done

cleanup_test_trash() {
  local trash_info_dir="$HOME/.local/share/Trash/info"
  local trash_files_dir="$HOME/.local/share/Trash/files"
  [[ -d "$trash_info_dir" ]] || return 0
  shopt -s nullglob
  local info_file base
  for info_file in "$trash_info_dir"/*.trashinfo; do
    if grep -q "$TEST_TAG" "$info_file" 2>/dev/null; then
      base="$(basename "$info_file" .trashinfo)"
      rm -f "$info_file"
      if [[ -n "$base" && "$base" != "." && "$base" != ".." && "$base" != */* ]]; then
        rm -rf "${trash_files_dir:?}/$base"
      fi
    fi
  done
  shopt -u nullglob
}

cleanup() {
  if [[ -n "$UI_PID" ]] && kill -0 "$UI_PID" 2>/dev/null; then
    kill "$UI_PID" 2>/dev/null || true
    wait "$UI_PID" 2>/dev/null || true
  fi
  cleanup_test_trash
  if [[ -n "$TEST_DIR" && "$TEST_DIR" == /tmp/mole-test-* ]]; then
    rm -rf "$TEST_DIR"
  fi
  if [[ -n "$PATH_TMP_DIR" && "$PATH_TMP_DIR" == /tmp/test-pathguard-* ]]; then
    rm -rf "$PATH_TMP_DIR"
  fi
}
trap cleanup EXIT

pass() {
  PASS_COUNT=$((PASS_COUNT + 1))
  echo "[PASS] $1"
}

fail() {
  FAIL_COUNT=$((FAIL_COUNT + 1))
  echo "[FAIL] $1" >&2
  exit 1
}

mkdir -p "$TEST_DIR"
printf 'mole test workspace\n' > "$TEST_DIR/seed.txt"

echo "Running Molt test suite against: $MO"
echo "Test workspace: $TEST_DIR"

# ---------------------------------------------------------------------------
# Test 1: --version and --help exit 0
# ---------------------------------------------------------------------------
"$MO" --version </dev/null >/dev/null || fail "Test 1: --version exited non-zero"
"$MO" --help </dev/null >/dev/null || fail "Test 1: --help exited non-zero"
pass "Test 1: --version and --help exit 0"

# ---------------------------------------------------------------------------
# Test 2: JSON validity across all read-only / dry-run subcommands
# ---------------------------------------------------------------------------
check_json_cmd() {
  local label="$1"
  shift
  local out
  if ! out="$("$MO" "$@" </dev/null)"; then
    fail "Test 2 ($label): command exited non-zero"
  fi
  if ! printf '%s' "$out" | jq empty >/dev/null 2>&1; then
    echo "Invalid JSON from '$label': $out" >&2
    fail "Test 2 ($label): invalid JSON output"
  fi
}

check_json_cmd "clean --dry-run --json" clean --dry-run --json
check_json_cmd "ai --dry-run --json" ai --dry-run --json
check_json_cmd "purge --dry-run --json" purge --dry-run --json
check_json_cmd "installer --dry-run --json" installer --dry-run --json
check_json_cmd "optimize --dry-run --json" optimize --dry-run --json
check_json_cmd "analyze --no-tui --json" analyze "$TEST_DIR" --no-tui --json
check_json_cmd "status --json" status --json
check_json_cmd "doctor --json" doctor --json
check_json_cmd "history --json" history --json
check_json_cmd "schedule status --json" schedule status --json
pass "Test 2: valid JSON from all 10 commands"

# ---------------------------------------------------------------------------
# Test 3: Hardlink deduplication in mo analyze
# ---------------------------------------------------------------------------
mkdir -p "$TEST_DIR/hl"
dd if=/dev/zero of="$TEST_DIR/hl/file1.bin" bs=1048576 count=1 status=none
ln "$TEST_DIR/hl/file1.bin" "$TEST_DIR/hl/file2.bin"

hl_json="$("$MO" analyze "$TEST_DIR/hl" --no-tui --json </dev/null)"
hl_bytes="$(printf '%s' "$hl_json" | jq -r '.total_bytes // empty')"
if [[ -z "$hl_bytes" || ! "$hl_bytes" =~ ^[0-9]+$ ]]; then
  fail "Test 3: missing numeric total_bytes in analyze JSON: $hl_json"
fi
if (( hl_bytes < 1000000 || hl_bytes >= 1500000 )); then
  fail "Test 3: expected deduplicated total_bytes in [1000000, 1500000), got $hl_bytes"
fi
pass "Test 3: hardlink deduplication (total_bytes=$hl_bytes < 1500000)"

# ---------------------------------------------------------------------------
# Test 4: Dry-run & non-TTY safety (no deletion without --yes)
# ---------------------------------------------------------------------------
mkdir -p "$TEST_DIR/proj/node_modules/pkg"
printf 'module payload\n' > "$TEST_DIR/proj/node_modules/pkg/a.bin"
find "$TEST_DIR/proj/node_modules" -depth -exec touch -h -d '30 days ago' {} +

"$MO" purge "$TEST_DIR/proj" --dry-run --json </dev/null | jq empty
[[ -f "$TEST_DIR/proj/node_modules/pkg/a.bin" ]] || fail "Test 4: --dry-run deleted file!"

"$MO" purge "$TEST_DIR/proj" --json </dev/null | jq empty
[[ -f "$TEST_DIR/proj/node_modules/pkg/a.bin" ]] || fail "Test 4: non-TTY without --yes deleted file!"
pass "Test 4: dry-run & non-TTY safety preserved files"

# ---------------------------------------------------------------------------
# Test 5: Symlink escape protection during recursive purge
# ---------------------------------------------------------------------------
mkdir -p "$TEST_DIR/proj2/node_modules"
printf 'VICTIM_INTACT\n' > "$TEST_DIR/victim.txt"
printf 'dummy\n' > "$TEST_DIR/proj2/node_modules/dummy.js"
ln -s "$TEST_DIR/victim.txt" "$TEST_DIR/proj2/node_modules/escape_link"
find "$TEST_DIR/proj2/node_modules" -depth -exec touch -h -d '30 days ago' {} +

"$MO" purge "$TEST_DIR/proj2" --yes --json </dev/null | jq empty
[[ ! -e "$TEST_DIR/proj2/node_modules" ]] || fail "Test 5: proj2/node_modules was not removed"
[[ -f "$TEST_DIR/victim.txt" ]] || fail "Test 5: symlink target victim.txt was deleted!"
[[ "$(cat "$TEST_DIR/victim.txt")" == "VICTIM_INTACT" ]] || fail "Test 5: victim.txt contents modified!"
pass "Test 5: symlink escape protection kept victim.txt intact"

# ---------------------------------------------------------------------------
# Test 6: Freedesktop Trash spec compliance (--trash)
# ---------------------------------------------------------------------------
mkdir -p "$TEST_DIR/proj3/dist"
printf 'build artifact payload\n' > "$TEST_DIR/proj3/dist/out.bin"
find "$TEST_DIR/proj3/dist" -depth -exec touch -h -d '30 days ago' {} +

"$MO" purge "$TEST_DIR/proj3" --trash --yes --json </dev/null | jq empty
[[ ! -e "$TEST_DIR/proj3/dist" ]] || fail "Test 6: proj3/dist was not moved to Trash"

trash_info_match=""
shopt -s nullglob
for info_file in "$HOME/.local/share/Trash/info"/*.trashinfo; do
  if grep -q "$TEST_TAG" "$info_file" 2>/dev/null && grep -q "proj3" "$info_file" 2>/dev/null; then
    trash_info_match="$info_file"
    break
  fi
done
shopt -u nullglob

[[ -n "$trash_info_match" ]] || fail "Test 6: no matching .trashinfo found in ~/.local/share/Trash/info/"
grep -q '^\[Trash Info\]' "$trash_info_match" || fail "Test 6: missing [Trash Info] header in $trash_info_match"
grep -q '^Path=' "$trash_info_match" || fail "Test 6: missing Path= in $trash_info_match"
grep -q '^DeletionDate=' "$trash_info_match" || fail "Test 6: missing DeletionDate= in $trash_info_match"

trash_base="$(basename "$trash_info_match" .trashinfo)"
[[ -e "$HOME/.local/share/Trash/files/$trash_base" ]] || fail "Test 6: trashed payload missing in ~/.local/share/Trash/files/$trash_base"

cleanup_test_trash
pass "Test 6: Freedesktop Trash spec verified & test Trash entry cleaned"

# ---------------------------------------------------------------------------
# Test 7: Protected path refusal (built-in, PATH /tmp guard, custom protected.txt)
# ---------------------------------------------------------------------------
# 7a) Built-in protection refuses /etc (and $HOME/.ssh if present)
etc_out="$("$MO" purge /etc --yes --json </dev/null 2>/dev/null || true)"
[[ -d "/etc" ]] || fail "Test 7a: /etc disappeared!"
if [[ -n "$etc_out" ]] && printf '%s' "$etc_out" | jq empty >/dev/null 2>&1; then
  etc_freed="$(printf '%s' "$etc_out" | jq -r '.freed_bytes // 0')"
  if [[ "$etc_freed" =~ ^[0-9]+$ ]] && (( etc_freed > 0 )); then
    fail "Test 7a: purge reported freed_bytes=$etc_freed under protected /etc"
  fi
fi

if [[ -d "$HOME/.ssh" ]]; then
  ssh_out="$("$MO" purge "$HOME/.ssh" --yes --json </dev/null 2>/dev/null || true)"
  [[ -d "$HOME/.ssh" ]] || fail "Test 7a: $HOME/.ssh disappeared!"
  if [[ -n "$ssh_out" ]] && printf '%s' "$ssh_out" | jq empty >/dev/null 2>&1; then
    ssh_freed="$(printf '%s' "$ssh_out" | jq -r '.freed_bytes // 0')"
    if [[ "$ssh_freed" =~ ^[0-9]+$ ]] && (( ssh_freed > 0 )); then
      fail "Test 7a: purge reported freed_bytes=$ssh_freed under protected $HOME/.ssh"
    fi
  fi
fi

# 7b) Synthetic /tmp directory on PATH (mtime >24h) is excluded from clean
mkdir -p "$PATH_TMP_DIR"
printf '#!/bin/sh\necho ok\n' > "$PATH_TMP_DIR/dummy-tool"
touch -d "2 days ago" "$PATH_TMP_DIR/dummy-tool"
touch -d "2 days ago" "$PATH_TMP_DIR"

clean_path_json="$(PATH="${PATH_TMP_DIR}:${PATH}" "$MO" clean --profile safe --dry-run --json </dev/null)"
path_hits="$(printf '%s' "$clean_path_json" | jq -r --arg p "$PATH_TMP_DIR" '
  [
    (.categories // [])[]
    | (.items // [])[]
    | .path // ""
    | select(. == $p or startswith($p + "/"))
  ] | length
')"
if [[ "$path_hits" != "0" ]]; then
  fail "Test 7b: PATH directory $PATH_TMP_DIR appeared in clean --profile safe --dry-run --json ($path_hits hits)"
fi
rm -rf "$PATH_TMP_DIR"

# 7c) Custom user protection via XDG_CONFIG_HOME molt/protected.txt
mkdir -p "$TEST_DIR/custom_xdg/molt" "$TEST_DIR/user_protected/node_modules/pkg"
printf '%s\n' "$TEST_DIR/user_protected" > "$TEST_DIR/custom_xdg/molt/protected.txt"
printf 'keep me safe\n' > "$TEST_DIR/user_protected/node_modules/pkg/keep.bin"
find "$TEST_DIR/user_protected/node_modules" -depth -exec touch -h -d '30 days ago' {} +

custom_prot_out="$(XDG_CONFIG_HOME="$TEST_DIR/custom_xdg" "$MO" purge "$TEST_DIR/user_protected" --yes --json </dev/null 2>/dev/null || true)"
[[ -f "$TEST_DIR/user_protected/node_modules/pkg/keep.bin" ]] || fail "Test 7c: custom protected directory was deleted!"
if [[ -n "$custom_prot_out" ]] && printf '%s' "$custom_prot_out" | jq empty >/dev/null 2>&1; then
  custom_freed="$(printf '%s' "$custom_prot_out" | jq -r '.freed_bytes // 0')"
  if [[ "$custom_freed" =~ ^[0-9]+$ ]] && (( custom_freed > 0 )); then
    fail "Test 7c: purge reported freed_bytes=$custom_freed under custom protected path"
  fi
fi

pass "Test 7: built-in, PATH /tmp, and custom protected.txt protections verified"

# ---------------------------------------------------------------------------
# Test 8: mo ui HTTP server & CSRF protection smoke test
# ---------------------------------------------------------------------------
UI_PORT=18765
UI_URL="http://127.0.0.1:${UI_PORT}"
"$MO" ui --host 127.0.0.1 --port "$UI_PORT" > "$TEST_DIR/ui.log" 2>&1 &
UI_PID=$!

ready=0
for _ in $(seq 1 30); do
  if curl -sf "${UI_URL}/api/status" >/dev/null 2>&1; then
    ready=1
    break
  fi
  sleep 0.1
done
if (( ready != 1 )); then
  cat "$TEST_DIR/ui.log" >&2 || true
  fail "Test 8: mo ui did not become ready on ${UI_URL} within 3s"
fi

index_code="$(curl -s -o "$TEST_DIR/index.html" -w '%{http_code}' "${UI_URL}/")"
[[ "$index_code" == "200" ]] || fail "Test 8: GET / returned HTTP $index_code (expected 200)"
grep -q 'molt-token' "$TEST_DIR/index.html" || fail "Test 8: GET / body missing molt-token meta tag"

css_code="$(curl --compressed -s -D "$TEST_DIR/css.hdr" -o "$TEST_DIR/styles.css" -w '%{http_code}' "${UI_URL}/styles.css")"
[[ "$css_code" == "200" ]] || fail "Test 8: GET /styles.css returned HTTP $css_code (expected 200)"
grep -qi '^Content-Encoding: gzip' "$TEST_DIR/css.hdr" || fail "Test 8: GET /styles.css missing gzip Content-Encoding header"
[[ -s "$TEST_DIR/styles.css" ]] || fail "Test 8: GET /styles.css returned empty body"

js_code="$(curl --compressed -s -D "$TEST_DIR/js.hdr" -o "$TEST_DIR/app.js" -w '%{http_code}' "${UI_URL}/app.js")"
[[ "$js_code" == "200" ]] || fail "Test 8: GET /app.js returned HTTP $js_code (expected 200)"
grep -qi '^Content-Encoding: gzip' "$TEST_DIR/js.hdr" || fail "Test 8: GET /app.js missing gzip Content-Encoding header"
[[ -s "$TEST_DIR/app.js" ]] || fail "Test 8: GET /app.js returned empty body"

status_code="$(curl -s -o "$TEST_DIR/status.json" -w '%{http_code}' "${UI_URL}/api/status")"
[[ "$status_code" == "200" ]] || fail "Test 8: GET /api/status returned HTTP $status_code (expected 200)"
jq empty "$TEST_DIR/status.json" || fail "Test 8: GET /api/status returned invalid JSON"

csrf_code="$(curl -s -o /dev/null -w '%{http_code}' \
  -X POST \
  -H 'Content-Type: application/json' \
  -d '{"profile":"safe","dry_run":true}' \
  "${UI_URL}/api/clean/run")"
[[ "$csrf_code" == "403" ]] || fail "Test 8: POST /api/clean/run without X-Molt-Token returned HTTP $csrf_code (expected 403)"

kill "$UI_PID" 2>/dev/null || true
wait "$UI_PID" 2>/dev/null || true
UI_PID=""
pass "Test 8: mo ui HTTP smoke test & CSRF 403 check passed"

# ---------------------------------------------------------------------------
# Test 9: Thermal sensor filtering (exclude bogus dell_smm / iwlwifi chips)
# ---------------------------------------------------------------------------
status_temps_json="$("$MO" status --json </dev/null)"
bogus_temp_hits="$(printf '%s' "$status_temps_json" | jq -r '
  [
    (.temps // [])[]
    | .label // ""
    | select(startswith("dell_smm") or startswith("iwlwifi"))
  ] | length
')"
if [[ "$bogus_temp_hits" != "0" ]]; then
  fail "Test 9: bogus dell_smm/iwlwifi sensor appeared in status --json ($bogus_temp_hits hits)"
fi
pass "Test 9: bogus dell_smm/iwlwifi thermal sensors excluded from status --json"

# ---------------------------------------------------------------------------
# Test 10: Installer/packaging script syntax & CLI alias help check
# ---------------------------------------------------------------------------
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
bash -n "$REPO_ROOT/install.sh" || fail "Test 10: bash -n failed on install.sh"
bash -n "$REPO_ROOT/scripts/build_deb.sh" || fail "Test 10: bash -n failed on scripts/build_deb.sh"
bash "$REPO_ROOT/install.sh" --help >/dev/null || fail "Test 10: install.sh --help exited non-zero"
"$MO" --help | grep -q 'molt' || fail "Test 10: mo --help does not mention molt alias"
pass "Test 10: installer/deb script syntax and molt alias verified"

echo ""
echo "All ${PASS_COUNT} tests passed (${FAIL_COUNT} failed)."
