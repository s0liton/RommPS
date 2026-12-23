#!/usr/bin/env bash
# A console paired before accounts were known: whose are the saves here? And
# accounts that play with the RomM user of another, or of nobody (src/users.c).
#   make host && tests/users_ask_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8895 WEB_PORT=8785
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
fresh() { # a console with Ana's save on it, and its three accounts
  rm -rf "$T/data" "$T/RetroArch"
  mkdir -p "$T/data" "$T/homebrew" "$T/RetroArch/roms/snes" "$(dirname "$SAVE")"
  echo ROM > "$T/RetroArch/roms/snes/Chrono Trigger (USA).sfc"; echo ana > "$SAVE"
  printf '1cca6f81 Ana\n1cca6f82 Ben\n1cca6f83 Cid\n' > "$T/data/accounts"
  cat > "$T/data/config.json" <<JSON
{"web_port": $WEB_PORT, "exit_delay_sec": 1, "sync_interval_min": 0, "profiles_custom": true,
 "profiles": [{"id":"retroarch","name":"RetroArch","enabled":true,"root":"$T/RetroArch",
   "rom_dir":"{root}/roms/{platform}","save_dir":"{root}/saves/Snes9x","save_exts":".srm",
   "platforms":[{"romm":["snes"],"dir":"snes","emulator":"snes9x"}]}]}
JSON
}
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
until_ok "no mock" curl -sf "$MOCK/api/heartbeat" -o /dev/null

echo "1. paired before accounts were known, with several here: nothing moves until somebody says whose the saves are"
fresh; start; pair; stop
grep -q '"account"' "$T/data/config.json" && fail "an account without anyone signed in"
account "1cca6f82 Ben"; start; seen 1cca6f82
is "['ask']" True || fail "somebody must be asked"
sleep 5; has ana && [[ ! -e "$T/data/users" ]] || fail "moved without knowing whose they are"
[[ "$(code /api/users/owner '{"account":"1cca6f99"}')" == 409 ]] || fail "nobody here"
[[ "$(code /api/users/link '{"account":"1cca6f82","with":""}')" == 409 ]] || fail "linked before it's known whose the saves are"
post /api/users/owner '{"account":"1cca6f81"}' >/dev/null
until_ok "Ben's turn didn't come" is "['account']" Ben
[[ ! -e "$SAVE" && "$(status "d['paired']")" == False ]] || fail "Ben has what's Ana's"
is "['ask']" False || fail "asked again"
[[ "$(code /api/users/owner '{"account":"1cca6f82"}')" == 409 ]] || fail "they're Ana's already"
echo ben > "$SAVE"
account "1cca6f81 Ana"
until_ok "Ana's turn didn't come" is "['account']" Ana
has ana || fail "Ana's save"
[[ "$(status "d['username']")" == tester ]] || fail "Ana's pairing"

echo "2. Ben picks Ana's RomM user: her saves are his too, and his own wait for him"
post /api/users/link '{"account":"1cca6f82","with":"1cca6f81"}' >/dev/null
[[ "$(code /api/users/link '{"account":"1cca6f83","with":"1cca6f82"}')" == 409 ]] || fail "Ben has no RomM user of his own to share"
[[ "$(code /api/users/link '{"account":"1cca6f81","with":"1cca6f82"}')" == 409 ]] || fail "Ana is linked"
account "1cca6f82 Ben"; seen 1cca6f82; sleep 5
is "['account']" Ana && has ana || fail "Ben must play with Ana's: $(status "d['users']")"
stop; start; seen 1cca6f82; sleep 5
is "['account']" Ana && has ana || fail "forgotten at a restart"
account "1cca6f83 Cid"
until_ok "Cid's turn didn't come" is "['account']" Cid
[[ ! -e "$SAVE" ]] || fail "Cid has somebody's save"
account "1cca6f82 Ben"
until_ok "Ben must have Ana's" is "['account']" Ana
has ana || fail "Ben's save is Ana's"
post /api/users/link '{"account":"1cca6f82","with":""}' >/dev/null
until_ok "Ben has his own again" is "['account']" Ben
has ben || fail "his own save: $(cat "$SAVE")"
stop

echo "3. one account, paired before accounts were known: it's theirs, and nobody is asked"
fresh; echo "1cca6f81 Ana" > "$T/data/accounts"; start; pair
account "1cca6f81 Ana"
until_ok "Ana isn't known" eval 'tr -d " \t" < "$T/data/config.json" | grep -q "\"account\":\"1cca6f81\""'
is "['ask']" False && is "['on']" False && has ana || fail "one account changes nothing: $(status "d['users']")"
echo "PASS"
