#!/usr/bin/env bash
# Neo Geo apart from the arcade's games (#77), against tests/mock_romm.py: a
# profile saved while they shared an entry is split, the games already in the
# arcade's folder keep syncing from there, and new ones get their own folder.
#   make host && tests/neogeo_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8893 WEB_PORT=8783
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
count() { status "d['sync']['sync_count'] if not d['sync']['running'] else -1"; }
wait_sync() { for _ in $(seq 1 60); do [[ "$(count)" -ge "$1" ]] && return 0; sleep 0.5; done; fail "sync #$1 did not finish"; }
last() { status "d['sync']['history'][-1].get('$1', '')"; }
saved() { curl -sf "$MOCK/_admin/dump" | python3 -c "
import json,sys
print(sum(1 for s in json.load(sys.stdin)['saves'] if s['rom_id'] == int(sys.argv[1])))" "$1"; }

RA="$T/RetroArch"; mkdir -p "$RA/roms/arcade" "$RA/saves" "$T/data" "$T/homebrew"
printf 'savefile_directory = ":/saves"\n' > "$RA/retroarch.cfg"
echo ROM > "$RA/roms/arcade/mslug.zip"; echo mslug-1 > "$RA/saves/mslug.srm"
cat > "$T/data/config.json" <<EOF
{"web_port": $WEB_PORT, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$RA",
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves","state_dir":"{root}/states",
   "bios_dir":"{root}/system","save_exts":".srm","state_exts":".state*","retroarch_cfg":"{root}/retroarch.cfg",
   "platforms":[{"romm":["arcade","fbneo","neogeoaes","neogeomvs"],"dir":"arcade","emulator":"fbneo","core_name":"FinalBurn Neo","sync":"saves"}]}]}
EOF
cp "$T/data/config.json" "$T/old.json"
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
admin platform '{"id":94,"slug":"neogeomvs","name":"Neo Geo MVS"}'
admin rom '{"id":941,"platform_id":94,"platform_slug":"neogeomvs","platform_fs_slug":"neogeomvs","fs_name":"mslug.zip","fs_name_no_ext":"mslug","content":"ROM"}'
admin rom '{"id":942,"platform_id":94,"platform_slug":"neogeomvs","platform_fs_slug":"neogeomvs","fs_name":"kof98.zip","fs_name_no_ext":"kof98","content":"ROM:kof"}'
start() {
  ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
    ROMM_SYNC_APP_INSTALLED=1 ROMM_SYNC_RETRY_SEC=1 "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
  pid=$!
  for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
}
start
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
for _ in $(seq 1 20); do [[ "$(status "d['paired']")" == True ]] && break; sleep 0.5; done
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
wait_sync 1
kill $pid; wait $pid 2>/dev/null || true

echo "1. a profile saved with them together, as an older version left it: split, with its settings"
python3 - "$T" "$RA/roms/arcade/mslug.zip" <<'PY'
import json, sys
t, rom = sys.argv[1:]
c = json.load(open(t + "/data/config.json")); c["profiles"] = json.load(open(t + "/old.json"))["profiles"]
json.dump(c, open(t + "/data/config.json", "w"))
s = json.load(open(t + "/data/state.json"))
s["roms"] = {rom: {"rom_id": 941, "profile": "retroarch", "platform_dir": "arcade", "stems": ["mslug"]}}
json.dump(s, open(t + "/data/state.json", "w"))
PY
start
got=$(python3 -c "
import json,sys
print([(e['romm'], e['dir'], e.get('sync')) for e in json.load(open(sys.argv[1]))['profiles'][0]['platforms']])" "$T/data/config.json")
[[ "$got" == "[(['arcade', 'fbneo'], 'arcade', 'saves'), (['neogeomvs', 'neogeoaes'], 'neogeomvs', 'saves')]" ]] || fail "the split: $got"

echo "2. the game in the arcade's folder stays there and its save still syncs"
sleep 1; echo mslug-2 > "$RA/saves/mslug.srm"; n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))
[[ "$(last failed)" == 0 && "$(saved 941)" -ge 1 && -f "$RA/roms/arcade/mslug.zip" ]] || fail "its save: $(last failed) failed, $(saved 941) on RomM"
curl -sf "$MOCK/_admin/dump" | grep -q "mslug" || fail "not the save on RomM"

echo "3. a new one goes in Neo Geo's folder"
post /api/download '{"rom_id":942,"name":"kof98"}' >/dev/null
for _ in $(seq 1 40); do [[ -f "$RA/roms/neogeomvs/kof98.zip" ]] && break; sleep 0.25; done
[[ -f "$RA/roms/neogeomvs/kof98.zip" && ! -e "$RA/roms/arcade/kof98.zip" ]] || fail "where it went: $(find "$RA/roms")"
echo OK
