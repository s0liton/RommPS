#!/usr/bin/env bash
# Saturn backup RAM as a shared card (src/memcard.c), against tests/mock_romm.py:
# a Ymir-like emulator from a test catalog, every game's saves in one 32 KB
# backup.bin it keeps mapped while it runs ("memcards_closed").
#   - a card with saves goes up; a freshly formatted one gets RomM's back
#   - nothing moves either way while the emulator runs, resting included
#   - RomM's copy comes down, interleaved dumps too
#   - one Ymir would format (wrong size, no header) is never written
# Then a YmirStation-like one: each game's own backup memory, named after the
# disc's product number ("disc_id": "saturn"), syncs as that game's save.
#   make host && tests/saturn_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8896 WEB_PORT=8783
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
count() { curl -sf "$API/api/status" | python3 -c "import json,sys; s=json.load(sys.stdin)['sync']; print(s['sync_count'] if not s['running'] else -1)"; }
wait_sync() { for _ in $(seq 1 60); do [[ "$(count)" -ge "$1" ]] && return 0; sleep 0.5; done; fail "sync #$1 did not finish"; }
syncnow() { local n; n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1)); }
card() { # versions of the card on RomM, then the newest one's md5
  curl -sf "$MOCK/_admin/dump" | python3 -c "
import json,sys; c=[x for x in json.load(sys.stdin)['cards'] if x['emulator']=='rommps-saturn' and x['name']=='backup.bin']
print(c[0]['versions'], c[0]['latest_md5']) if c else print(0, None)"; }
md5() { md5sum < "$1" | cut -d' ' -f1; }
other_console() { # a card another console put on RomM, from a file
  curl -sf -X POST "$MOCK/_admin/card_version" \
    -d "{\"emulator\":\"rommps-saturn\",\"name\":\"backup.bin\",\"file_name\":\"backup.bin\",\"path\":\"$1\"}" >/dev/null; }
mk() { python3 "$ROOT/tests/memcards.py" "$@"; }

Y="$T/YmirPS5"; BUP="$Y/backup.bin"
mkdir -p "$Y/games" "$Y/bios" "$T/data" "$T/homebrew"
PROFILE='{"root": "'"$Y"'", "rom_dir": "{root}/games", "bios_dir": "{root}/bios", "state_exts": "",
          "memcards": "{root}/backup.bin", "memcards_closed": true,
          "platforms": [{"romm": ["saturn"], "dir": "saturn", "cards": {"default": "shared", "modes": "shared"}}]}'
echo '[{"id": "ymirlike", "name": "Ymir-like", "title_ids": ["TEST00002"], "profile": '"$PROFILE"'}]' > "$T/catalog.json"
python3 - "$PROFILE" "$WEB_PORT" > "$T/data/config.json" <<'PY'
import json, sys
p = dict(json.loads(sys.argv[1]), id="ymirlike", name="Ymir-like", enabled=True)
print(json.dumps({"web_port": int(sys.argv[2]), "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": True,
                  "profiles": [p]}))
PY
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_CATALOG="$T/catalog.json" "$ROOT/build/host/romm-sync" >"$T/daemon.log" 2>&1 &
DAEMON=$!
for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
sleep 2   # let the (unpaired, skipped) startup sync pass

echo "1. a card with saves goes up as rommps-saturn's backup.bin"
mk saturn "$BUP" 2 first
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
for _ in $(seq 1 20); do [[ "$(curl -sf "$API/api/status" | python3 -c "import json,sys; print(json.load(sys.stdin)['paired'])")" == True ]] && break; sleep 0.5; done
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
wait_sync 1
[[ "$(card)" == "1 $(md5 "$BUP")" ]] || fail "the card didn't go up: $(card)"
syncnow
[[ "$(card)" == "1 $(md5 "$BUP")" ]] || fail "an unchanged card went up again: $(card)"

echo "2. nothing goes up while the emulator runs, nor once it rests in the background"
echo TEST00002 > "$T/data/alive"
sleep 1.1; mk saturn "$BUP" 3 played
syncnow
[[ "$(card)" == 1\ * ]] || fail "the card went up while its emulator ran: $(card)"
r=$(curl -s -X POST "$API/api/memcards/restore" -d '{"slot":1}')
[[ "$r" == *"close the emulator"* ]] || fail "a restore went ahead while the emulator ran: $r"
rm "$T/data/alive"
syncnow
[[ "$(card)" == "2 $(md5 "$BUP")" ]] || fail "the card didn't go up once the emulator closed: $(card)"

