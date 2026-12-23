#!/usr/bin/env bash
# Several people on one console (src/users.c), against tests/mock_romm.py with
# two RomM users: each account's saves in the emulators' folders when it's
# theirs, and each one's own on RomM.
#   make host && tests/users_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8893 WEB_PORT=8785
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -50 "$T/daemon.log"; find "$T/data/users" | head -40; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
who() { status "d['users']['account']"; }
romm() { # romm USER: what RomM has for that user, "file=content" a line
  curl -sf "$MOCK/_admin/dump?user=$1" | python3 -c "
import json,sys
for s in sorted(json.load(sys.stdin)['saves'], key=lambda s: s['id']): print(s['file_name'] + '=' + s['content'].strip())"; }
until_ok() { local what="$1"; shift; for _ in $(seq 1 80); do if "$@"; then return 0; fi; sleep 0.25; done; fail "$what"; }
account() { printf '%s\n' "$1" > "$T/data/account.new"; mv "$T/data/account.new" "$T/data/account"; }
is_who() { [[ "$(who)" == "$1" && "$(status "d['users']['waiting']")" == False ]]; }
idle() { [[ "$(status "d['sync']['running']")" == False ]]; }
has() { [[ "$(cat "$1" 2>/dev/null)" == "$2" ]]; }
romm_has() { romm "$1" | grep -qF -- "$2"; }
start() {
  ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
    ROMM_SYNC_CATALOG="$ROOT/platform/ps5/emulators.json" ROMM_SYNC_APP_INSTALLED=1 "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
  DAEMON=$!
  until_ok "the service didn't start" curl -sf "$API/api/status" -o /dev/null
}

RA="$T/RetroArch"; SV="$RA/saves/Snes9x"; ZELDA="$SV/Chrono Trigger (USA).srm"
mkdir -p "$RA/roms/snes" "$SV" "$RA/states/Snes9x" "$RA/saves/PPSSPP/PSP/SAVEDATA/ULUS10336DATA00" "$RA/system" "$T/data" "$T/homebrew"
printf 'savefile_directory = ":/saves"\nsort_savefiles_enable = "true"\nsavestate_directory = ":/states"\nsort_savestates_enable = "true"\n' > "$RA/retroarch.cfg"
cat > "$T/data/config.json" <<JSON
{"web_port": $WEB_PORT, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$RA",
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves","state_dir":"{root}/states",
   "bios_dir":"{root}/system","save_exts":".srm,.bin","state_exts":".state*","retroarch_cfg":"{root}/retroarch.cfg",
   "platforms":[{"romm":["snes"],"dir":"snes","emulator":"snes9x","core_name":"Snes9x"},
                {"romm":["psp"],"dir":"psp","emulator":"ppsspp","core_name":"PPSSPP","save_layout":"psp"}]},
  {"id":"xemu","name":"XPSemu","enabled":true,"root":"$T/xemu","rom_dir":"{root}/games",
   "platforms":[{"romm":["xbox"],"emulator":"xemu","save_layout":"xbox"}]},
  {"id":"prosperoeden","name":"ProsperoEden","enabled":true,"root":"$T/eden","rom_dir":"{root}/roms",
   "platforms":[{"romm":["switch"],"emulator":"prosperoeden","save_layout":"switch","switch_users":"{root}/config/prosperoeden.json",
     "bundle_dirs":"{root}/user/nand/user/save/0000000000000000/{switch_user}"}]},
  {"id":"px360","name":"PX360","enabled":true,"root":"$T/px360","rom_dir":"{root}/games",
   "platforms":[{"romm":["xbox360"],"emulator":"px360","save_layout":"x360","bundle_dirs":"{root}/saves/{xuid}","x360_users":"{root}/saves/local-players.txt"}]}]}
