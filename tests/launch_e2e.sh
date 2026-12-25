#!/usr/bin/env bash
# Starting games from the app (#75) against tests/mock_romm.py, as on a PS5:
# which core a game gets, its save brought down before it starts, and the app
# back in front once the game closes.
#   make host && tests/launch_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8891 WEB_PORT=8781
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
get() { curl -sf "$API$1" | python3 -c "import json,sys; d=json.load(sys.stdin); print($2)"; }
count() { get /api/status "d['sync']['sync_count'] if not d['sync']['running'] else -1"; }
wait_sync() { for _ in $(seq 1 60); do [[ "$(count)" -ge "$1" ]] && return 0; sleep 0.5; done; fail "sync #$1 did not finish"; }
ways() { get "/api/roms/$1/on_console" "[w['id'].split(':')[1] for w in d['play']]"; }
played() { python3 -c "import json,sys; d=json.load(open(sys.argv[1])); print(d['core'], d['path'])" "$T/data/played.json" 2>/dev/null || true; }
launched() { for _ in $(seq 1 80); do [[ "$(get /api/launch "d['state']")" == "$1" ]] && return 0; sleep 0.25; done; fail "the launch: $(curl -s "$API/api/launch")"; }

RA="$T/RetroArch"; mkdir -p "$RA/content/nds" "$RA/content/psx/Two Discs" "$RA/content/gb" "$RA/cores" "$RA/saves/DeSmuME" "$RA/saves/melonDS DS" "$T/data" "$T/homebrew"
printf 'savefile_directory = ":/saves"\nsort_savefiles_enable = "true"\n' > "$RA/retroarch.cfg"
touch "$RA/cores/desmume_libretro.so" "$RA/cores/melondsds_libretro.so" "$RA/cores/mednafen_psx_hw_libretro.so" # and no Game Boy core
echo ROM > "$RA/content/nds/Meteos.nds"; echo ROM > "$RA/content/gb/Tetris.gb"
for f in "Two Discs (Disc 1).cue" "Two Discs (Disc 1).bin" "Two Discs (Disc 2).cue" "Two Discs.m3u" readme.txt; do echo x > "$RA/content/psx/Two Discs/$f"; done
cat > "$T/data/config.json" <<EOF
{"web_port": $WEB_PORT, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$RA",
   "rom_dir":"{root}/content/{platform}","save_dir":"{root}/saves","state_dir":"{root}/states",
   "bios_dir":"{root}/system","save_exts":".srm","state_exts":".state*","retroarch_cfg":"{root}/retroarch.cfg",
   "platforms":[
    {"romm":["nds"],"dir":"nds","emulator":"desmume","core_name":"DeSmuME","cores":[{"core_name":"melonDS DS","emulator":"melondsds"}]},
    {"romm":["psx"],"dir":"psx","emulator":"mednafen_psx_hw","core_name":"Beetle PSX HW"},
    {"romm":["gb"],"dir":"gb","emulator":"gambatte","core_name":"Gambatte"}]}]}
EOF
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
admin platform '{"id":71,"slug":"nds","name":"Nintendo DS"}'
admin platform '{"id":72,"slug":"psx","name":"PlayStation"}'
admin platform '{"id":73,"slug":"gb","name":"Game Boy"}'
rom() { admin rom "{\"id\":$1,\"platform_id\":$2,\"platform_slug\":\"$3\",\"platform_fs_slug\":\"$3\",\"name\":\"${4%.*}\",\"fs_name\":\"$4\",\"fs_name_no_ext\":\"${4%.*}\",\"content\":\"ROM\"}"; }
rom 711 71 nds Meteos.nds; rom 721 72 psx "Two Discs"; rom 731 73 gb Tetris.gb
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_APP_INSTALLED=1 ROMM_SYNC_RETRY_SEC=1 "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
for _ in $(seq 1 20); do [[ "$(get /api/status "d['paired']")" == True ]] && break; sleep 0.5; done
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
wait_sync 1

echo "1. what can play each game: the cores that are there"
[[ "$(ways 711)" == "['desmume', 'melondsds']" ]] || fail "Meteos: $(ways 711)"
[[ "$(ways 731)" == "[]" ]] || fail "Tetris has no core here: $(ways 731)"
[[ "$(get '/api/installed?play=1' "sorted(g['id'] for g in d if g.get('play'))")" == "[711, 721]" ]] || fail "the list: $(curl -s "$API/api/installed?play=1")"

echo "2. the core with the newest save goes first"
# Both before one sync: a sync in between copies DeSmuME's save over to melonDS
# DS, and then which of the two equally new files counts was down to readdir.
echo old > "$RA/saves/DeSmuME/Meteos.dsv"; touch -d '2 days ago' "$RA/saves/DeSmuME/Meteos.dsv"
echo mine > "$RA/saves/melonDS DS/Meteos.srm"
n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))
touch "$RA/saves/melonDS DS/Meteos.srm"
[[ "$(ways 711)" == "['melondsds', 'desmume']" ]] || fail "not the one last saved with: $(ways 711)"