echo "3. nothing comes down while it runs; RomM's newer card does once it's closed, the old one kept"
mk saturn "$T/from-ps4.bin" 4 ps4
echo TEST00002 > "$T/data/alive"
sleep 1.1; other_console "$T/from-ps4.bin"
syncnow
[[ "$(md5 "$BUP")" != "$(md5 "$T/from-ps4.bin")" ]] || fail "a card came down under a running emulator"
rm "$T/data/alive"
n0=$(ls "$T/data/backups/memcards/" 2>/dev/null | wc -l || true)
syncnow
[[ "$(md5 "$BUP")" == "$(md5 "$T/from-ps4.bin")" ]] || fail "RomM's newer card didn't come down"
[[ "$(ls "$T/data/backups/memcards/" | wc -l)" -gt "$n0" ]] || fail "the card replaced wasn't kept"

echo "4. a freshly formatted card isn't sent up over one with saves: RomM's comes back"
saved=$(md5 "$BUP")
sleep 1.1; mk saturn "$BUP" 0 fresh
syncnow
[[ "$(md5 "$BUP")" == "$saved" && "$(card)" == "3 $saved" ]] || fail "a blank card replaced RomM's: $(card)"
# Nor one never written: zeros, which Ymir formats when it starts.
sleep 1.1; head -c 32768 /dev/zero > "$BUP"
syncnow
[[ "$(md5 "$BUP")" == "$saved" && "$(card)" == "3 $saved" ]] || fail "a zeroed card replaced RomM's: $(card)"

echo "5. one Ymir would format never comes down; this console's goes up in its place"
for bad in short noheader; do
  case $bad in
    short) head -c 16384 "$BUP" > "$T/bad.bin" ;;                     # the wrong size
    noheader) mk saturn "$T/bad.bin" 2 nohdr; printf 'BackUpRam Formal' | dd of="$T/bad.bin" conv=notrunc 2>/dev/null ;;
  esac
  sleep 1.1; other_console "$T/bad.bin"
  syncnow
  [[ "$(md5 "$BUP")" == "$saved" ]] || fail "$bad: a card Ymir would format was written"
  grep -q "is no card Ymir-like can use, so it isn't written" "$T/daemon.log" || fail "$bad: no word on the refusal"
  [[ "$(card)" == *" $saved" ]] || fail "$bad: this console's card didn't go back up: $(card)"
done
sleep 1.1; other_console "$T/bad.bin"
r=$(curl -s -X POST "$API/api/memcards/restore" -d '{"slot":1}')
[[ "$r" == *"isn't written"* && "$(md5 "$BUP")" == "$saved" ]] || fail "a restore wrote a card Ymir would format: $r"
syncnow
[[ "$(card)" == *" $saved" ]] || fail "this console's card didn't go back up after the refused restore: $(card)"
# A broken card here doesn't go up either: it counts as blank, and RomM's comes back.
sleep 1.1; head -c 1000 /dev/urandom > "$BUP"
syncnow
[[ "$(card)" == *" $saved" && "$(md5 "$BUP")" == "$saved" ]] || fail "a card Ymir would format went up, or RomM's didn't come back: $(card)"

echo "6. an interleaved dump (64 KB, 0xFF in the even bytes) comes down as it is: Ymir takes it,"
echo "   over a broken card here written after it"
mk saturn2 "$T/wide.bin" 5 wide
other_console "$T/wide.bin"
sleep 2.1; head -c 32768 /dev/urandom > "$BUP"
syncnow
[[ "$(md5 "$BUP")" == "$(md5 "$T/wide.bin")" ]] || fail "an interleaved card didn't come down"
syncnow
[[ "$(md5 "$BUP")" == "$(md5 "$T/wide.bin")" ]] || fail "it kept moving"