JSON
# An Xbox 360 emulator with one player, Ana's, signed in
XA=E0300000611806B6 XB=E0300000299850A8 XS="$T/px360/saves"
mkdir -p "$XS/$XA/415607E1/00000001" "$XS/$XA/FFFE07D1/00010000/$XA" "$XS/0000000000000000/415607E1" "$T/px360/games"
echo ana-360 > "$XS/$XA/415607E1/00000001/s.bin"; echo update > "$XS/0000000000000000/415607E1/tu"
printf '%s\n0\n0\n0\n' "${XA,,}" > "$XS/local-players.txt"
# A Switch emulator with a user for each account: 1cca6f81 and 1cca6f82 in decimal
ANA=3FB0B04ECECE1774C2652E5F590614C9 BEN=523A6CD39F970CEC2FF527E38E369863 ES="$T/eden/user/nand/user/save/0000000000000000"
picked() { printf '{"profiles":{"current":"%s","first":"%s","users":{"483028865":"%s","483028866":"%s"}}}' "$1" $ANA $ANA $BEN > "$T/eden/config/prosperoeden.json"; }
mkdir -p "$ES/$ANA/0100" "$ES/$BEN/0100" "$T/eden/roms" "$T/eden/config"; picked $ANA
echo ana-switch > "$ES/$ANA/0100/a.bin"; echo ben-switch > "$ES/$BEN/0100/a.bin"
echo "ROM" > "$RA/roms/snes/Chrono Trigger (USA).sfc"
echo "ana-1" > "$ZELDA"
echo "ana-homebrew" > "$SV/Not On RomM.srm"
echo "ana-state" > "$RA/states/Snes9x/Chrono Trigger (USA).state1"
echo "ana-picture" > "$RA/states/Snes9x/Chrono Trigger (USA).state1.png"
echo "ana-psp" > "$RA/saves/PPSSPP/PSP/SAVEDATA/ULUS10336DATA00/DATA.BIN"
echo "BIOS" > "$SV/dc_boot.bin"; echo "ana-vmu" > "$SV/vmu_save_A1.bin"
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
until_ok "no mock" curl -sf "$MOCK/api/heartbeat" -o /dev/null
echo "1cca6f81 Ana" > "$T/data/account"
start

echo "1. not set up yet: an account that comes and goes changes nothing, and who pairs is known from then on"
account "1cca6f82 Ben"; sleep 7
has "$ZELDA" ana-1 || fail "the saves moved with no RomM here"
[[ ! -e "$T/data/users" ]] || fail "a users folder with no RomM here"
account "1cca6f81 Ana"; sleep 4
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
until_ok "Ana didn't pair" eval '[[ "$(status "d[\"paired\"]")" == True ]]'
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
until_ok "Ana's save didn't go up" romm_has 1 "=ana-1"
python3 - "$T/data" <<'PY' || fail "the files of a console with one user"
import json,sys
c,s=(json.load(open(sys.argv[1]+f)) for f in ("/config.json","/state.json"))
sys.exit(not (c["account"]=="1cca6f81" and c["first_account"]=="" and not c["multi_user"] and "users" not in c and "account" not in s and "users" not in s))
PY

echo "2. Ben signs in, a new account, and nobody set anything up: Ana's last save goes up, hers are put away, his start empty"
echo "ana-2" > "$ZELDA"
account "1cca6f82 Ben"
until_ok "Ben's turn didn't come" is_who Ben
romm_has 1 "=ana-2" || fail "Ana's last save didn't go up before her saves went: $(romm 1)"
[[ "$(status "d['paired']")" == False ]] || fail "Ben must not be paired as Ana"
left="$(cd "$RA" && find saves states -type f | sort)"
[[ "$left" == "saves/Snes9x/dc_boot.bin" ]] || fail "what's left in the emulator's folders: $left"
[[ ! -d "$RA/saves/PPSSPP/PSP/SAVEDATA/ULUS10336DATA00" ]] || fail "her PSP save's folder is still there"
has "$RA/roms/snes/Chrono Trigger (USA).sfc" ROM || fail "the game is everyone's"
[[ ! -e "$ES/$ANA" ]] || fail "Ben could play with Ana's Switch saves"
has "$ES/$BEN/0100/a.bin" ben-switch || fail "Ben's Switch saves must be his at his first turn"
[[ ! -e "$XS/$XA" && ! -e "$XS/local-players.txt" ]] || fail "Ben could play as Ana's Xbox 360 player"
has "$XS/0000000000000000/415607E1/tu" update || fail "an Xbox 360 game's update is everyone's"
mkdir -p "$XS/$XB/415607E1/00000001"; echo ben-360 > "$XS/$XB/415607E1/00000001/s.bin"
printf '%s\n0\n0\n0\n' "${XB,,}" > "$XS/local-players.txt"

