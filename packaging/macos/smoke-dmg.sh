#!/usr/bin/env bash
set -euo pipefail

dmg="${1:?Expected a DMG path}"
expected_sha256="${2:?Expected the DMG SHA-256}"
log="${3:?Expected a launch log path}"
if [[ ! "$expected_sha256" =~ ^[0-9a-f]{64}$ ]]; then
  echo 'The candidate DMG SHA-256 is missing or invalid.' >&2
  exit 1
fi
printf '%s  %s\n' "$expected_sha256" "$dmg" | shasum -a 256 --check -

work="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/minebackup-dmg.XXXXXX")"
mount="$work/mount"
profile="$work/profile"
mounted=false
pid=''
cleanup() {
  if [[ -n "$pid" ]]; then
    kill -TERM "$pid" 2>/dev/null || true
    wait "$pid" || true
  fi
  if [[ "$mounted" == true ]]; then
    hdiutil detach "$mount" || hdiutil detach "$mount" -force
  fi
  rm -rf -- "$work"
}
trap cleanup EXIT

mkdir "$mount"
hdiutil attach -readonly -nobrowse -mountpoint "$mount" "$dmg"
mounted=true
app="$mount/MineBackup.app"
codesign --verify --strict --verbose=2 "$app"
test ! -w "$app"

"$app/Contents/MacOS/MineBackup" --data-dir "$profile" >"$log" 2>&1 &
pid=$!
sleep 8
if ! kill -0 "$pid" 2>/dev/null || [[ ! -d "$profile/config" ]]; then
  cat "$log"
  echo 'MineBackup did not start with the isolated profile.' >&2
  exit 1
fi
