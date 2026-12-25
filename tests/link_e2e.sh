#!/usr/bin/env bash
# What happens when RomM can't be used (src/romm.c's link state), against
# tests/mock_romm.py:
#   - RomM signs the console out (its token deleted or expired): the calls stop
#     going out, one notification however many syncs fail, the clients are told
#     why, and pairing again keeps what was synced
#   - something else answers at the address (a router's own page): said as that
#   - nothing answers: tried again quietly, then one notification an outage;
#     with no network at all, it says so
#   make host && tests/link_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8894 WEB_PORT=8784
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
count() { status "d['sync']['sync_count'] if not d['sync']['running'] else -1"; }
wait_sync() { for _ in $(seq 1 60); do [[ "$(count)" -ge "$1" ]] && return 0; sleep 0.5; done; fail "sync #$1 did not finish"; }
last() { status "d['sync']['history'][-1].get('$1', '')"; }
state() { status "d.get('server_state', 'ok')"; }
told() { grep -A1 "^\[NOTIFY\]" "$T/daemon.log" | grep -c "$1" || true; }   # notifications saying that, on either line
asked() { grep -c "\"GET $1" "$T/mock.log" || true; }   # how many times RomM was asked for a path
play() { # a game starts, then closes: a sync each, neither asked for by the user
  local n; n=$(count)
  echo "PPSA00000" > "$T/data/foreground"; wait_sync $((n + 1))
  rm "$T/data/foreground"; wait_sync $((n + 2))
}
records() { python3 -c "import json,sys; print(len(json.load(open('$T/data/state.json')).get('saves', {})))"; }

RA="$T/RetroArch"; mkdir -p "$RA/roms/snes" "$RA/saves/Snes9x" "$T/data" "$T/homebrew"
printf 'savefile_directory = ":/saves"\nsort_savefiles_enable = "true"\n' > "$RA/retroarch.cfg"
cat > "$T/data/config.json" <<EOF
{"web_port": $WEB_PORT, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$RA",
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves","state_dir":"{root}/states",
   "bios_dir":"{root}/system","save_exts":".srm","state_exts":".state*","retroarch_cfg":"{root}/retroarch.cfg",
   "platforms":[{"romm":["snes"],"dir":"snes","emulator":"snes9x","core_name":"Snes9x"}]}]}
EOF
echo "ROM" > "$RA/roms/snes/Chrono Trigger (USA).sfc"
echo "local-save-v1" > "$RA/saves/Snes9x/Chrono Trigger (USA).srm"
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_APP_INSTALLED=1 ROMM_SYNC_RETRY_SEC=1 ROMM_SYNC_LOOK_SEC=2 \
  "$ROOT/build/host/romm-sync" >"$T/daemon.log" 2>&1 &
for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
sleep 7   # let the (unpaired, skipped) startup sync pass, and the watch for games begin
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
for _ in $(seq 1 20); do [[ "$(status "d['paired']")" == True ]] && break; sleep 0.5; done
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
wait_sync 1
[[ "$(last uploaded)" == 1 && "$(state)" == ok ]] || fail "the first sync: $(last uploaded) up, $(last error), $(state)"
kept=$(records); [[ "$kept" -ge 1 ]] || fail "nothing recorded as synced"

echo "1. RomM signs the console out: one notification, and RomM isn't asked over and over"
admin sign_out
play
[[ "$(state)" == signed_out ]] || fail "the state after RomM turned the token away: $(state)"
[[ "$(status "d['server_trouble']")" == "RomM signed this console out. Pair it again" ]] || fail "what the clients are told: $(status "d.get('server_trouble')")"
[[ "$(last error)" == "RomM signed this console out. Pair it again" ]] || fail "the sync's error: $(last error)"
[[ "$(told "signed this console out")" == 1 ]] || fail "two failed syncs must make one notification: $(grep NOTIFY "$T/daemon.log")"
grep -A1 "signed this console out" "$T/daemon.log" | grep -q "^Pair it again in Settings$" || fail "the notification must say what to do"
before=$(asked /api/platforms)
for _ in 1 2 3 4 5; do
  code=$(curl -s -o "$T/out" -w '%{http_code}' "$API/api/platforms")
  [[ "$code" == 502 ]] && grep -q "signed this console out" "$T/out" || fail "the library while signed out: HTTP $code $(cat "$T/out")"
done
games=$(asked /api/roms)
curl -s -o "$T/out" "$API/api/roms?platform_id=1" || true
grep -q "signed this console out" "$T/out" || fail "a platform's games while signed out: $(cat "$T/out")"
play
[[ "$(asked /api/platforms)" == "$before" && "$(asked /api/roms)" == "$games" ]] \
  || fail "RomM was asked again while signed out: platforms $before -> $(asked /api/platforms), games $games -> $(asked /api/roms)"
[[ "$(told "signed this console out")" == 1 ]] || fail "more failed syncs must stay quiet: $(told "signed this console out") notifications"
n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))
[[ "$(told "signed this console out")" == 2 ]] || fail "a sync the user asked for must say how it went"