echo "3. Ben plays unpaired: his saves stay here, and never reach anybody's RomM"
echo "ben-1" > "$ZELDA"
post /api/sync >/dev/null || true
sleep 6
romm 1 | grep -q ben && fail "Ben's save went to Ana's RomM"

echo "3b. a pairing Ben left waiting for approval is never Ana's"
admin next_user '{"user":2,"hold":true}'
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
[[ "$(status "d['pairing']['status']")" == pending ]] || fail "not waiting for approval"
account "1cca6f81 Ana"
until_ok "Ana's turn didn't come" is_who Ana
admin next_user '{"user":2}'
sleep 4
[[ "$(status "d['username']")" == tester && "$(status "d['pairing']['status']")" == idle ]] || fail "Ana got Ben's pairing: $(status "d['username'], d['pairing']")"
account "1cca6f82 Ben"
until_ok "Ben's turn didn't come" is_who Ben
has "$ZELDA" ben-1 || fail "Ben's save: $(cat "$ZELDA")"

echo "3c. Ben approves it signed in to RomM as Ana: refused, and he stays unpaired"
admin next_user '{"user":1}'
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
until_ok "paired as Ana" eval '[[ "$(status "d[\"pairing\"][\"status\"]")" == error ]]'
[[ "$(status "d['pairing']['message']")" == "That's Ana's RomM user"* && "$(status "d['paired']")" == False ]] || fail "$(status "d['pairing']")"

