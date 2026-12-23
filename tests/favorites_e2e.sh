#!/usr/bin/env bash
# The favorites (#76), against tests/mock_romm.py: read, changed, made the
# first time, and what's said when the pairing can't change them.
#   make host && tests/favorites_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8892 WEB_PORT=8782
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
admin() { curl -sf -X POST "$MOCK/_admin/$1" -d "${2:-{\}}" >/dev/null; }
status() { curl -sf "$API/api/status" | python3 -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
count() { status "d['sync']['sync_count'] if not d['sync']['running'] else -1"; }
wait_sync() { for _ in $(seq 1 60); do [[ "$(count)" -ge "$1" ]] && return 0; sleep 0.5; done; fail "sync #$1 did not finish"; }
last() { status "d['sync']['history'][-1].get('$1', '')"; }

favs() { curl -sf "$API/api/favorites" | python3 -c "import json,sys; f=json.load(sys.stdin); print(f['collection'], sorted(f['ids']))"; }
set_fav() { curl -s -o "$T/out" -w '%{http_code}' -X POST "$API/api/favorites" -d "{\"rom_id\":$1,\"on\":$2}"; }
listed() { curl -sf "$API/api/roms?collection_id=$1" | python3 -c "import json,sys; print(sorted(g['id'] for g in json.load(sys.stdin)['items']))"; }

mkdir -p "$T/data" "$T/homebrew"
echo "{\"web_port\": $WEB_PORT, \"sync_interval_min\": 0, \"save_sync\": false}" > "$T/data/config.json"
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" \
  ROMM_SYNC_APP_INSTALLED=1 "$ROOT/build/host/romm-sync" >"$T/daemon.log" 2>&1 &
for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
post /api/pair/start "{\"server_url\":\"$MOCK\"}" >/dev/null
for _ in $(seq 1 20); do [[ "$(status "d['paired']")" == True ]] && break; sleep 0.5; done

echo "1. the user's own, whatever else RomM lists"
[[ "$(favs)" == "7 [11, 12, 20]" && "$(listed 7)" == "[11, 12, 20]" ]] || fail "read: $(favs)"
echo "2. added and taken out, the rest as it was, and its list follows at once"
[[ "$(set_fav 10 true)" == 200 && "$(favs)" == "7 [10, 11, 12, 20]" && "$(listed 7)" == "[10, 11, 12, 20]" ]] || fail "added: $(cat "$T/out") $(favs) $(listed 7)"
[[ "$(set_fav 11 false)" == 200 && "$(favs)" == "7 [10, 12, 20]" && "$(listed 7)" == "[10, 12, 20]" ]] || fail "taken out: $(cat "$T/out") $(favs) $(listed 7)"
echo "3. none yet: made with the first one, marked as RomM's favorites"
admin favorites '{"none":true}'
[[ "$(favs)" == " []" && "$(set_fav 10 false)" == 200 ]] || fail "none: $(favs)"
[[ "$(set_fav 20 true)" == 200 && "$(favs)" == "10 [20]" ]] || fail "the first one: $(cat "$T/out") $(favs)"
curl -sf "$MOCK/api/collections" -H "Authorization: Bearer rmm_$(printf 'a%.0s' {1..64})" | grep -q '"is_favorite": *true' || fail "not marked as the favorites"
echo "4. a pairing that can't change them says what to do"
admin favorites '{"read_only":true}'
[[ "$(set_fav 12 true)" == 403 ]] && grep -q "Pair again in Settings, Server connection" "$T/out" || fail "refused: $(cat "$T/out")"
[[ "$(favs)" == "10 [20]" && "$(set_fav 0 true)" == 400 ]] || fail "after a refusal: $(favs)"
echo OK