echo "3. it starts, with a sync of its own first; a folder of discs by its playlist"
n=$(count); post /api/launch '{"rom_id":711}' >/dev/null; launched started
[[ "$(played)" == "melondsds $RA/content/nds/Meteos.nds" ]] || fail "started: $(played)"
[[ "$(count)" -ge $((n + 1)) ]] || fail "no sync before it"
get /api/status "[h['reason'] for h in d['sync']['history']]" | grep -q "about to start" || fail "the sync before it isn't that one"
rm "$T/data/played.json"; post /api/launch '{"rom_id":721}' >/dev/null; sleep 0.3; launched started
[[ "$(played)" == "mednafen_psx_hw $RA/content/psx/Two Discs/Two Discs.m3u" ]] || fail "the discs: $(played)"

echo "4. a core picked by hand is kept for that game"
post /api/launch '{"rom_id":711,"with":"retroarch:desmume"}' >/dev/null; sleep 0.3; launched started
[[ "$(played)" == desmume* && "$(ways 711)" == "['desmume', 'melondsds']" ]] || fail "the pick: $(played), $(ways 711)"

echo "5. not while another game runs, and what goes wrong is said"
echo PPSA99169 > "$T/data/foreground"
# Until the service has seen it: a flat sleep loses on a busy machine.
for _ in $(seq 1 40); do [[ "$(get /api/status "d.get('foreground') or ''")" == PPSA99169 ]] && break; sleep 0.25; done
code=$(curl -s -o "$T/out" -w '%{http_code}' -X POST "$API/api/launch" -d '{"rom_id":711}')
[[ "$code" == 409 ]] && grep -q "Close it first" "$T/out" || fail "with a game on: $code $(cat "$T/out")"
rm "$T/data/foreground"; sleep 4
curl -s -X POST "$API/api/launch" -d '{"rom_id":731}' | grep -q "no emulator here" || fail "a game with no core"
echo "the console didn't open it" > "$T/data/play_fail"; post /api/launch '{"rom_id":711}' >/dev/null; launched failed
get /api/launch "d['error']" | grep -q "didn't open" || fail "why: $(curl -s "$API/api/launch")"; rm "$T/data/play_fail"

rm -f "$T/data/played.json"; admin slow '{"path":"/api/saves","seconds":2}'
post /api/launch '{"rom_id":711}' >/dev/null; echo PPSA11111 > "$T/data/foreground"; launched failed
get /api/launch "d['error']" | grep -q "something else was opened" && [[ ! -e "$T/data/played.json" ]] || fail "it closed what was opened meanwhile: $(curl -s "$API/api/launch")"
admin slow '{"path":""}'
rm "$T/data/foreground"; sleep 4

echo "6. the app comes back when the game closes, and not when something else opened"
post /api/launch '{"rom_id":711,"back":true}' >/dev/null; sleep 0.3; launched started
echo PPSA99169 > "$T/data/foreground"; sleep 5; [[ ! -e "$T/data/app_shown" ]] || fail "back while the game runs"
rm "$T/data/foreground"; for _ in $(seq 1 30); do [[ -e "$T/data/app_shown" ]] && break; sleep 0.5; done
[[ -e "$T/data/app_shown" ]] || fail "it never came back"
rm "$T/data/app_shown"; sleep 3
post /api/launch '{"rom_id":711,"back":true}' >/dev/null; sleep 0.3; launched started
echo PPSA99169 > "$T/data/foreground"; sleep 4; echo PPSA11111 > "$T/data/foreground"; sleep 5; rm "$T/data/foreground"; sleep 6
[[ ! -e "$T/data/app_shown" ]] || fail "it came back over something else"

echo "7. a game's discs: all of them, or one picked (Gran Turismo 2's two games), and that pick kept"
discs() { get /api/roms/721/on_console "[(x['id'], x['name'], x.get('picked', False)) for x in d['play_discs']]"; }
[[ "$(discs)" == "[('all', 'All discs, swapped in game', False), ('Two Discs (Disc 1).cue', '(Disc 1)', False), ('Two Discs (Disc 2).cue', '(Disc 2)', False)]" ]] || fail "the discs: $(discs)"
[[ "$(get /api/roms/711/on_console "d['play_discs']")" == "[]" ]] || fail "a one-file game has no discs to pick"
rm -f "$T/data/played.json"; post /api/launch '{"rom_id":721,"disc":"Two Discs (Disc 2).cue"}' >/dev/null; sleep 0.3; launched started
[[ "$(played)" == *"/Two Discs/Two Discs (Disc 2).cue" ]] || fail "disc 2: $(played)"
[[ "$(discs)" == *"'(Disc 2)', True"* ]] || fail "the pick isn't kept: $(discs)"
rm -f "$T/data/played.json"; post /api/launch '{"rom_id":721}' >/dev/null; sleep 0.3; launched started
[[ "$(played)" == *"(Disc 2).cue" ]] || fail "no disc asked for: the one picked last time: $(played)"
rm -f "$T/data/played.json"; post /api/launch '{"rom_id":721,"disc":"all"}' >/dev/null; sleep 0.3; launched started
[[ "$(played)" == *"/Two Discs.m3u" ]] || fail "all of them: the playlist: $(played)"
code=$(curl -s -o "$T/out" -w '%{http_code}' -X POST "$API/api/launch" -d '{"rom_id":721,"disc":"../../data/config.json"}')
[[ "$code" == 409 ]] || fail "a path from outside the game: $code $(cat "$T/out")"
echo OK