echo "4. Ben pairs as himself: his save goes to his RomM user"
[[ "$(curl -s -X POST "$API/api/pair/start" -d '{"server_url":"http://localhost:'$MOCK_PORT'"}')" == *"use the same server"* ]] || fail "another server while Ana is paired"
admin next_user '{"user":2}'
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
until_ok "Ben didn't pair" eval '[[ "$(status "d[\"username\"]")" == ben ]]'
until_ok "Ben's save didn't go up" romm_has 2 "=ben-1"
romm 1 | grep -q ben && fail "Ben's save went to Ana's RomM"
romm 2 | grep -q ana && fail "Ana's save went to Ben's RomM: $(romm 2)"
grep -q "what this account syncs starts over" "$T/daemon.log" || fail "the games found for Ana were forgotten"

echo "5. Ana is back: everything of hers, and nothing of his"
until_ok "busy" idle
account ""; sleep 4
[[ "$(who)" == Ben ]] || fail "nobody signed in must change nothing"
account "1cca6f81 Ana"
until_ok "Ana's turn didn't come" is_who Ana
has "$ZELDA" ana-2 || fail "Ana's save: $(cat "$ZELDA")"
has "$SV/Not On RomM.srm" ana-homebrew || fail "a save RomM has no game for"
has "$RA/states/Snes9x/Chrono Trigger (USA).state1" ana-state || fail "her state"
has "$RA/states/Snes9x/Chrono Trigger (USA).state1.png" ana-picture || fail "her state's picture"
has "$SV/vmu_save_A1.bin" ana-vmu || fail "her memory card"
has "$RA/saves/PPSSPP/PSP/SAVEDATA/ULUS10336DATA00/DATA.BIN" ana-psp || fail "her PSP save"
until_ok "busy" idle
[[ "$(status "d['username']")" == tester && "$(status "d['sync']['history'][-1].get('conflicts')")" == 0 ]] || fail "Ana's sync: $(status "d['sync']['history'][-1]")"
[[ "$(romm 1 | tail -1)" == *=ana-2 ]] || fail "Ana's RomM: $(romm 1)"

has "$ES/$ANA/0100/a.bin" ana-switch || fail "her Switch saves"
[[ ! -e "$ES/$BEN" ]] || fail "Ana could play with Ben's Switch saves"
has "$XS/$XA/415607E1/00000001/s.bin" ana-360 || fail "her Xbox 360 save"
[[ -d "$XS/$XA/FFFE07D1/00010000/$XA" && "$(head -1 "$XS/local-players.txt")" == "${XA,,}" ]] || fail "her Xbox 360 player isn't signed in"
[[ ! -e "$XS/$XB" ]] || fail "Ana could play as Ben's Xbox 360 player"

echo "5b. Ana picks Ben's user in the emulator (its second app): she's told once, and Ben's own saves are what he gets back"
echo "PPSA99186" > "$T/data/foreground"; picked $BEN; mkdir -p "$ES/$BEN/0100"; echo ana-as-ben > "$ES/$BEN/0100/a.bin"
sleep 15   # not at once: as it opens, the file can still say who played last
until_ok "Ana wasn't told" grep -q "that player belongs to another account" "$T/daemon.log"
sleep 7
[[ "$(grep -c "that player belongs to another account" "$T/daemon.log")" == 1 ]] || fail "told more than once"
rm "$T/data/foreground"; picked $ANA; until_ok "busy" idle
account "1cca6f82 Ben"
until_ok "Ben's turn didn't come" is_who Ben
has "$ES/$BEN/0100/a.bin" ben-switch || fail "Ben's Switch save: $(cat "$ES/$BEN/0100/a.bin")"
has "$XS/$XB/415607E1/00000001/s.bin" ben-360 || fail "Ben's Xbox 360 save"
[[ "$(head -1 "$XS/local-players.txt")" == "${XB,,}" ]] || fail "Ben's Xbox 360 player isn't signed in"
[[ ! -e "$T/data/users/kept" ]] || fail "something was set aside: $(find "$T/data/users/kept" -type f)"
account "1cca6f81 Ana"
until_ok "Ana's turn didn't come" is_who Ana
has "$ES/$BEN/0100/a.bin" ana-as-ben || fail "what Ana saved as Ben's player went"
rm -r "$ES/$BEN"
until_ok "busy" idle

echo "5c. whose saves these are isn't certain: nothing syncs, whatever changed, until it is"
printf 1cca6f82 > "$T/data/users/here"; echo "ana-lost?" > "$ZELDA"
post /api/sync >/dev/null
until_ok "nobody was told" eval '[[ "$(status "d[\"sync\"][\"history\"][-1].get(\"error\",\"\")")" == "Not sure whose saves"* ]]'
romm 1 | grep -q "ana-lost" && fail "synced without knowing whose it was"
account "1cca6f82 Ben"; sleep 25
[[ "$(who)" == Ana ]] || fail "saves changed hands without knowing whose they were"
grep -q "couldn't be put away" "$T/daemon.log" || fail "Ben wasn't told his saves can't come"
account "1cca6f81 Ana"; printf 1cca6f81 > "$T/data/users/here"; echo ana-2 > "$ZELDA"
until_ok "Ana's back" is_who Ana
until_ok "busy" idle
admin identity '{"user_id":7}'; post /api/sync >/dev/null
until_ok "another RomM user's pairing synced" eval '[[ "$(status "d[\"sync\"][\"history\"][-1].get(\"error\",\"\")")" == *"another RomM user"* ]]'
admin identity '{"user_id":1}'
until_ok "busy" idle

echo "6. an emulator open keeps its saves: they change hands once it closes"
echo "PPSA00000" > "$T/data/foreground"
until_ok "the game wasn't seen" eval '[[ "$(status "d[\"foreground\"]")" == PPSA00000 ]]'
account "1cca6f82 Ben"; sleep 7
has "$ZELDA" ana-2 || fail "her saves went while the emulator had them"
[[ "$(status "d['users']['waiting']")" == True ]] || fail "the clients aren't told"
[[ "$(curl -s -o /dev/null -w '%{http_code}' -X POST "$API/api/pair/forget" -d '{}')" == 409 ]] || fail "Ben could unpair Ana"
[[ "$(grep -c "this is Ana's game, don't save in it" "$T/daemon.log")" == 1 ]] || fail "Ben must be told, once"
was="$(grep -c 'sync (game exited)' "$T/daemon.log" || true)" told="$(grep -c "couldn't be put away" "$T/daemon.log" || true)"
rm "$T/data/foreground"
until_ok "Ben's turn didn't come" is_who Ben
[[ "$(grep -c 'sync (game exited)' "$T/daemon.log" || true)" == "$was" ]] || fail "a second sync held up the change"
[[ "$(grep -c "couldn't be put away" "$T/daemon.log" || true)" == "$told" ]] || fail "told of a failure there wasn't"
has "$ZELDA" ben-1 || fail "Ben's save: $(cat "$ZELDA")"

echo "7. RomM gone: the saves change hands all the same, and go up once it's back"
until_ok "busy" idle
echo "ben-2" > "$ZELDA"
admin offline '{"seconds":12}'
account "1cca6f81 Ana"
until_ok "Ana's turn didn't come with RomM gone" is_who Ana
has "$ZELDA" ana-2 || fail "Ana's save: $(cat "$ZELDA")"
sleep 12
account "1cca6f82 Ben"
until_ok "Ben's turn didn't come" is_who Ben
has "$ZELDA" ben-2 || fail "Ben's save: $(cat "$ZELDA")"
until_ok "Ben's save didn't go up: $(romm 2)" romm_has 2 "=ben-2"
romm 1 | grep -q ben && fail "Ben's save went to Ana's RomM"

echo "8. the service killed over and over around a change: whole, one way or the other"
for d in 3.1 3.4 3.8 5.9 6.2; do
  until_ok "busy" idle
  [[ "$(who)" == Ben ]] && next="1cca6f81 Ana" || next="1cca6f82 Ben"
  account "$next"; sleep "$d"
  kill -9 "$DAEMON"; wait "$DAEMON" 2>/dev/null || true
  start
  now="$(who)"
  [[ ! -e "$T/data/users/swap.json" ]] || fail "a change cut short wasn't settled"
  if [[ "$now" == Ana ]]; then has "$ZELDA" ana-2 || fail "Ana with $(cat "$ZELDA")"
  else has "$ZELDA" ben-2 || fail "Ben with $(cat "$ZELDA")"; fi
  until_ok "the change didn't come after the restart" is_who "${next#* }"
done
romm 1 | grep -q ben && fail "Ben's save went to Ana's RomM"
romm 2 | grep -q ana && fail "Ana's save went to Ben's RomM"
[[ ! -e "$T/data/users/kept" ]] || fail "something was set aside: $(find "$T/data/users/kept" -type f)"

echo "8b. the emulator gave Dan a player and Cid comes first: Cid doesn't get it, Dan does"
DAN=71E3D1A2B3C4D5E6F708192A3B4C5D6E
account "1cca6f81 Ana"; until_ok "Ana's turn didn't come" is_who Ana; until_ok "busy" idle
sed -i "s/\"483028866\"/\"483028868\":\"$DAN\",&/" "$T/eden/config/prosperoeden.json"
mkdir -p "$ES/$DAN/0100"; echo dan-switch > "$ES/$DAN/0100/a.bin"
account "1cca6f83 Cid"; until_ok "Cid's turn didn't come" is_who Cid; until_ok "busy" idle
[[ -z "$(ls "$ES")" ]] || fail "Cid could play with $(ls "$ES")"
account "1cca6f84 Dan"; until_ok "Dan's turn didn't come" is_who Dan
[[ "$(ls "$ES")" == "$DAN" ]] && has "$ES/$DAN/0100/a.bin" dan-switch || fail "Dan's player: $(ls "$ES")"
account "1cca6f81 Ana"; until_ok "Ana's turn didn't come" is_who Ana
[[ "$(ls "$ES")" == "$ANA" ]] && has "$ZELDA" ana-2 || fail "Ana after them: $(ls "$ES")"
[[ ! -e "$T/data/users/kept" ]] || fail "something was set aside: $(find "$T/data/users/kept" -type f)"

echo "9. no token of anybody's in what the clients get"
curl -sf "$API/api/config" | grep -q 'rmm_' && fail "a token in /api/config"
echo "PASS"
