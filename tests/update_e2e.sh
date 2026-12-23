#!/usr/bin/env bash
# The app replacing itself (src/update.c, src/appswap.c) and its release notes
# (src/notes.c), as on a PS5, with tests/mock_romm.py for GitHub.
#   make host && tests/update_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
MOCK_PORT=8892 WEB_PORT=8782
API="http://127.0.0.1:${WEB_PORT}" MOCK="http://127.0.0.1:${MOCK_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -40 "$T/daemon.log"; exit 1; }
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
get() { curl -sf "$API$1" | python3 -c "import json,sys; d=json.load(sys.stdin); print($2)"; }
upd() { get /api/update "d['$1']"; }
REL="$T/release" SIGN="$ROOT/build/host/release-sign" APP="$T/homebrew/PPSA76677" HEN="$T/etaHEN/payloads"
mkdir -p "$REL" "$APP/sce_sys" "$APP/assets/rommps" "$APP/hui" "$HEN" "$T/data"
echo old > "$APP/eboot.bin"; echo '{}' > "$APP/sce_sys/param.json"; echo old > "$APP/assets/rommps/romm-sync.elf"
echo mine > "$APP/hui/rommps-look.txt"; echo old > "$HEN/romm-sync.elf"
echo "{\"web_port\": $WEB_PORT, \"sync_interval_min\": 0}" > "$T/data/config.json"

