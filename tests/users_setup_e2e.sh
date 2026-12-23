#!/usr/bin/env bash
# The Users page (src/users.c): everyone's RomM user, which of an emulator's
# players is whose, and taking somebody off the console again.
#   make host && tests/users_setup_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8896 WEB_PORT=8785
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -50 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
code() { curl -s -o /dev/null -w '%{http_code}' -X POST "$API$1" -d "$2"; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
until_ok() { local what="$1"; shift; for _ in $(seq 1 80); do if "$@"; then return 0; fi; sleep 0.25; done; fail "$what"; }
account() { printf '%s\n' "$1" > "$T/data/account.new"; mv "$T/data/account.new" "$T/data/account"; }
is() { [[ "$(status "d['users']$1")" == "$2" ]]; }
seen() { until_ok "$1 wasn't seen" is "['id']" "$1"; }
SAVE="$T/RetroArch/saves/Snes9x/Chrono Trigger (USA).srm"
has() { [[ "$(cat "$SAVE" 2>/dev/null)" == "$1" ]]; }
start() {
  ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
    ROMM_SYNC_CATALOG="$ROOT/platform/ps5/emulators.json" ROMM_SYNC_APP_INSTALLED=1 "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
  DAEMON=$!
  until_ok "the service didn't start" curl -sf "$API/api/status" -o /dev/null
}
stop() { kill "$DAEMON"; wait "$DAEMON" 2>/dev/null || true; }
pair() {
  post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
  until_ok "didn't pair" eval '[[ "$(status "d[\"paired\"]")" == True ]]'
  post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
}
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
said() { curl -s -X POST "$API$1" -d "$2"; }
people() { curl -sf "$API/api/users/people" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
has_file() { [[ "$(cat "$1" 2>/dev/null)" == "$2" ]]; }

ANA=3FB0B04ECECE1774C2652E5F590614C9 BEN=523A6CD39F970CEC2FF527E38E369863
XA=E0300000611806B6 XB=E0300000299850A8
NAND="$T/eden/user/nand" CFG="$T/eden/config/prosperoeden.json" XS="$T/px360/saves"
ES="$NAND/user/save/0000000000000000"
mkdir -p "$T/data" "$T/homebrew" "$T/RetroArch/roms/snes" "$(dirname "$SAVE")" "$ES/$ANA/0100" "$ES/$BEN/0100" "$T/eden/roms" "$T/eden/config" \
  "$NAND/system/save/8000000000000010/su/avators" "$XS/$XA/415607E1" "$XS/$XB/415607E1" "$T/px360/games"
echo ROM > "$T/RetroArch/roms/snes/Chrono Trigger (USA).sfc"; echo ana > "$SAVE"
echo ana > "$ES/$ANA/0100/a.bin"; echo ben > "$ES/$BEN/0100/a.bin"; echo ana > "$XS/$XA/415607E1/s"; echo ben > "$XS/$XB/415607E1/s"
printf '%s\n%s\n0\n0\n' "${XA,,}" "${XB,,}" > "$XS/local-players.txt"
# Both play in it, and it doesn't say whose either is. A number JSON can't hold exactly, too.
printf '{\n  "library": {"seed": 18446744073709551615},\n  "profiles": {\n    "current": "%s",\n    "first": "%s"\n  }\n}\n' $ANA $ANA > "$CFG"
python3 - "$NAND/system/save/8000000000000010/su/avators/profiles.dat" $ANA $BEN <<'PY'
import sys
out=bytes(16)
for uid,name in zip(sys.argv[2:],(b"Ana P",b"Benny")):
    u=bytes.fromhex(uid)[::-1]; out+=(u+u+bytes(8)+name.ljust(32,b"\0")).ljust(0xC8,b"\0")
open(sys.argv[1],"wb").write(out.ljust(1616,b"\0"))
PY
# Mariachii: players by number, 0 in its own folder. Here Ana is 0, Ben 1.
M="$T/mariachii" NX=0400486024DEC000
mplayer() { # mplayer DIR NAME SAVE
  mkdir -p "$1/save/$NX"; printf '# Mariachii\nplayer=%s\ndark=1\n' "$2" > "$1/config.ini"; echo "$3" > "$1/save/$NX/a.bin"; }
mplayer "$M" "Ana M" ana; mplayer "$M/profiles/1" "Ben M" ben; mkdir -p "$M/roms" "$M/covers"; echo art > "$M/covers/a"; echo NUP > "$M/roms/Zelda [$NX].nup"
cat > "$T/data/config.json" <<JSON
{"web_port": $WEB_PORT, "exit_delay_sec": 1, "sync_interval_min": 0, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$T/RetroArch",
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves/Snes9x","save_exts":".srm","platforms":[{"romm":["snes"],"dir":"snes","emulator":"snes9x"}]},
  {"id":"prosperoeden","name":"ProsperoEden","enabled":true,"root":"$T/eden","rom_dir":"{root}/roms",
   "platforms":[{"romm":["switch"],"emulator":"prosperoeden","save_layout":"switch","switch_users":"{root}/config/prosperoeden.json",
     "bundle_dirs":"{root}/user/nand/user/save/0000000000000000/{switch_user}"}]},
  {"id":"px360","name":"PX360","enabled":true,"root":"$T/px360","rom_dir":"{root}/games",
   "platforms":[{"romm":["xbox360"],"emulator":"px360","save_layout":"x360","bundle_dirs":"{root}/saves/{xuid}","x360_users":"{root}/saves/local-players.txt"}]},
  {"id":"mariachii","name":"Mariachii","enabled":true,"root":"$M","rom_dir":"{root}/roms",
   "platforms":[{"romm":["switch-2"],"dir":"switch2","emulator":"mariachii","save_layout":"nxslot","apart":true,"flat_games":true,"bundle_dirs":"{player_dir}/save"}]}]}
JSON
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
until_ok "no mock" curl -sf "$MOCK/api/heartbeat" -o /dev/null

romm() { # romm USER: Mariachii's saves on RomM for that user, "slot=content" a line
  curl -sf "$MOCK/_admin/dump?user=$1" | python3 -c "
import base64,io,json,sys,zipfile
for s in sorted(json.load(sys.stdin)['saves'], key=lambda s: s['id']):
    if s.get('emulator') == 'mariachii': print(s.get('slot'), s['file_name'].split(' [')[0])"; }
players() { people "[(p['id'],p['name'],p['account']) for e in d['emulators'] if e['id']=='$1' for p in e['players']]"; }
idle() { until_ok "busy" eval '[[ "$(status "d[\"sync\"][\"running\"]")" == False ]]'; }
turn() { account "$1"; until_ok "${1#* }'s turn didn't come" is "['account']" "${1#* }"; idle; }
admin platform '{"id":48,"slug":"switch-2","name":"Nintendo Switch 2"}'
admin rom '{"id":948,"platform_id":48,"name":"Zelda","fs_name":"Zelda ['$NX'].nup","files":[{"id":9481,"file_name":"Zelda ['$NX'].nup","content":"NUP"}]}'

echo "1. what's here: the accounts, and the players of each emulator by name"
echo "1cca6f81 Ana" > "$T/data/accounts"; echo "1cca6f81 Ana" > "$T/data/account"
start; seen 1cca6f81; pair
is "['people']" 1 || fail "one account: $(status "d['users']")"
printf '1cca6f81 Ana\n1cca6f82 Ben\n1cca6f83 \n' > "$T/data/accounts"
is "['people']" 3 || fail "three accounts: $(status "d['users']")"
[[ "$(people "[(a['name'],a['romm'],a['playing']) for a in d['accounts']]")" == "[('Ana', 'tester', True), ('Ben', '', False), ('', '', False)]" ]] || fail "$(people "d['accounts']")"
[[ "$(people "sorted((e['name'],sorted((p['id'],p['name'],p['account']) for p in e['players'])) for e in d['emulators'])")" == \
  "[('Mariachii', [('0', 'Ana M', ''), ('1', 'Ben M', '')]), ('PX360', [('$XB', '', ''), ('$XA', '', '')]), ('ProsperoEden', [('$ANA', 'Ana P', ''), ('$BEN', 'Benny', '')])]" ]] || fail "$(people "d['emulators']")"
[[ "$(people "sorted((e['name'],e['system']) for e in d['emulators'])")" == "[('Mariachii', 'Switch 2'), ('PX360', 'Xbox 360'), ('ProsperoEden', 'Switch')]" ]] || fail "each emulator's console: $(people "[(e['name'],e.get('system')) for e in d['emulators']]")"
until_ok "Ana's Mariachii save didn't go up in its own slot" eval '[[ "$(romm 1)" == "autosave-mariachii $NX" ]]'

echo "2. what can't be right is refused, whole"
[[ "$(said /api/users/players '{"players":{"prosperoeden":{"1cca6f81":"'$ANA'","1cca6f82":"'$ANA'"}}}')" == *"same player in ProsperoEden"* ]] || fail "a player for two"
[[ "$(said /api/users/players '{"players":{"prosperoeden":{"1cca6f82":"458ACB00000000000000000000000000"}}}')" == *"players changed"* ]] || fail "a player that isn't there"
[[ "$(said /api/users/players '{"players":{"mariachii":{"1cca6f82":"3"}}}')" == *"players changed"* ]] || fail "a number nobody has"
[[ "$(said /api/users/unlink '{"account":"1cca6f82"}')" == *"isn't linked"* ]] || fail "unlinking nobody"
is "['on']" False || fail "a refusal changed something"
grep -q '"players"\|"users"' "$T/data/config.json" && fail "a refusal left something"

echo "3. everyone's players, picked before anybody else ever played: nothing of Ana's moves"
post /api/users/players '{"players":{"prosperoeden":{"1cca6f81":"'$ANA'","1cca6f82":"'$BEN'"},"px360":{"1cca6f81":"'$XA'","1cca6f82":"'$XB'"},"mariachii":{"1cca6f81":"0","1cca6f82":"1"}}}' >/dev/null
is "['account']" Ana && has ana && has_file "$ES/$ANA/0100/a.bin" ana && has_file "$M/save/$NX/a.bin" ana || fail "Ana after that"

echo "4. Ben's RomM user is linked while Ana plays: not hers, and nothing of hers changes"
admin next_user '{"user":1}'
post /api/users/pair '{"account":"1cca6f82","name":"Ben"}' >/dev/null
until_ok "Ben linked as Ana's RomM user" eval '[[ "$(status "d[\"pairing\"][\"status\"]")" == error ]]'
[[ "$(status "d['pairing']['message']")" == "That's Ana's RomM user"* ]] || fail "$(status "d['pairing']")"
admin next_user '{"user":2}'
post /api/users/pair '{"account":"1cca6f82","name":"Ben"}' >/dev/null
until_ok "Ben wasn't linked" eval '[[ "$(people "[a[\"romm\"] for a in d[\"accounts\"]]")" == "['"'tester', 'ben', ''"']" ]]'
[[ "$(status "d['username']")" == tester ]] && is "['account']" Ana || fail "Ana's own pairing changed"
[[ "$(said /api/users/pair '{"account":"1cca6f82","name":"Ben"}')" == *"Unlink Ben first"* ]] || fail "linked over"
[[ "$(said /api/users/pair '{"account":"1cca6f81","name":"Ana"}')" == *"Unlink Ana first"* ]] || fail "linked over, the one playing"
curl -s "$API/api/users/people" | grep -q "rmm_" && fail "a token given out"

echo "4b. Cid signs in before Ben ever has: nothing of Ana's, and no player of Ben's either"
turn "1cca6f83 Cid"
[[ ! -e "$SAVE" && ! -e "$ES/$ANA" && ! -e "$ES/$BEN" && ! -e "$XS/$XA" && ! -e "$XS/$XB" && ! -e "$M/save" && ! -e "$M/profiles/1" ]] || fail "Cid has somebody's: $(find "$ES" "$XS" "$M" -type f)"
[[ "$(status "d['paired']")" == False && "$(cat "$T/data/users/here")" == 1cca6f83 ]] || fail "Cid's turn"

echo "5. Ben signs in: his RomM user, his players' saves, and the emulators open as his"
turn "1cca6f82 Ben"
[[ "$(status "d['username']")" == ben ]] || fail "Ben's pairing: $(status "d['username']")"
has_file "$ES/$BEN/0100/a.bin" ben && has_file "$XS/$XB/415607E1/s" ben && has_file "$M/profiles/1/save/$NX/a.bin" ben || fail "the saves Ben had before this"
[[ ! -e "$ES/$ANA" && ! -e "$XS/$XA" && ! -e "$SAVE" && ! -e "$M/save" && ! -e "$M/config.ini" ]] || fail "Ben has something of Ana's"
has_file "$M/covers/a" art && has_file "$M/roms/Zelda [$NX].nup" NUP || fail "the games are everyone's"
has_file "$M/active-player" 1 || fail "Mariachii opens as $(cat "$M/active-player")"
[[ "$(python3 -c "import json; print(json.load(open('$CFG'))['profiles'])")" == "{'current': '$BEN', 'first': '$ANA'}" ]] || fail "it opens as $(cat "$CFG")"
grep -q '"seed": 18446744073709551615' "$CFG" || fail "the emulator's settings were rewritten"
grep -q "\"current\": \"$ANA\"" "$CFG.rommps-kept" || fail "no copy of the settings as they were"
until_ok "Ben's Mariachii save didn't go up" eval '[[ "$(romm 2)" == "autosave-mariachii $NX" ]]'
[[ "$(said /api/users/players '{"players":{"prosperoeden":{"1cca6f82":"'$ANA'"}}}')" == *"another account's"* ]] || fail "Ben took Ana's player"

echo "6. Ana is back: hers, all of it, and nothing of his"
turn "1cca6f81 Ana"
has ana && has_file "$ES/$ANA/0100/a.bin" ana && has_file "$XS/$XA/415607E1/s" ana && has_file "$M/save/$NX/a.bin" ana || fail "Ana's saves"
[[ ! -e "$ES/$BEN" && ! -e "$XS/$XB" && ! -e "$M/profiles/1" && ! -e "$M/active-player" ]] || fail "Ana has Ben's players"
grep -q "\"current\": \"$ANA\"" "$CFG" || fail "it doesn't open as Ana"

echo "7. Mariachii gives Ana's next player Ben's number: it's hers, and never his"
mplayer "$M/profiles/1" "Ana Two" ana-two
[[ "$(players mariachii)" == "[('0', 'Ana M', '1cca6f81'), ('1', 'Ana Two', ''), ('1@1cca6f82', 'Ben M', '1cca6f82')]" ]] || fail "$(players mariachii)"
[[ "$(players px360)" == "[('$XA', '', '1cca6f81'), ('$XB', '', '1cca6f82')]" ]] || fail "$(players px360)"
[[ "$(said /api/users/players '{"players":{"mariachii":{"1cca6f82":"1"}}}')" == *"already has a player with that number"* ]] || fail "two sets under one number"
[[ "$(said /api/users/players '{"players":{"mariachii":{"1cca6f83":"1"}}}')" == *"already has a player with that number"* ]] || fail "Cid's would meet Ben's"
[[ "$(said /api/users/players '{"players":{"mariachii":{"1cca6f81":"1@1cca6f82"}}}')" == *"is Ben's"* ]] || fail "Ana took Ben's"
post /api/users/players '{"players":{"prosperoeden":{"1cca6f81":"'$ANA'","1cca6f82":"'$BEN'"},"px360":{"1cca6f81":"'$XA'","1cca6f82":"'$XB'"},"mariachii":{"1cca6f81":"0","1cca6f82":"1@1cca6f82"}}}' >/dev/null
turn "1cca6f82 Ben"
has_file "$M/profiles/1/save/$NX/a.bin" ben && has_file "$M/active-player" 1 || fail "Ben's player: $(cat "$M/profiles/1/save/$NX/a.bin")"
turn "1cca6f81 Ana"
has_file "$M/profiles/1/save/$NX/a.bin" ana-two && has_file "$M/save/$NX/a.bin" ana || fail "Ana's second player"
[[ "$(curl -sf "$MOCK/_admin/dump?user=2" | python3 -c "import json,sys; print(len([1 for s in json.load(sys.stdin)['saves'] if s.get('emulator')=='mariachii']))")" == 1 ]] || fail "Ben's RomM got something of Ana's"

echo "8. a save Mariachii was in the middle of swapping is left alone"
mv "$M/save/$NX" "$M/save/$NX.previous"; post /api/sync >/dev/null; sleep 2; idle
[[ ! -e "$M/save/$NX" ]] && has_file "$M/save/$NX.previous/a.bin" ana || fail "touched: $(ls "$M/save")"
mv "$M/save/$NX.previous" "$M/save/$NX"

echo "9. an account nobody linked: none of anybody's saves, and its own stay here"
turn "1cca6f83 Cid"
[[ ! -e "$SAVE" && ! -e "$ES/$ANA" && ! -e "$ES/$BEN" && ! -e "$XS/$XA" && ! -e "$M/save" && ! -e "$M/profiles/1" && "$(status "d['paired']")" == False ]] || fail "Cid has somebody's"
echo cid > "$SAVE"
turn "1cca6f81 Ana"; has ana || fail "Ana after Cid: $(cat "$SAVE")"

echo "10. Ben is unlinked: his link, records and saves here are gone, RomM's and everyone else's stay"
[[ -d "$T/data/users/1cca6f82" ]] || fail "Ben has nothing put away"
post /api/users/unlink '{"account":"1cca6f82"}' >/dev/null
[[ ! -e "$T/data/users/1cca6f82" && -d "$T/data/users/1cca6f83" ]] || fail "$(ls "$T/data/users")"
grep -q 1cca6f82 "$T/data/config.json" "$T/data/state.json" && fail "something of Ben's is left"
[[ "$(romm 2)" == "autosave-mariachii $NX" ]] || fail "RomM's copy: $(romm 2)"
has ana && has_file "$M/save/$NX/a.bin" ana && [[ "$(status "d['username']")" == tester ]] || fail "Ana after that"
turn "1cca6f82 Ben"
[[ ! -e "$SAVE" && ! -e "$M/profiles/1" && "$(status "d['paired']")" == False ]] || fail "Ben starts with nothing"
turn "1cca6f83 Cid"; has cid || fail "Cid's save"
turn "1cca6f81 Ana"

echo "11. the one playing is unlinked: the saves stay where they are"
post /api/users/unlink '{"account":"1cca6f81"}' >/dev/null
[[ "$(status "d['paired']")" == False ]] && has ana && has_file "$M/save/$NX/a.bin" ana || fail "Ana's saves went"
[[ ! -e "$T/data/users/kept" ]] || fail "something was set aside: $(find "$T/data/users/kept" -type f)"
echo "PASS"
