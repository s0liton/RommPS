#!/usr/bin/env bash
# RetroArch's Dolphin core playing Porpoise's GameCube and Wii saves through a
# mount (profiles.c mount_main_saves, library.c update_mounts).
#   - the mount goes on app0's view AND the real folder: the core reads
#     /data/homebrew/<title>/savefiles straight, past app0, which the PS5
#     taught us the hard way (an account got someone else's Animal Crossing)
#   - what RetroArch saved in its own folder before that moves to Porpoise's
#     first: only there, it moves; the same file, it goes; different, the newer
#     stays and the other is backed up. Wii system titles stay put.
#   - nothing moves while RetroArch is open
#   make host && tests/dolphin_mount_e2e.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
WEB_PORT=8787
API="http://127.0.0.1:${WEB_PORT}"
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT

fail() { echo "FAIL: $*"; echo "--- daemon log"; tail -60 "$T/daemon.log"; exit 1; }

MB="$T/mountable"; RA="$MB/PPSA99169"; P="$T/porpoise"
RAGC="$RA/savefiles/dolphin-emu/User/GC/USA/Card A"; RAWII="$RA/savefiles/dolphin-emu/User/Wii/title"
PGC="$P/saves/User/GC/USA/Card A"; PWII="$P/saves/User/Wii/title"
mkdir -p "$RA/config" "$RA/content" "$RA/sce_sys" "$RAGC" "$RAWII/00010000/534a4245/data" "$RAWII/00010002/48414241/data" \
  "$P/games" "$PGC" "$PWII" "$T/data" "$T/homebrew"
echo 'savefile_directory = ":/savefiles"' > "$RA/config/retroarch.cfg"

# Porpoise's, older; RetroArch's own, newer, the same, and one only it has.
echo "porpoise-old" > "$PGC/01-GAFE-DobutsunomoriP_F_SAVE.gci"; touch -d '2026-10-01' "$PGC/01-GAFE-DobutsunomoriP_F_SAVE.gci"
echo "ra-newer" > "$RAGC/01-GAFE-DobutsunomoriP_F_SAVE.gci"; touch -d '2026-11-01' "$RAGC/01-GAFE-DobutsunomoriP_F_SAVE.gci"
echo "same" > "$PGC/01-GZLE-gczelda.gci"; echo "same" > "$RAGC/01-GZLE-gczelda.gci"
echo "ra-only" > "$RAGC/01-GMSE-mario.gci"
echo "ra-wii" > "$RAWII/00010000/534a4245/data/banner.bin"
echo "system" > "$RAWII/00010002/48414241/data/sys.bin"   # a system title: never moved
: > "$T/data/alive"                                         # nothing's running

python3 - "$WEB_PORT" "$P" "$RA" > "$T/data/config.json" <<'PY'
import json, sys
port, p, ra = int(sys.argv[1]), sys.argv[2], sys.argv[3]
porpoise = {"id": "porpoise", "name": "Porpoise", "enabled": True, "root": p, "rom_dir": "{root}/games",
            "save_dir": "{root}/saves/User",
            "platforms": [{"romm": ["ngc", "gamecube"], "dir": "gamecube", "emulator": "dolphin", "save_layout": "gci",
                           "bundle_dirs": "{root}/saves/User/GC"},
                          {"romm": ["wii"], "dir": "wii", "emulator": "dolphin", "save_layout": "wii",
                           "bundle_dirs": "{root}/saves/User/Wii"}]}
retroarch = {"id": "retroarch", "name": "RetroArch", "enabled": True, "root": ra,
             "retroarch_cfg": "{root}/config/retroarch.cfg", "rom_dir": "{root}/content/{platform}",
             "save_dir": "{root}/savefiles", "bios_dir": "{root}/system", "extra": ["ngc", "wii"],
             "platforms": [{"romm": ["ngc", "gamecube"], "dir": "gamecube", "emulator": "dolphin", "core_name": "Dolphin",
                            "save_layout": "gci"},
                           {"romm": ["wii"], "dir": "wii", "emulator": "dolphin", "core_name": "Dolphin", "save_layout": "wii"}]}
print(json.dumps({"web_port": port, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": True,
                  "profiles": [porpoise, retroarch]}))
PY
echo '[]' > "$T/catalog.json"

start() {
  ROMM_SYNC_DATA="$T/data" ROMM_SYNC_HOMEBREW="$T/homebrew" ROMM_SYNC_MOUNTS="$MB" ROMM_SYNC_APP_DIRS="$T/none" \
    ROMM_SYNC_FS_ROOTS="$T" ROMM_SYNC_CATALOG="$T/catalog.json" "$ROOT/build/host/romm-sync" >>"$T/daemon.log" 2>&1 &
  DAEMON=$!
  for _ in $(seq 1 40); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
}
mounts_have() { for _ in $(seq 1 40); do grep -qxF "$1" "$T/data/mounts.txt" 2>/dev/null && return 0; sleep 0.25; done; return 1; }