echo "7. YmirStation-like: a game's own backup memory goes up and comes down under its disc's product number"
kill "$DAEMON"; wait "$DAEMON" 2>/dev/null || true
S="$T/YmirStation"
mkdir -p "$S/games/Saga (USA)" "$S/saves/backup" "$S/bios"
python3 "$ROOT/tests/make_disc.py" saturn "$S/games/Nights (USA).iso" MK-81020
python3 "$ROOT/tests/make_disc.py" saturn "$S/games/Saga (USA)/Saga (USA) (Disc 2).iso" T-4502G
python3 "$ROOT/tests/make_disc.py" saturn "$S/games/Saga (USA)/Saga (USA) (Disc 1).iso" "T-4501G/1"
mk saturn "$S/saves/backup/MK-81020.bup" 2 nights
mk saturn "$S/saves/backup/MK-81020-cartridge.bup" 1 cart
mk saturn "$S/saves/ymir_internal.bup" 3 shared
mk saturn "$T/saga.bup" 1 saga
curl -sf -X POST "$MOCK/_admin/platform" -d '{"id":97,"slug":"saturn","name":"Saturn"}' >/dev/null
curl -sf -X POST "$MOCK/_admin/rom" -d '{"id":970,"platform_id":97,"name":"Nights","fs_name":"Nights (USA).iso"}' >/dev/null
curl -sf -X POST "$MOCK/_admin/rom" -d '{"id":971,"platform_id":97,"name":"Saga","fs_name":"Saga (USA)","files":[
  {"id":9711,"file_name":"Saga (USA) (Disc 1).iso","content":"one"},{"id":9712,"file_name":"Saga (USA) (Disc 2).iso","content":"two"}]}' >/dev/null
curl -sf -X POST "$MOCK/_admin/save" -d "{\"rom_id\":971,\"slot\":\"autosave\",\"file_name\":\"T-4501G_1.bup\",\"emulator\":\"stationlike\",
  \"content_b64\":\"$(base64 -w0 "$T/saga.bup")\"}" >/dev/null
STATION='{"root": "'"$S"'", "rom_dir": "{root}/games", "bios_dir": "{root}/bios",
          "save_dir": "{root}/saves/backup", "save_exts": ".bup", "disc_id": "saturn",
          "save_stems": "{game_id}", "save_name": "{game_id}{ext}", "state_exts": "",
          "memcards": "{root}/saves/ymir_internal.bup", "memcards_closed": true,
          "platforms": [{"romm": ["saturn"], "dir": "saturn", "cards": {"default": "per_game", "modes": "per_game,shared",
                         "setting": {"file": "{root}/YmirStation.ini", "key": "saturn_bup_shared", "per_game": "0", "shared": "1"}}}]}'
python3 - "$STATION" "$T/catalog.json" "$T/data/config.json" <<'PY'
import json, sys
p = json.loads(sys.argv[1])
json.dump([{"id": "stationlike", "name": "Station-like", "title_ids": ["TEST00003"], "profile": p}], open(sys.argv[2], "w"))
cfg = json.load(open(sys.argv[3]))
cfg["profiles"] = [dict(p, id="stationlike", name="Station-like", enabled=True)]
json.dump(cfg, open(sys.argv[3], "w"))
PY
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_CATALOG="$T/catalog.json" "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
wait_sync 1
syncnow
own=$(curl -sf "$MOCK/_admin/dump" | python3 -c "
import json,sys; print(sorted((s['rom_id'], s['file_name'].split(' [')[0]) for s in json.load(sys.stdin)['saves'] if s['rom_id'] in (970, 971)))")
[[ "$own" == *"(970, 'MK-81020')"* ]] || fail "a game's own backup memory didn't go up under its product number: $own"
[[ "$own" != *cartridge* ]] || fail "a cartridge's memory went up as the game's save: $own"
[[ "$(md5 "$S/saves/backup/T-4501G_1.bup" 2>/dev/null)" == "$(md5 "$T/saga.bup")" ]] \
  || fail "RomM's save didn't land under the first disc's product number: $(ls "$S/saves/backup")"
stcards() { curl -sf "$MOCK/_admin/dump" | python3 -c "
import json,sys; print([(c['name'], c['versions']) for c in json.load(sys.stdin)['cards'] if c['name'] == 'ymir_internal.bup'])"; }
[[ "$(stcards)" == "[]" ]] || fail "the shared memory synced while each game has its own: $(stcards)"
printf 'language=0\nsaturn_bup_shared=1\n' > "$S/YmirStation.ini"
syncnow
[[ "$(stcards)" == "[('ymir_internal.bup', 1)]" ]] || fail "the shared memory didn't go up once YmirStation shares it: $(stcards)"

echo "PASS"
