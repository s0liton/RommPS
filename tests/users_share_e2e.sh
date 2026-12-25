#!/usr/bin/env bash
# Several people and saves shared between emulators: RetroArch keeping a PS1
# game's save in two cores' folders (Beetle PSX HW and SwanStation), which
# sync shares. On the PS5 Ana's Driver save survived a change of hands in
# Beetle's folder and went to Ben's RomM as his. Each change here checks
# that nothing of the one leaving is left in place, nor reaches the other's RomM.
#   make host && tests/users_share_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8897 WEB_PORT=8788
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -70 "$T/data/romm-sync.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
romm() { curl -sf "$MOCK/_admin/dump?user=$1" | python3 -c "
import json,sys
for s in sorted(json.load(sys.stdin)['saves'], key=lambda s: s['id']): print(s['file_name'] + '=' + s['content'].strip())"; }
until_ok() { local what="$1"; shift; for _ in $(seq 1 80); do if "$@"; then return 0; fi; sleep 0.25; done; fail "$what"; }
account() { printf '%s\n' "$1" > "$T/data/account.new"; mv "$T/data/account.new" "$T/data/account"; }
is_who() { [[ "$(status "d['users']['account']")" == "$1" && "$(status "d['users']['waiting']")" == False ]]; }
idle() { [[ "$(status "d['sync']['running']")" == False ]]; }
synced() { local n; n=$(status "d['sync']['sync_count']"); post /api/sync >/dev/null || true
  until_ok "no sync" eval '[[ "$(status "d[\"sync\"][\"sync_count\"]")" -gt '"$n"' ]] && idle'; }

RA="$T/RetroArch"; BE="$RA/saves/Beetle PSX HW"; SW="$RA/saves/SwanStation"; G="Test Quest (USA)"
mkdir -p "$RA/roms/psx" "$BE" "$SW" "$RA/system" "$T/data" "$T/homebrew"
printf 'savefile_directory = ":/saves"\nsort_savefiles_enable = "true"\n' > "$RA/retroarch.cfg"
cat > "$T/data/config.json" <<JSON
{"web_port": $WEB_PORT, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$RA",
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves","bios_dir":"{root}/system",
   "save_exts":".srm","save_name":"{rom_stem}{ext}","retroarch_cfg":"{root}/retroarch.cfg",
   "platforms":[{"romm":["psx","ps1"],"dir":"psx","emulator":"mednafen_psx_hw","core_name":"Beetle PSX HW",
                 "save_format":"psx-card","cores":[{"core_name":"SwanStation","emulator":"swanstation"}]}]}]}
JSON
echo "ROM" > "$RA/roms/psx/$G.bin"
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
until_ok "no mock" curl -sf "$MOCK/api/heartbeat" -o /dev/null
echo "1cca6f81 Ana" > "$T/data/account"
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_CATALOG="$ROOT/platform/ps5/emulators.json" ROMM_SYNC_APP_INSTALLED=1 "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
until_ok "the service didn't start" curl -sf "$API/api/status" -o /dev/null

echo "1. Ana pairs, her save in both cores' folders"
until_ok "the service didn't see Ana" is_who Ana
printf 'ana-psx' > "$BE/$G.srm"; printf 'ana-psx' > "$SW/$G.srm"
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
until_ok "Ana didn't pair" eval '[[ "$(status "d[\"paired\"]")" == True ]]'
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
until_ok "Ana's save didn't go up" eval 'romm 1 | grep -q "=ana-psx"'

echo "2. Ben signs in and pairs as himself: none of Ana's PS1 saves are left for him"
account "1cca6f82 Ben"
until_ok "Ben's turn didn't come" is_who Ben
admin next_user '{"user":2}'
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
until_ok "Ben didn't pair" eval '[[ "$(status "d[\"username\"]")" == ben ]]'
synced
left="$(cd "$RA/saves" && find . -type f | sort)"
[[ -z "$left" ]] || fail "Ana's saves left in Ben's turn: $left"
romm 2 | grep -q ana && fail "Ana's save reached Ben's RomM: $(romm 2)"

echo "3. Ana again: she saves in one core (the other is older), then Ben: still nothing of hers left"
account "1cca6f81 Ana"
until_ok "Ana's turn didn't come" is_who Ana
[[ "$(cat "$BE/$G.srm")" == ana-psx && "$(cat "$SW/$G.srm")" == ana-psx ]] || fail "Ana's saves didn't come back whole"
sleep 1.1; printf 'ana-psx-2' > "$SW/$G.srm"
synced
for round in 1 2 3; do
  account "1cca6f82 Ben"
  until_ok "Ben's turn didn't come ($round)" is_who Ben
  synced
  left="$(cd "$RA/saves" && find . -type f | sort)"
  [[ -z "$left" ]] || fail "round $round: Ana's saves left in Ben's turn: $left"
  romm 2 | grep -q ana && fail "round $round: Ana's save reached Ben's RomM: $(romm 2)"
  account "1cca6f81 Ana"
  until_ok "Ana's turn didn't come ($round)" is_who Ana
  synced
  [[ "$(cat "$SW/$G.srm")" == ana-psx-2 ]] || fail "round $round: Ana's newest save: $(cat "$SW/$G.srm" 2>&1)"
done

echo "PASS"
