#!/usr/bin/env bash
# The console's own games (the catalog's "PS4 and PS5 games", "console_games"),
# against tests/mock_romm.py, with the console's folders stood up under a temp
# folder and the PS5 catalog's own entry pointed at them:
#   - it's found where the console keeps its users, and only there
#   - packages, game folders and disk images land in the games folders, and
#     the folders and images go on ShadowMountPlus's list (off it again when
#     deleted), the user's own lines left alone
#   - a package goes to the console's installer once it's down (the host's
#     stands in: <data>/installs), a folder's packages in order; one the
#     console turns down stays, and Install hands it over again
#   - the library says which games are packages, and which are installed
#   - a game's save data goes up as it is, <title id>.zip in a slot of its
#     own, the first console user's only
#   - nothing moves either way while the game is open
#   - RomM's newer save goes over the one the console has, never onto a game
#     that has none yet, and never a save that isn't the console's own kind
#   make host && tests/psgames_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8897 WEB_PORT=8784
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
count() { curl -sf "$API/api/status" | python3 -c "import json,sys; s=json.load(sys.stdin)['sync']; print(s['sync_count'] if not s['running'] else -1)"; }
wait_sync() { for _ in $(seq 1 60); do [[ "$(count)" -ge "$1" ]] && return 0; sleep 0.5; done; fail "sync #$1 did not finish"; }
syncnow() { local n; n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1)); }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "$2" >/dev/null; }
units() { # RomM's saves of a game: name, emulator, slot and what's in each zip, oldest first
  curl -sf "$MOCK/_admin/dump" | python3 -c "
import json,sys,io,zipfile,urllib.request
out=[]
for s in sorted(json.load(sys.stdin)['saves'], key=lambda s: s['id']):
    if s['rom_id'] != $1: continue
    z=zipfile.ZipFile(io.BytesIO(urllib.request.urlopen('$MOCK/_admin/save_content?id=%d' % s['id']).read()))
    out.append('%s %s %s %s' % (s['file_name'].split(' [')[0], s['emulator'], s['slot'], ','.join('%s=%s' % (n, z.read(n).decode()) for n in sorted(z.namelist()))))
print('\n'.join(out))"; }
zip_b64() { python3 - "$@" <<'PY'
import base64, io, sys, zipfile
b = io.BytesIO()
with zipfile.ZipFile(b, "w") as z:
    for a in sys.argv[1:]:
        n, v = a.split("=", 1)
        z.writestr(n, v)
print(base64.b64encode(b.getvalue()).decode())
PY
}
theirs() { admin save "{\"rom_id\":$1,\"slot\":\"autosave-ps5-console\",\"file_name\":\"$2.zip\",\"emulator\":\"ps5-console\",\"content_b64\":\"$3\"}"; }
getjob() { for _ in $(seq 1 80); do [[ -e "$1" ]] && return 0; sleep 0.25; done; fail "$1 never came down: $(find "$T/games" "$T/games/PS4" 2>/dev/null)"; }

ME="$T/home/10000000"; OTHER="$T/home/1000000a"
printf '# mine\n/mnt/usb0/Some Game\n' > "$T/manual.lst.mine"
mkdir -p "$T/shadowmount" && cp "$T/manual.lst.mine" "$T/shadowmount/manual.lst"
mkdir -p "$T/data" "$T/homebrew" "$T/mnt" "$ME/savedata" "$ME/savedata_prospero" "$OTHER/savedata"
# The PS5 catalog's entry, its folders moved under $T; {console_users} is the platform's to fill in.
python3 - "$ROOT/platform/ps5/emulators.json" "$T" "$WEB_PORT" <<'PY'
import json, sys
src, root, port = sys.argv[1:4]
e = [e for e in json.load(open(src))["emulators"] if e["id"] == "ps-games"][0]
assert e["detect"] == ["{console_users}"] and e["profile"]["rom_dir"] == "{root}/games/PS5", e
assert [x["rom_dir"] for x in e["profile"]["platforms"] if "ps4" in x["romm"]] == ["{root}/games/PS4"], e
p = e["profile"]
p.update(root=root, ps_users=root + "/home", image_mounts=root + "/mnt", manual_list=root + "/shadowmount/manual.lst")
json.dump([dict(e, detect=[root + "/home"]), dict(e, id="ps-old", name="Unfilled", detect=["{console_users}"])], open(root + "/catalog.json", "w"))
json.dump({"web_port": int(port), "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": True,
           "profiles": [dict(p, id="ps-games", name="PS4 and PS5 games", enabled=True)]}, open(root + "/data/config.json", "w"))
PY
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/apps" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_CATALOG="$T/catalog.json" "$ROOT/build/host/romm-sync" >"$T/daemon.log" 2>&1 &
for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
sleep 2   # let the (unpaired, skipped) startup sync pass

echo "1. found where the console keeps its users (never by a placeholder nobody filled); each kind of game lands where it belongs"
admin platform '{"id":73,"slug":"ps4","name":"PlayStation 4"}'
admin platform '{"id":74,"slug":"ps5","name":"PlayStation 5"}'
admin rom '{"id":730,"platform_id":73,"name":"Bloodborne","fs_name":"Bloodborne [CUSA00900].pkg"}'
admin rom "$(python3 -c "import json; print(json.dumps({'id':740,'platform_id':74,'name':'Astro','fs_name':'Astro','files':[
  {'id':7401,'file_name':'param.json','sub':'sce_sys','content':'{\"titleId\": \"PPSA01325\"}'},
  {'id':7402,'file_name':'eboot.bin','sub':'','content':'ELF'},
  {'id':7403,'file_name':'readme.txt','sub':'','content':'part of the game'}]}))")"
admin rom '{"id":741,"platform_id":74,"name":"Plain Game","fs_name":"Plain Game.ffpkg"}'
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
for _ in $(seq 1 20); do [[ "$(curl -sf "$API/api/status" | python3 -c "import json,sys; print(json.load(sys.stdin)['paired'])")" == True ]] && break; sleep 0.5; done
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
wait_sync 1
found=$(curl -sf "$API/api/setup/detect" | python3 -c "import json,sys; print(sorted(c.get('id','') for c in json.load(sys.stdin)))")
[[ "$found" == "['ps-games']" ]] || fail "the console's games must be offered once, by the users folder: $found"
for id in 730 740 741; do post /api/download "{\"rom_id\":$id,\"name\":\"g$id\"}" >/dev/null; done
getjob "$T/games/PS4/Bloodborne [CUSA00900].pkg"; getjob "$T/games/PS5/Astro/sce_sys/param.json"; getjob "$T/games/PS5/Plain Game.ffpkg"
[[ -f "$T/games/PS5/Astro/eboot.bin" && -f "$T/games/PS5/Astro/readme.txt" ]] || fail "a game folder must come down whole: $(find "$T/games/PS5/Astro")"
for _ in $(seq 1 40); do [[ -s "$T/data/installs" ]] && break; sleep 0.25; done
[[ "$(cat "$T/data/installs")" == "$T/games/PS4/Bloodborne [CUSA00900].pkg" ]] \
  || fail "the package, and only the package, must go to the console's installer: $(cat "$T/data/installs" 2>&1)"

for _ in $(seq 1 40); do [[ "$(wc -l < "$T/shadowmount/manual.lst")" == 4 ]] && break; sleep 0.25; done
[[ "$(sort "$T/shadowmount/manual.lst")" == "$(printf '%s\n' '# mine' '/mnt/usb0/Some Game' "$T/games/PS5/Astro" "$T/games/PS5/Plain Game.ffpkg" | sort)" ]] \
  || fail "the game folder and the disk image, and no package, must join ShadowMountPlus's list beside the user's lines: $(cat "$T/shadowmount/manual.lst")"

echo "2. save data goes up as it is, a zip per title in a slot of its own; the other console user's stays"
mkdir -p "$ME/savedata/CUSA00900" "$ME/savedata_prospero/PPSA01325" "$OTHER/savedata/CUSA00900"
printf 'image-1' > "$ME/savedata/CUSA00900/sdimg_SAVEDATA00"; printf 'key-1' > "$ME/savedata/CUSA00900/SAVEDATA00.bin"
printf 'astro-1' > "$ME/savedata_prospero/PPSA01325/sdimg_sce_sdmemory"
printf 'not-mine' > "$OTHER/savedata/CUSA00900/sdimg_SAVEDATA00"
syncnow
[[ "$(units 730)" == "CUSA00900 ps5-console autosave-ps5-console CUSA00900/SAVEDATA00.bin=key-1,CUSA00900/sdimg_SAVEDATA00=image-1" ]] \
  || fail "a PS4 game's save data must go up whole under its title id: $(units 730)"
[[ "$(units 740)" == "PPSA01325 ps5-console autosave-ps5-console PPSA01325/sdimg_sce_sdmemory=astro-1" ]] \
  || fail "a PS5 game's save data must go up under the title id its param.json has: $(units 740)"
syncnow
[[ "$(units 730 | wc -l)" == 1 ]] || fail "unchanged save data went up again: $(units 730)"

echo "3. nothing goes up while the game is open; it does once it's closed"
echo CUSA00900 > "$T/data/alive"
sleep 1.1; printf 'image-2' > "$ME/savedata/CUSA00900/sdimg_SAVEDATA00"
syncnow
[[ "$(units 730 | wc -l)" == 1 ]] || fail "save data went up while its game was open: $(units 730)"
rm "$T/data/alive"
syncnow
[[ "$(units 730 | tail -1)" == *"sdimg_SAVEDATA00=image-2" ]] || fail "save data didn't go up once the game closed: $(units 730)"

echo "4. RomM's newer save goes over the console's, once the game is closed"
sleep 1.1
theirs 730 CUSA00900 "$(zip_b64 CUSA00900/sdimg_SAVEDATA00=image-3 CUSA00900/SAVEDATA00.bin=key-3)"
echo CUSA00900 > "$T/data/alive"
syncnow
[[ "$(cat "$ME/savedata/CUSA00900/sdimg_SAVEDATA00")" == image-2 ]] || fail "RomM's save came down onto a game that was open"
grep -q "its save comes down once the game is closed" "$T/daemon.log" || fail "no word that RomM's save waits for the game to close"
[[ "$(grep 'sync done' "$T/daemon.log" | tail -1)" == *" 0 failed"* ]] || fail "a save waiting for its game to close counted as a failure"
rm "$T/data/alive"
syncnow
[[ "$(cat "$ME/savedata/CUSA00900/sdimg_SAVEDATA00")/$(cat "$ME/savedata/CUSA00900/SAVEDATA00.bin")" == image-3/key-3 ]] \
  || fail "RomM's newer save must replace the console's: $(find "$ME/savedata" -type f)"
[[ "$(cat "$OTHER/savedata/CUSA00900/sdimg_SAVEDATA00")" == not-mine ]] || fail "the other console user's save was touched"

echo "5. a save that isn't the console's own kind (an emulator's, under the same title id) never takes its place"
sleep 1.1
theirs 730 CUSA00900 "$(zip_b64 CUSA00900/SAVEDATA00/data.bin=shadps4 CUSA00900/SAVEDATA00/sce_sys/param.sfo=sfo)"
syncnow
[[ "$(cat "$ME/savedata/CUSA00900/sdimg_SAVEDATA00")" == image-3 && ! -e "$ME/savedata/CUSA00900/SAVEDATA00" ]] \
  || fail "an emulator's save replaced the console's: $(find "$ME/savedata" -type f)"
grep -q "isn't the console's own save data for CUSA00900" "$T/daemon.log" || fail "no word on the save that was left on RomM"

echo "6. a disk image's title id comes from where it's mounted; RomM's save waits for the console to make the game's own"
mkdir -p "$T/mnt/Plain Game_9f8e21/sce_sys"; echo '{"titleId":"PPSA07777"}' > "$T/mnt/Plain Game_9f8e21/sce_sys/param.json"
theirs 741 PPSA07777 "$(zip_b64 PPSA07777/sdimg_sce_sdmemory=from-romm)"
syncnow
[[ ! -e "$ME/savedata_prospero/PPSA07777" ]] || fail "save data was made for a game the console never saved: $(find "$ME/savedata_prospero")"
grep -q "RomM's save waits until the game has saved once on this console" "$T/daemon.log" || fail "no word that RomM's save waits"

echo "7. the library says which games are packages, and whether the console has them installed"
item() { curl -sf "$API/api/roms?platform_id=$1&limit=${3:-60}" | python3 -c "
import json,sys; g=[i for i in json.load(sys.stdin)['items'] if i['id'] == $2][0]; print(g.get('installed'), g.get('package'), g.get('app_installed'))"; }
[[ "$(item 73 730)" == "True True False" ]] || fail "a package that's down and not installed yet: $(item 73 730)"
[[ "$(item 74 740)" == "True None None" && "$(item 74 741)" == "True None None" ]] || fail "a game folder or a disk image is no package: $(item 74 740) / $(item 74 741)"
mkdir -p "$T/apps/CUSA00900"
[[ "$(item 73 730)" == "True True True" ]] || fail "a package the console installed must say so: $(item 73 730)"
sent=$(wc -l < "$T/data/installs")
r=$(curl -s -X POST "$API/api/install" -d '{"rom_id":730}')
[[ "$r" == *"CUSA00900 is installed already"* && "$(wc -l < "$T/data/installs")" == "$sent" ]] \
  || fail "a game the console has installed must never go to its installer again: $r"

echo "8. a package the console turns down stays where it is; Install hands it over again"
job() { curl -sf "$API/api/downloads" | python3 -c "import json,sys; d=[d for d in json.load(sys.stdin) if d.get('rom_id') == $1]; print((d[0]['status'] + '|' + d[0].get('error','')) if d else '')"; }
admin rom '{"id":731,"platform_id":73,"name":"Second","fs_name":"Second [CUSA00901].pkg"}'
[[ "$(item 73 731 61)" == "False True None" ]] || fail "a package not down yet: $(item 73 731 61)"   # (a page size not asked for yet: RomM's list as it is now)
echo "the console's installer said 0x80990015" > "$T/data/install_fail"
post /api/download '{"rom_id":731,"name":"Second"}' >/dev/null
for _ in $(seq 1 80); do [[ "$(job 731)" == error* ]] && break; sleep 0.25; done
[[ "$(job 731)" == "error|Downloaded, but not installed: the console's installer said 0x80990015" ]] || fail "a refused install must say so: $(job 731)"
[[ -f "$T/games/PS4/Second [CUSA00901].pkg" ]] || fail "the package must stay when the console turns it down"
r=$(curl -s -X POST "$API/api/install" -d '{"rom_id":731}')
[[ "$r" == *"0x80990015"* ]] || fail "Install must pass on what the console said: $r"
rm "$T/data/install_fail"
post /api/install '{"rom_id":731}' >/dev/null || fail "Install of a package that's here must go through"
[[ "$(tail -1 "$T/data/installs")" == "$T/games/PS4/Second [CUSA00901].pkg" ]] || fail "Install didn't hand the package over: $(cat "$T/data/installs")"
r=$(curl -s -X POST "$API/api/install" -d '{"rom_id":740}')
[[ "$r" == *"no package of this game"* ]] || fail "a game folder has nothing to install: $r"

echo "9. a folder of packages: the game, then its update, each handed over"
admin rom "$(python3 -c "import json; print(json.dumps({'id':732,'platform_id':73,'name':'Third','fs_name':'Third [CUSA00902]','files':[
  {'id':7321,'file_name':'UP0001-CUSA00902_00-THIRD00000000000-A0101-V0105.pkg','sub':'','content':'patch'},
  {'id':7322,'file_name':'UP0001-CUSA00902_00-THIRD00000000000-A0100-V0100.pkg','sub':'','content':'game'}]}))")"
[[ "$(item 73 732 62)" == "False True None" ]] || fail "a folder of packages is a package game: $(item 73 732 62)"
post /api/download '{"rom_id":732,"name":"Third"}' >/dev/null
for _ in $(seq 1 80); do [[ "$(job 732)" == done* ]] && break; sleep 0.25; done
[[ "$(tail -2 "$T/data/installs" | sed "s|$T/games/PS4/Third \[CUSA00902\]/||" | tr '\n' ' ')" == "UP0001-CUSA00902_00-THIRD00000000000-A0100-V0100.pkg UP0001-CUSA00902_00-THIRD00000000000-A0101-V0105.pkg " ]] \
  || fail "a folder's packages must go over game first: $(cat "$T/data/installs")"

echo "10. a deleted game comes off ShadowMountPlus's list; the user's lines and the other game stay"
post /api/delete '{"rom_id":741}' >/dev/null
[[ ! -e "$T/games/PS5/Plain Game.ffpkg" ]] || fail "the disk image wasn't deleted"
[[ "$(cat "$T/shadowmount/manual.lst")" == "$(printf '%s\n' '# mine' '/mnt/usb0/Some Game' "$T/games/PS5/Astro")" ]] \
  || fail "only the deleted game's line may go: $(cat "$T/shadowmount/manual.lst")"

echo "11. a package the console has finished installing is deleted; the game stays one of the console's"
PKG="$T/games/PS4/Bloodborne [CUSA00900].pkg"
size=$(stat -c %s "$PKG")
head -c "$size" /dev/zero > "$T/apps/CUSA00900/app.pkg"
[[ "$(item 73 730 63)" == "True True True" && "$(stat -c %s "$PKG")" == "$size" ]] || fail "a package the console is still writing its copy of must stay: $(stat -c %s "$PKG")"
touch -d '1 hour ago' "$T/apps/CUSA00900/app.pkg"
[[ "$(item 73 730 63)" == "True True True" ]] || fail "an installed game is still on the console: $(item 73 730 63)"
[[ -f "$PKG" && ! -s "$PKG" ]] || fail "the installed package wasn't emptied: $(ls -la "$T/games/PS4")"
r=$(curl -s -X POST "$API/api/install" -d '{"rom_id":730}')
[[ "$r" == *"installed already"* ]] || fail "what's left of an installed package isn't installed again: $r"
echo progress-later > "$ME/savedata/CUSA00900/sdimg_SAVE0001"
syncnow
[[ -f "$PKG" ]] || fail "a sync must leave an installed game's record alone"
grep -q "uploaded $ME/savedata/CUSA00900" "$T/daemon.log" || fail "an installed game's save must still go up"

echo "12. a game uninstalled from the console's own menus comes off the library's installed games"
PKG2="$T/games/PS4/Second [CUSA00901].pkg"
mkdir -p "$T/apps/CUSA00901"
head -c "$(stat -c %s "$PKG2")" /dev/zero > "$T/apps/CUSA00901/app.pkg"
touch -d '1 hour ago' "$T/apps/CUSA00901/app.pkg"
[[ "$(item 73 731 64)" == "True True True" && ! -s "$PKG2" ]] || fail "the second package wasn't settled: $(item 73 731 64)"
rm -rf "$T/apps/CUSA00901"
[[ "$(item 73 731 64)" == "False True None" ]] || fail "a game uninstalled on the console must read as not here: $(item 73 731 64)"
[[ ! -e "$PKG2" ]] || fail "what was left of the uninstalled game's package must go"

echo "13. deleting an installed game uninstalls it"
post /api/delete '{"rom_id":730}' >/dev/null || fail "an installed game must delete"
[[ "$(cat "$T/data/uninstalls")" == "CUSA00900" ]] || fail "the console wasn't asked to uninstall it: $(cat "$T/data/uninstalls" 2>&1)"
[[ ! -e "$PKG" && ! -e "$T/apps/CUSA00900" ]] || fail "the uninstalled game left something behind"
[[ "$(item 73 730 63)" == "False True None" ]] || fail "an uninstalled game must read as not here: $(item 73 730 63)"
[[ -f "$ME/savedata/CUSA00900/sdimg_SAVE0001" ]] || fail "uninstalling must leave the save"

echo "14. a game the console already has installed is one of the library's installed games"
admin rom '{"id":733,"platform_id":73,"name":"Fourth","fs_name":"Fourth [CUSA00903].pkg"}'
[[ "$(item 73 733 66)" == "False True None" ]] || fail "a package that's neither here nor installed: $(item 73 733 66)"
mkdir -p "$T/apps/CUSA00903"
[[ "$(item 73 733 67)" == "True True True" ]] || fail "a game installed on the console must read as installed: $(item 73 733 67)"
[[ -f "$T/games/PS4/Fourth [CUSA00903].pkg" && ! -s "$T/games/PS4/Fourth [CUSA00903].pkg" ]] || fail "an installed game gets its empty file: $(ls -la "$T/games/PS4")"
[[ ! -s "$T/data/installs" || "$(grep -c Fourth "$T/data/installs")" == 0 ]] || fail "a game that's installed already was installed again"

echo PASS