echo "2. pairing again: what was synced is kept, and it syncs"
n=$(count)
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
wait_sync $((n + 1))
[[ "$(last reason)" == paired && -z "$(last error)" && "$(state)" == ok ]] || fail "the sync after pairing again: $(last reason), $(last error), $(state)"
grep -q "paired again with the same RomM" "$T/daemon.log" || fail "pairing again with the same server wasn't taken as that"
[[ "$(records)" == "$kept" && "$(last uploaded)" == 0 && "$(last conflicts)" == 0 ]] \
  || fail "pairing again lost what was synced: $(records) records, $(last uploaded) up, $(last conflicts) conflicts"
echo "local-save-v2" > "$RA/saves/Snes9x/Chrono Trigger (USA).srm"
n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))
[[ "$(last uploaded)" == 1 && "$(last conflicts)" == 0 ]] || fail "a save changed since must go up: $(last uploaded) up, $(last conflicts) conflicts"
post /api/pair/cancel >/dev/null
[[ "$(status "d['paired']") $(status "d['pairing']['status']")" == "True idle" ]] || fail "cancelling a pairing must leave the one in place"

echo "3. something else answers at the address: said as that, once"
admin stranger
play
[[ "$(state)" == not_romm ]] || fail "the state with a stranger at the address: $(state)"
[[ "$(told "answers, but not as RomM")" == 1 ]] || fail "one notification for it: $(grep -A1 NOTIFY "$T/daemon.log" | tail -6)"
play
[[ "$(told "answers, but not as RomM")" == 1 ]] || fail "more failed syncs must stay quiet"
admin stranger '{"on":false}'
for _ in $(seq 1 20); do [[ "$(state)" == ok ]] && break; sleep 0.5; done   # the status asks it to look again
[[ "$(state)" == ok ]] || fail "RomM back at the address wasn't noticed: $(state)"
n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))
[[ -z "$(last error)" ]] || fail "a sync once RomM is back: $(last error)"
admin sign_out; play
[[ "$(told "signed this console out")" == 3 ]] || fail "a new outage must be told again"
[[ "$(told "couldn't sync")" == 1 ]] || fail "being signed out must be said as that, and nothing else: $(grep -A1 NOTIFY "$T/daemon.log" | tail -8)"
admin sign_out '{"on":false}'
for _ in $(seq 1 20); do [[ "$(state)" == ok ]] && break; sleep 0.5; done
[[ "$(state)" == ok ]] || fail "RomM taking the token again wasn't noticed: $(state)"
n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))

echo "4. nothing answers: tried again quietly, then one notification; no network says so"
touch "$T/data/no_network"
was=$(told "couldn't sync")
admin offline '{"seconds":30}'
sleep 0.5
n=$(count)
echo "PPSA00000" > "$T/data/foreground"; wait_sync $((n + 1))
[[ "$(told "couldn't sync")" == "$was" ]] || fail "a sync that's still being tried again must stay quiet"
wait_sync $((n + 4))   # tried again after 1, 2 and 4 s
[[ "$(state)" == offline ]] || fail "the state with no network: $(state)"
[[ "$(told "couldn't sync")" == $((was + 1)) ]] || fail "giving up must make one notification: $(told "couldn't sync") from $was"
grep -A1 "couldn't sync" "$T/daemon.log" | grep -q "^This console isn't connected to a network$" || fail "no network must be said as that: $(grep -A1 NOTIFY "$T/daemon.log" | tail -4)"
rm "$T/data/no_network"
[[ "$(state)" == no_answer ]] || fail "the state with a network and no RomM: $(state)"
rm "$T/data/foreground"; wait_sync $((n + 8))
[[ "$(told "couldn't sync")" == $((was + 1)) ]] || fail "the same outage must not be told twice: $(told "couldn't sync") from $was"
for _ in $(seq 1 90); do [[ "$(state)" == ok ]] && break; sleep 0.5; done
[[ "$(state)" == ok ]] || fail "RomM answering again wasn't noticed: $(state)"
n=$(count); post /api/sync >/dev/null; wait_sync $((n + 1))
[[ -z "$(last error)" ]] || fail "a sync once RomM answers again: $(last error)"

echo "5. RomM answers with a 500 once: tried again quietly, nobody's told, the next one works"
was=$(told "couldn't sync")
admin fault '{"mode":"platforms_error","n":1}'
n=$(count)
echo "PPSA00000" > "$T/data/foreground"; wait_sync $((n + 1))
[[ "$(last error)" == *"HTTP 500"* ]] || fail "the first one must have hit the 500: $(last error)"
wait_sync $((n + 2))   # tried again after 1 s
[[ -z "$(last error)" ]] || fail "the one tried again: $(last error)"
[[ "$(told "couldn't sync")" == "$was" ]] || fail "one 500 must not be a notification"
rm "$T/data/foreground"

echo "OK"
