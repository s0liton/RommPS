#!/usr/bin/env bash
# EglantinePS5 and PS5-ECAM's Eden on the Users page (src/users.c): neither
# says which PS5 account a Switch user belongs to (no "users" in their config,
# unlike ProsperoEden), so it's whatever gets picked here. Each account's pick
# is the user the emulator opens as on their turn, and the other one's saves
# are never there. ECAM keeps Eden's files in a folder it moved to
# (/data/eden, marked .ecam-separated-v2), not in its own root.
#   make host && tests/users_switch_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8890 WEB_PORT=8792
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -50 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
said() { curl -s -X POST "$API$1" -d "$2"; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
people() { curl -sf "$API/api/users/people" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
until_ok() { local what="$1"; shift; for _ in $(seq 1 80); do if "$@"; then return 0; fi; sleep 0.25; done; fail "$what"; }
account() { printf '%s\n' "$1" > "$T/data/account.new"; mv "$T/data/account.new" "$T/data/account"; }
is() { [[ "$(status "d['users']$1")" == "$2" ]]; }
idle() { until_ok "busy" eval '[[ "$(status "d[\"sync\"][\"running\"]")" == False ]]'; }
turn() { account "$1"; until_ok "${1#* }'s turn didn't come" is "['account']" "${1#* }"; idle; }
has_file() { [[ "$(cat "$1" 2>/dev/null)" == "$2" ]]; }
current() { python3 -c "import json; print(json.load(open('$1'))['profiles']['current'])"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }

# A yuzu fork's profiles.dat: 0xC8 bytes a user from 0x10, the id backwards, the name at +0x28.
profiles_dat() { # profiles_dat FILE UID NAME UID NAME
  mkdir -p "$(dirname "$1")"
  python3 - "$@" <<'PY'
import sys
out=bytes(16)
args=sys.argv[2:]
for uid,name in zip(args[0::2],args[1::2]):
    u=bytes.fromhex(uid)[::-1]; out+=(u+u+bytes(8)+name.encode().ljust(32,b"\0")).ljust(0xC8,b"\0")
open(sys.argv[1],"wb").write(out.ljust(1616,b"\0"))
PY
}
# Their config as the emulators write it: who's open now and who was made first, nobody's account.
nx_config() { # nx_config FILE CURRENT FIRST
  mkdir -p "$(dirname "$1")"
  printf '{\n  "library": {"seed": 18446744073709551615},\n  "profiles": {\n    "current": "%s",\n    "first": "%s"\n  }\n}\n' "$2" "$3" > "$1"
}

EA=523A6CD39F970CEC2FF527E38E369863 EB=6B1C0F2E7A6D4E3C9B2F1E0D3C4B5A69
CA=E8A8633802BAB4C1ABE83FB55503FB2F CB=1F2E3D4C5B6A79880716253443526170
EGL="$T/eglantineps5" EDEN="$T/eden"
ES="$EGL/user/nand/user/save/0000000000000000" CS="$EDEN/user/nand/user/save/0000000000000000"
mkdir -p "$T/data" "$T/homebrew" "$EGL/roms" "$T/ps5cemu" "$T/cemu" "$EDEN/roms" "$ES/$EA/0100" "$ES/$EB/0100" "$CS/$CA/0100" "$CS/$CB/0100"
touch "$EDEN/.ecam-separated-v2"
# ECAM's Wii U: Cemu's settings.xml names whoever played last (80000003 here),
# ECAM's own ps5cemu.json which Cemu account each PS5 account plays as.
CE="$T/cemu" KW="$T/cemu/mlc01/usr/save/00050000/1010ec00"
mkdir -p "$CE/games" "$KW/user/80000001" "$KW/user/80000003" "$KW/meta"; touch "$CE/.ecam-separated-v2"
printf 'WUX0-image' > "$CE/games/Kart (USA).wux"
printf '{"wiiu":[{"titleId":"000500001010ec00","path":"%s"}]}' "$CE/games/Kart (USA).wux" > "$T/ps5cemu/library.json"
printf '<content><Account><PersistentId>2147483651</PersistentId></Account></content>' > "$CE/settings.xml"
echo ana-kart > "$KW/user/80000001/userdata.dat"; echo not-anas > "$KW/user/80000003/userdata.dat"; echo '<meta/>' > "$KW/meta/meta.xml"
printf '{"accountPerUser": true, "accountsByUser": {"0x1cca6f81": "80000001"}}\n' > "$T/ps5cemu/ps5cemu.json"
# An emulator that handed its only system to another one: its saves don't sync, and are still Ana's.
HANDED="$T/handed/saves/Snes9x/Chrono Trigger (USA).srm"
mkdir -p "$(dirname "$HANDED")" "$T/handed/roms/snes"; echo ana > "$HANDED"
echo ana > "$ES/$EA/0100/a.bin"; echo ben > "$ES/$EB/0100/a.bin"
echo ana > "$CS/$CA/0100/a.bin"; echo ben > "$CS/$CB/0100/a.bin"
profiles_dat "$EGL/user/nand/system/save/8000000000000010/su/avators/profiles.dat" $EA "Ana E" $EB "Ben E"
profiles_dat "$EDEN/user/nand/system/save/8000000000000010/su/avators/profiles.dat" $CA "Ana C" $CB "Ben C"
nx_config "$EGL/config/eglantineps5.json" $EA $EA
nx_config "$EDEN/config/prosperoeden.json" $CA $CA

# The catalog's two entries with the paths moved under $T. ECAM plays Switch next
# to nobody here, so it's the main one, as it is on a console without ProsperoEden.
cat > "$T/data/config.json" <<JSON
{"web_port": $WEB_PORT, "exit_delay_sec": 1, "sync_interval_min": 0, "profiles_custom": true,
 "profiles": [
  {"id":"eglantineps5","name":"EglantinePS5","enabled":true,"root":"$EGL","rom_dir":"{root}/roms","bios_dir":"{root}",
   "platforms":[{"romm":["switch-2"],"dir":"switch2","emulator":"eglantineps5","flat_games":true,"save_layout":"switch",
     "bundle_dirs":"{root}/user/nand/user/save/0000000000000000/{switch_user}","switch_users":"{root}/config/eglantineps5.json"}]},
  {"id":"ps5cemu","name":"PS5-ECAM","enabled":true,"root":"$T/ps5cemu",
   "platforms":[{"romm":["wiiu"],"dir":"wiiu","emulator":"cemu","user_dir":"$CE","rom_dir":"{user_dir}/games","bios_dir":"{user_dir}",
     "save_layout":"wiiu","bundle_dirs":"{user_dir}/mlc01/usr/save"},
    {"romm":["switch"],"dir":"switch","emulator":"eden","user_dir":"{root}/eden,$EDEN","user_dir_has":".ecam-separated-v2",
     "rom_dir":"{user_dir}/roms","bios_dir":"{user_dir}","save_layout":"switch",
     "bundle_dirs":"{user_dir}/user/nand/user/save/0000000000000000/{switch_user}","switch_users":"{user_dir}/config/prosperoeden.json"}]},
  {"id":"handed","name":"Handed","enabled":true,"root":"$T/handed","exclude":["snes"],
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves/Snes9x","save_exts":".srm","platforms":[{"romm":["snes"],"dir":"snes","emulator":"snes9x"}]}]}
JSON
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
until_ok "no mock" curl -sf "$MOCK/api/heartbeat" -o /dev/null
admin platform '{"id":80,"slug":"wiiu","name":"Wii U"}'
admin rom '{"id":800,"platform_id":80,"name":"Kart","fs_name":"Kart (USA).wux"}'
kart() { # kart USER: what's in that RomM user's Kart save for the account
  curl -sf "$MOCK/_admin/dump?user=$1" | python3 -c "
import io,json,sys,zipfile
for s in json.load(sys.stdin)['saves']:
    if s.get('emulator') == 'cemu':
        z = zipfile.ZipFile(io.BytesIO(s['content'].encode('latin1'))); print(z.read('1010ec00/user/account/userdata.dat').decode().strip())"; }
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_CATALOG="$ROOT/platform/ps5/emulators.json" ROMM_SYNC_APP_INSTALLED=1 "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
until_ok "the service didn't start" curl -sf "$API/api/status" -o /dev/null

echo "1. both emulators and their players are on the Users page, each under its own console"
echo "1cca6f81 Ana" > "$T/data/account"; printf '1cca6f81 Ana\n1cca6f82 Ben\n' > "$T/data/accounts"
until_ok "Ana wasn't seen" is "['id']" 1cca6f81
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
until_ok "didn't pair" eval '[[ "$(status "d[\"paired\"]")" == True ]]'
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
idle
[[ "$(people "sorted((e['name'],e['system']) for e in d['emulators'])")" == "[('EglantinePS5', 'Switch 2'), ('PS5-ECAM', 'Switch')]" ]] ||
  fail "$(people "[(e['name'],e.get('system')) for e in d['emulators']]")"
[[ "$(people "sorted((e['id'],sorted((p['id'],p['name'],p['account']) for p in e['players'])) for e in d['emulators'])")" == \
  "[('eglantineps5', [('$EA', 'Ana E', ''), ('$EB', 'Ben E', '')]), ('ps5cemu', [('$CB', 'Ben C', ''), ('$CA', 'Ana C', '')])]" ]] ||
  fail "$(people "d['emulators']")"

echo "1b. Wii U: Ana's own Cemu account goes up, not the one settings.xml says played last"
until_ok "Ana's Kart save didn't go up" eval '[[ "$(kart 1)" == ana-kart ]]'

echo "2. picked: Ana keeps hers, a player for two is refused"
[[ "$(said /api/users/players '{"players":{"ps5cemu":{"1cca6f81":"'$CA'","1cca6f82":"'$CA'"}}}')" == *"same player in PS5-ECAM"* ]] || fail "a player for two"
post /api/users/players '{"players":{"eglantineps5":{"1cca6f81":"'$EA'","1cca6f82":"'$EB'"},"ps5cemu":{"1cca6f81":"'$CA'","1cca6f82":"'$CB'"}}}' >/dev/null
[[ "$(people "sorted((e['id'],sorted((p['id'],p['account']) for p in e['players'])) for e in d['emulators'])")" == \
  "[('eglantineps5', [('$EA', '1cca6f81'), ('$EB', '1cca6f82')]), ('ps5cemu', [('$CB', '1cca6f82'), ('$CA', '1cca6f81')])]" ]] ||
  fail "$(people "d['emulators']")"
has_file "$ES/$EA/0100/a.bin" ana && has_file "$CS/$CA/0100/a.bin" ana || fail "Ana's saves moved"

echo "3. Ben's turn: both open as his player, with his saves and none of Ana's"
turn "1cca6f82 Ben"
has_file "$ES/$EB/0100/a.bin" ben && has_file "$CS/$CB/0100/a.bin" ben || fail "Ben's saves aren't there"
[[ ! -e "$ES/$EA" && ! -e "$CS/$CA" ]] || fail "Ben has Ana's: $(ls "$ES" "$CS")"
[[ "$(current "$EGL/config/eglantineps5.json")" == "$EB" ]] || fail "EglantinePS5 opens as $(current "$EGL/config/eglantineps5.json")"
[[ "$(current "$EDEN/config/prosperoeden.json")" == "$CB" ]] || fail "ECAM's Eden opens as $(current "$EDEN/config/prosperoeden.json")"
grep -q '"seed": 18446744073709551615' "$EGL/config/eglantineps5.json" || fail "EglantinePS5's settings were rewritten"
[[ ! -e "$T/ps5cemu/eden" ]] || fail "ECAM's own root got Eden's files"
[[ ! -e "$HANDED" ]] || fail "Ben has Ana's save from an emulator that handed its system over"
[[ "$(said /api/users/players '{"players":{"ps5cemu":{"1cca6f82":"'$CA'"}}}')" == *"another account's"* ]] || fail "Ben took Ana's player"

echo "4. Ana is back: hers again, opened as hers"
turn "1cca6f81 Ana"
has_file "$ES/$EA/0100/a.bin" ana && has_file "$CS/$CA/0100/a.bin" ana || fail "Ana's saves"
[[ ! -e "$ES/$EB" && ! -e "$CS/$CB" ]] || fail "Ana has Ben's"
has_file "$HANDED" ana || fail "Ana's save in the emulator that handed its system over"
[[ "$(current "$EGL/config/eglantineps5.json")" == "$EA" && "$(current "$EDEN/config/prosperoeden.json")" == "$CA" ]] || fail "doesn't open as Ana"
[[ ! -e "$T/data/users/kept" ]] || fail "something was set aside: $(find "$T/data/users/kept" -type f)"

echo "5. a newer Kart save from RomM comes into Ana's Cemu account, settings.xml still saying 80000003"
b64=$(python3 -c "import base64,io,zipfile; b=io.BytesIO(); z=zipfile.ZipFile(b,'w'); z.writestr('1010ec00/user/80000001/userdata.dat','from-romm'); z.close(); print(base64.b64encode(b.getvalue()).decode())")
admin save "{\"rom_id\":800,\"slot\":\"autosave\",\"file_name\":\"1010ec00.zip\",\"emulator\":\"cemu\",\"content_b64\":\"$b64\"}"
post /api/sync >/dev/null
until_ok "it didn't come into 80000001" has_file "$KW/user/80000001/userdata.dat" from-romm
has_file "$KW/user/80000003/userdata.dat" not-anas || fail "80000003 changed: $(cat "$KW/user/80000003/userdata.dat")"

echo "PASS"