PID=""
start() {
  env ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_APP_DIRS="$T/none" ROMM_SYNC_FS_ROOTS="$T" ROMM_SYNC_AUTOSTART="$HEN" \
    ROMM_SYNC_APP_INSTALLED=1 ROMM_SYNC_SELF_UPDATE=0 ROMM_SYNC_APP_DIR="$APP" ROMM_SYNC_UPDATE_URL="$MOCK/_github/assets/release.json" \
    ROMM_SYNC_NOTES_URL="$MOCK/_github/assets/releases.json" "$@" "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
  PID=$!
  for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && return 0; sleep 0.25; done
  fail "it didn't start"
}
stop() { kill "$PID"; wait "$PID" 2>/dev/null || true; }
# A release of 9.9.9; $1 says what's wrong with it: tamper, wrongkey, payload
# (signed, but the manifest is another file's), noeboot, oldservice, unsigned or nothing.
publish() {
  rm -rf "$REL"/PPSA* "$REL"/*manifest*; local z="$T/z/PPSA76677"; rm -rf "$T/z"; mkdir -p "$z/sce_sys" "$z/assets/rommps" "$z/shaders/glsl"
  printf '\x7fELF new service\nROMM_SYNC_VERSION=%s\n' "$([[ $1 == oldservice ]] && echo 9.9.8 || echo 9.9.9)" > "$z/assets/rommps/romm-sync.elf"
  [[ $1 == noeboot ]] || echo new > "$z/eboot.bin"
  echo '{"new":1}' > "$z/sce_sys/param.json"; echo new > "$z/shaders/glsl/a.spv"
  (cd "$T/z" && python3 -m zipfile -c "$REL/PPSA76677.zip" PPSA76677)
  local of=PPSA76677.zip key; [[ $1 == payload ]] && { cp "$REL/PPSA76677.zip" "$REL/romm-sync.elf"; of=romm-sync.elf; }
  "$SIGN" manifest v9.9.9 "$REL/$of" > "$REL/manifest-app.json"
  key="$(cat "$ROOT/tests/update-test.key")"; [[ $1 == wrongkey ]] && key="$("$SIGN" keygen | sed -n 's/^secret: //p')"
  RELEASE_SIGNING_KEY="$key" "$SIGN" sign "$REL/manifest-app.json" > "$REL/manifest-app.sig" 2>/dev/null
  [[ $1 == tamper ]] && printf x >> "$REL/PPSA76677.zip"
  python3 - "$REL" "$MOCK/_github/assets" "$1" <<'PY'
import json, sys
d, base, how = sys.argv[1:4]
names = ["PPSA76677.zip"] + ([] if how == "unsigned" else ["manifest-app.json", "manifest-app.sig"])
json.dump({"tag_name": "v9.9.9", "body": "Notes", "html_url": "", "assets": [{"name": n, "browser_download_url": base + "/" + n} for n in names]},
          open(d + "/release.json", "w"))
PY
  check
}
check() {
  for _ in $(seq 1 40); do post /api/update/check >/dev/null && break; sleep 0.25; done
  for _ in $(seq 1 40); do [[ "$(upd state)" == checking ]] || break; sleep 0.25; done
  [[ "$(upd latest)" == 9.9.9 ]] || fail "9.9.9 not found: $(upd error)"
}
settled() { local s; for _ in $(seq 1 80); do s="$(upd state)"; case "$s" in error) upd error; return ;; restarting) echo "$s"; return ;; esac; sleep 0.25; done; echo "timeout: $s"; }
untouched() { [[ "$(cat "$APP/eboot.bin" "$HEN/romm-sync.elf")" == $'old\nold' && ! -e "$T/data/launched.elf" && ! -e "$T/data/app-update" ]] || fail "$1 touched the app"; }

python3 - "$REL" <<'PY'
import json, sys
json.dump([{"tag_name": "v1.4.4", "published_at": "2026-11-23T10:00:00Z", "body": "Fourth"},
           {"tag_name": "v1.4.5", "published_at": "2026-12-03T10:00:00Z", "body": "### Fixed\n- Fifth"},
           {"tag_name": "dev-build", "prerelease": True, "body": "no"},
           {"tag_name": "v9.9.9", "draft": True, "body": "no"}], open(sys.argv[1] + "/releases.json", "w"))
PY
MOCK_RELEASE_DIR="$REL" python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MOCK/api/heartbeat" >/dev/null && break; sleep 0.25; done
start

echo "1. only a signed release of the app, whole, goes in"
while read -r how want; do
  publish "$how"; post /api/update/install >/dev/null; r="$(settled)"
  [[ "$r" == *"$want"* ]] || fail "$how: $r"; untouched "$how"
done <<'E2'
tamper the download is incomplete
wrongkey signature doesn't match
payload manifest is for romm-sync.elf
noeboot has no eboot.bin
oldservice background service is 9.9.8
E2
publish unsigned
[[ "$(upd self_update)" == False && "$(upd available)" == True ]] || fail "an unsigned one is the store's to install"
curl -s -X POST "$API/api/update/install" | grep -q "isn't signed" || fail "an unsigned one was taken"; untouched unsigned

echo "2. it goes in, with the app closed and opened again, and what's the app's own stays"
echo PPSA76677 > "$T/data/foreground"; publish ok
[[ "$(upd self_update)" == True && "$(upd app)" == True ]] || fail "it can be installed from here"
post /api/update/install >/dev/null; r="$(settled)"; [[ "$r" == restarting ]] || fail "good update: $r"
for _ in $(seq 1 40); do [[ -e "$T/data/launched.elf" ]] && break; sleep 0.25; done
installed() {
  (cd "$T/z/PPSA76677" && find . -type f) | while read -r f; do cmp -s "$T/z/PPSA76677/$f" "$APP/$f" || echo "$f"; done | grep . && return 1
  [[ "$(cat "$APP/hui/rommps-look.txt")" == mine && -z "$(find "$APP" -name '*.rommps-*')" && ! -e "$T/data/app-update" ]]
}
installed || fail "the app isn't the new one: $(find "$APP" -type f)"
cmp -s "$HEN/romm-sync.elf" "$APP/assets/rommps/romm-sync.elf" && cmp -s "$T/data/launched.elf" "$APP/assets/rommps/romm-sync.elf" || fail "its service isn't the one running"
[[ -e "$T/data/app_shown" && ! -e "$T/data/foreground" ]] || fail "the app wasn't opened again"
stop

echo "3. by itself, once it's chosen, and only while the app is closed"
rm -f "$T/data/launched.elf" "$T/data/app_shown"; echo old > "$APP/eboot.bin"; echo PPSA76677 > "$T/data/foreground"
start; post /api/config '{"update_install":true}' >/dev/null; check; sleep 5
[[ "$(cat "$APP/eboot.bin")" == old && "$(upd state)" == idle ]] || fail "with the app open: $(upd state)"
echo PPSA11111 > "$T/data/foreground"; sleep 4 # nor while anything else is open, one of our games or not
[[ "$(cat "$APP/eboot.bin")" == old && "$(upd state)" == idle ]] || fail "with something open: $(upd state)"
rm "$T/data/foreground"
for _ in $(seq 1 60); do [[ -e "$T/data/launched.elf" ]] && break; sleep 0.25; done
[[ -e "$T/data/launched.elf" ]] && installed || fail "it didn't install by itself: $(upd state) $(upd error)"
[[ ! -e "$T/data/app_shown" ]] || fail "the app was opened, and nobody had it open"
stop

echo "4. a power cut halfway is made up for"
mkdir -p "$T/data/app-update/PPSA76677/sce_sys"; echo newer > "$T/data/app-update/PPSA76677/eboot.bin"; echo beside > "$APP/sce_sys/param.json.rommps-new"
printf '%s\n10.0.0\neboot.bin\nsce_sys/param.json\nshaders/glsl/a.spv\n' "$APP" > "$T/data/app-update/ready"
start
[[ "$(cat "$APP/eboot.bin" "$APP/sce_sys/param.json" "$APP/shaders/glsl/a.spv")" == $'newer\nbeside\nnew' && ! -e "$T/data/app-update" ]] || fail "the swap wasn't finished"
stop
# The app was updated some other way in between: the old leftovers go, and nothing is mixed in.
mkdir -p "$T/data/app-update/PPSA76677"; echo stale > "$T/data/app-update/PPSA76677/eboot.bin"; echo stale > "$APP/sce_sys/param.json.rommps-new"
printf '%s\n9.9.8\neboot.bin\nsce_sys/param.json\n' "$APP" > "$T/data/app-update/ready"
start
[[ "$(cat "$APP/eboot.bin" "$APP/sce_sys/param.json")" == $'newer\nbeside' && ! -e "$T/data/app-update" && -z "$(find "$APP" -name '*.rommps-*')" ]] || fail "an older update went over a newer app"

echo "5. release notes: every release's, drafts and dev builds aside; none are news on a new console"
get /api/notes "d['fresh']" | grep -q False || fail "news on a new console"
for _ in $(seq 1 40); do [[ "$(get /api/notes "d['loading']")" == False ]] && break; sleep 0.25; done
[[ "$(get /api/notes "[(r['version'],r['date']) for r in d['releases'] if r['version'] < '1.4.6']")" == "[('1.4.5', '2026-12-03'), ('1.4.4', '2026-11-23')]" ]] || fail "the list: $(curl -s "$API/api/notes")"
stop

echo "6. this version's come up once after an update, without GitHub too"
printf '### Added\n- News\n' > "$T/notes.md"; echo 1.0.0 > "$T/data/notes-seen"; rm "$T/data/notes.json"
start ROMM_SYNC_NOTES_FILE="$T/notes.md" ROMM_SYNC_NOTES_URL="http://127.0.0.1:1/"
[[ "$(get /api/status "d['notes_fresh']")" == True && "$(get /api/notes "d['releases'][0]['notes'].splitlines()[1]")" == "- News" ]] || fail "not shown: $(curl -s "$API/api/notes")"
post /api/notes/seen >/dev/null; [[ "$(get /api/status "d['notes_fresh']")" == False ]] || fail "still news"
stop; start ROMM_SYNC_NOTES_FILE="$T/notes.md"; [[ "$(get /api/status "d['notes_fresh']")" == False ]] || fail "news again after a restart"
stop

echo "7. a Steam Deck's AppImage, by its versioned name"
IMG="$T/Applications/RommDeck.AppImage"; mkdir -p "$T/Applications"; echo old > "$IMG"
N=RommDeck-9.9.9-x86_64.AppImage; printf '\x7fELF new image' > "$REL/$N"
"$SIGN" manifest v9.9.9 "$REL/$N" > "$REL/manifest-app.json"
RELEASE_SIGNING_KEY="$(cat "$ROOT/tests/update-test.key")" "$SIGN" sign "$REL/manifest-app.json" > "$REL/manifest-app.sig" 2>/dev/null
sed -i "s/PPSA76677.zip/$N/g" "$REL/release.json"; grep -q manifest-app.sig "$REL/release.json" || fail "the release lists no manifest"
rm -f "$T/data/launched.elf"; start ROMM_SYNC_APP_DIR="$IMG"; post /api/config '{"update_install":false}' >/dev/null; check
post /api/update/install >/dev/null
for _ in $(seq 1 60); do [[ "$(upd state)" =~ ^(pending|error)$ ]] && break; sleep 0.25; done
[[ "$(upd state)" == pending && "$(upd pending)" == 9.9.9 && "$(upd available)" == False ]] || fail "the AppImage: $(curl -s "$API/api/update")"
cmp -s "$REL/$N" "$IMG" && [[ -x "$IMG" && "$(ls -A "$T/Applications")" == RommDeck.AppImage && ! -e "$T/data/launched.elf" ]] || fail "it isn't the new one"
stop; start ROMM_SYNC_APP_DIR="$IMG"; check # the service again, ahead of the app: it knows it's in
[[ "$(upd state)" == pending && "$(upd available)" == False ]] || fail "forgotten after a restart: $(curl -s "$API/api/update")"
stop; echo another > "$IMG"; start ROMM_SYNC_APP_DIR="$IMG"; check
[[ "$(upd available)" == True ]] || fail "another AppImage was taken for it"
echo OK