echo "1. RetroArch's Dolphin saves get Porpoise's, on app0's view and on the real folder"
start
for sys in GC Wii; do
  mounts_have "PPSA99169|$P/saves/User/$sys|app0/savefiles/dolphin-emu/User/$sys" ||
    fail "no app0 mount for $sys: $(cat "$T/data/mounts.txt" 2>/dev/null)"
  mounts_have "PPSA99169|$P/saves/User/$sys|$RA/savefiles/dolphin-emu/User/$sys" ||
    fail "no real-folder mount for $sys: $(cat "$T/data/mounts.txt" 2>/dev/null)"
done

echo "2. what RetroArch kept on its own moved to Porpoise's first"
[[ "$(cat "$PGC/01-GAFE-DobutsunomoriP_F_SAVE.gci")" == "ra-newer" ]] || fail "the newer save (RetroArch's) must win"
old=$(find "$T/data/backups" -path '*dolphin-gci-*' -name '01-GAFE-DobutsunomoriP_F_SAVE.gci' | head -1)
[[ -n "$old" && "$(cat "$old")" == "porpoise-old" ]] || fail "the older save must be backed up, not lost: $(find "$T/data/backups" 2>/dev/null)"
[[ "$(cat "$PGC/01-GMSE-mario.gci")" == "ra-only" ]] || fail "a save only RetroArch had must move to Porpoise's"
[[ "$(cat "$PGC/01-GZLE-gczelda.gci")" == "same" && ! -e "$RAGC/01-GZLE-gczelda.gci" ]] || fail "the same save twice: RetroArch's copy must go"
[[ -z "$(ls -A "$RAGC")" ]] || fail "RetroArch's card folder must be empty: $(ls "$RAGC")"
[[ "$(cat "$PWII/00010000/534a4245/data/banner.bin" 2>/dev/null)" == "ra-wii" ]] || fail "a Wii game's data must move to Porpoise's"
[[ "$(cat "$RAWII/00010002/48414241/data/sys.bin")" == "system" && ! -e "$PWII/00010002" ]] || fail "a Wii system title must stay where it was"

echo "3. nothing moves while RetroArch is open"
kill "$DAEMON"; wait "$DAEMON" 2>/dev/null || true
echo "ra-open" > "$RAGC/01-GZLE-gczelda.gci"; touch -d "+1 hour" "$RAGC/01-GZLE-gczelda.gci"
echo PPSA99169 > "$T/data/alive"
start
mounts_have "PPSA99169|$P/saves/User/GC|$RA/savefiles/dolphin-emu/User/GC" || fail "the mounts must still be asked for"
sleep 1
[[ "$(cat "$RAGC/01-GZLE-gczelda.gci")" == "ra-open" && "$(cat "$PGC/01-GZLE-gczelda.gci")" == "same" ]] ||
  fail "saves moved while RetroArch ran"

echo "4. with several people, they're the first account's: they wait while someone else's saves are in place"
kill "$DAEMON"; wait "$DAEMON" 2>/dev/null || true
: > "$T/data/alive"
whose() { # the first account, whose saves are in place
  python3 - "$T/data/config.json" "$1" "$2" <<'PY'
import json, sys
c = json.load(open(sys.argv[1]))
c.update(multi_user=True, first_account=sys.argv[2], account=sys.argv[3], account_name=sys.argv[3])
json.dump(c, open(sys.argv[1], "w"))
PY
  mkdir -p "$T/data/users"; printf '%s' "$2" > "$T/data/users/here"
}
whose 1001 1002
start
mounts_have "PPSA99169|$P/saves/User/GC|$RA/savefiles/dolphin-emu/User/GC" || fail "the mounts must still be asked for"
sleep 1
[[ "$(cat "$RAGC/01-GZLE-gczelda.gci")" == "ra-open" ]] || fail "the first account's old saves went to someone else's"
kill "$DAEMON"; wait "$DAEMON" 2>/dev/null || true
whose 1001 1001
start
for _ in $(seq 1 40); do [[ ! -e "$RAGC/01-GZLE-gczelda.gci" ]] && break; sleep 0.25; done
[[ "$(cat "$PGC/01-GZLE-gczelda.gci")" == "ra-open" ]] || fail "with the first account back, its newer save must join its others"

echo "PASS"
