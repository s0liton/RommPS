#!/usr/bin/env bash
# Starting games on a Steam Deck (#75), against tests/mock_romm.py: the command
# the service hands the app for each kind of emulator (a Flatpak, an AppImage,
# EmuDeck's Proton scripts, RetroDECK), and then the app running one.
#   tools/deck-build.sh bash tests/steamdeck_play.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${STEAMDECK_BIN:-$ROOT/build/steamdeck/romm-sync}"
T="$(mktemp -d)"; H="$T/home"
MOCK_PORT=18821 API_PORT=18822
[[ -z "${ROMMDECK_BIN:-}" ]] || API_PORT=8780 # where the app looks
trap 'kill $(jobs -p) 2>/dev/null || true; [[ -n "${KEEP_T:-}" ]] || rm -rf "$T"' EXIT
fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; tail -40 "$T/daemon.log" >&2; exit 1; }
API="http://127.0.0.1:$API_PORT"; MURL="http://127.0.0.1:$MOCK_PORT"
post() { curl -sf -X POST "$API$1" -d "${2:-{\}}"; }
exe() { mkdir -p "$(dirname "$1")"; printf '#!/bin/sh\n%s\n' "${2:-exit 0}" > "$1"; chmod +x "$1"; }

G="$T/Emulation/roms"; RD="$H/retrodeck"; RDV="$H/.var/app/net.retrodeck.retrodeck"; E="$T/Emulation"
mkdir -p "$H/.config/EmuDeck" "$G" "$E/saves" "$E/bios" "$T/data" "$T/proc" "$T/flatpak/app" "$H/Applications"
printf 'emulationPath="%s"\nromsPath="%s"\nsavesPath="%s"\nbiosPath="%s"\ntoolsPath="%s"\n' "$E" "$G" "$E/saves" "$E/bios" "$E/tools" > "$H/.config/EmuDeck/settings.sh"
mkdir -p "$T/flatpak/app/org.DolphinEmu.dolphin-emu" "$H/.var/app/org.DolphinEmu.dolphin-emu/data/dolphin-emu" "$T/flatpak/app/net.retrodeck.retrodeck"
exe "$H/Applications/DuckStation-x64.AppImage"; exe "$H/Applications/pcsx2-v2.3.AppImage"; exe "$H/Applications/pcsx2-v2.4.AppImage"
echo x > "$H/Applications/pcsx2-v9-broken.AppImage" # not a program
exe "$E/tools/launchers/xenia.sh"
RA="$H/.var/app/org.libretro.RetroArch/config/retroarch"; mkdir -p "$RA/cores" "$T/flatpak/app/org.libretro.RetroArch"; touch "$RA/cores/snes9x_libretro.so"
printf 'libretro_directory = "/var/config/retroarch/cores"\n' > "$RA/retroarch.cfg"

game() { mkdir -p "$(dirname "$G/$1")"; echo ROM > "$G/$1"; }
game "gc/Pikmin's (USA).iso"; game "psx/Vib-Ribbon/Vib-Ribbon.cue"; game "psx/Vib-Ribbon/Vib-Ribbon.bin"; game "ps2/Ico.iso"
game "xbox360/roms/Fable II.iso"; game "snes/Terranigma.sfc"
mkdir -p "$RD/roms/psp"; echo ROM > "$RD/roms/psp/Lumines.iso"
prof() { printf '{"id":"%s","name":"%s","enabled":true,"root":"%s","rom_dir":"%s","save_dir":"%s","save_exts":".srm","state_exts":"","platforms":[{"romm":["%s"],"dir":"%s","emulator":"%s"%s}]}' "$@"; }
cat > "$T/data/config.json" <<EOF
{"web_port": $API_PORT, "sync_interval_min": 0, "exit_delay_sec": 1, "profiles_custom": true, "profiles": [
 $(prof dolphin Dolphin "$H/.var/app/org.DolphinEmu.dolphin-emu/data/dolphin-emu" "$G/gc" "$T/s1" ngc gc dolphin ''),
 $(prof duckstation DuckStation "$H/.local/share/duckstation" "$G/psx" "$T/s2" psx psx duckstation ''),
 $(prof pcsx2 PCSX2 "$H/.config/PCSX2" "$G/ps2" "$T/s3" ps2 ps2 pcsx2 ''),
 $(prof ed-xenia Xenia "$G/xbox360" "$G/xbox360/roms" "$T/s4" xbox360 xbox360 xenia ''),
 $(prof rd-ppsspp "PPSSPP (RetroDECK)" "$RDV/config/ppsspp" "$RD/roms/psp" "$T/s5" psp psp ppsspp ''),
 $(prof retroarch-flatpak RetroArch "$RA" "$G/snes" "$T/s6" snes snes snes9x ',"core_name":"Snes9x"' | sed 's|"save_exts"|"retroarch_cfg":"{root}/retroarch.cfg","save_exts"|'),
 $(prof rpcs3 RPCS3 "$H/.config/rpcs3" "$G/ps3" "$T/s7" ps3 ps3 rpcs3 '')]}
EOF
python3 "$ROOT/tests/mock_romm.py" $MOCK_PORT 2>"$T/mock.log" &
for _ in $(seq 1 40); do curl -sf "$MURL/api/heartbeat" >/dev/null && break; sleep 0.25; done
python3 - "$MURL" <<'PY'
import json, sys, urllib.request as u
def post(p, b): u.urlopen(u.Request(sys.argv[1] + "/_admin/" + p, json.dumps(b).encode(), {"Content-Type": "application/json"})).read()
for i, (slug, name) in enumerate((("ngc", "Pikmin's (USA).iso"), ("psx", "Vib-Ribbon"), ("ps2", "Ico.iso"), ("xbox360", "Fable II.iso"),
                                  ("snes", "Terranigma.sfc"), ("psp", "Lumines.iso"))):
    p = 80 + i
    post("platform", {"id": p, "slug": slug, "name": slug})
    post("rom", {"id": p * 10, "platform_id": p, "platform_slug": slug, "platform_fs_slug": slug, "name": name.rsplit(".", 1)[0], "fs_name": name,
                 "fs_name_no_ext": name.rsplit(".", 1)[0], "content": "ROM"})
PY
env HOME="$H" ROMM_SYNC_DATA="$T/data" ROMM_SYNC_PROC="$T/proc" ROMM_SYNC_FLATPAK="$T/flatpak" ROMM_SYNC_NO_NOTIFY=1 \
    ROMM_SYNC_MEDIA="$T/no-media" XDG_DATA_HOME= XDG_CONFIG_HOME= "$BIN" >> "$T/daemon.log" 2>&1 &
for _ in $(seq 1 80); do curl -sf "$API/api/status" >/dev/null && break; sleep 0.25; done
post /api/pair/start "{\"server_url\":\"$MURL\"}" >/dev/null
for _ in $(seq 1 60); do curl -sf "$API/api/status" | grep -q '"paired":true' && break; sleep 0.25; done
post /api/setup/finish '{"conflict_policy":"ask"}' >/dev/null
for _ in $(seq 1 60); do grep -q "sync done" "$T/daemon.log" && break; sleep 0.25; done

run() { # the command for a game, with | between its arguments
    curl -s -X POST "$API/api/launch" -d "{\"rom_id\":$1}" > "$T/post"
    grep -q '"error"' "$T/post" && { cat "$T/post"; return; }
    for _ in $(seq 1 60); do
        curl -sf "$API/api/launch" > "$T/now"
        python3 -c "
import json,sys
d=json.load(open(sys.argv[1]))
if d['state']=='saves': sys.exit(1)
print('|'.join(d['argv']) if d['state']=='ready' else d['state']+': '+d['error'])" "$T/now" && return
        sleep 0.25
    done
    echo "still going: $(cat "$T/now")"
}
is() { local got; got=$(run "$2"); [[ "$got" == "$3" ]] || fail "$1: $got"$'\n'"  wanted $3"; echo "  $1"; }

echo "1. the command for each"
is "a Flatpak, given the games' folder" 800 "flatpak|run|--filesystem=$G/gc|org.DolphinEmu.dolphin-emu|-b|-e|$G/gc/Pikmin's (USA).iso"
is "an AppImage, and the cue sheet of a game in a folder" 810 "$H/Applications/DuckStation-x64.AppImage|-batch|-fullscreen|--|$G/psx/Vib-Ribbon/Vib-Ribbon.cue"
is "the newest of two AppImages that run" 820 "$H/Applications/pcsx2-v2.4.AppImage|-batch|-fullscreen|--|$G/ps2/Ico.iso"
is "EmuDeck's script for a Windows one" 830 "$E/tools/launchers/xenia.sh|Z:$G/xbox360/roms/Fable II.iso"
is "RetroArch's core" 840 "flatpak|run|--filesystem=$G/snes|org.libretro.RetroArch|-f|-L|$RA/cores/snes9x_libretro.so|$G/snes/Terranigma.sfc"
is "RetroDECK, by its own command" 850 "flatpak|run|net.retrodeck.retrodeck|-s|psp|-e|%EMULATOR_PPSSPP% %ROM%|$RD/roms/psp/Lumines.iso"
[[ "$(curl -sf "$API/api/launch" | python3 -c "import json,sys; d=json.load(sys.stdin); print(d['state'], 'argv' in d)")" == "started False" ]] || fail "the command was given twice"
rm "$H/Applications/DuckStation-x64.AppImage"
[[ "$(run 810)" == *"no emulator here"* ]] || fail "an emulator that's gone still starts: $(cat "$T/post")"

if [[ -z "${ROMMDECK_BIN:-}" ]]; then echo "OK (without the app: ROMMDECK_BIN isn't set)"; exit 0; fi

echo "2. the app runs it: Play is the sheet's first button, and the app is back after"
exe "$E/tools/launchers/xenia.sh" "printf '%s\n' \"\$PWD\" \"\${APPDIR:-none}\" \"\$@\" > '$T/ran'; sleep 2; echo over >> '$T/ran'"
mkdir -p "$T/rt"
# The Downloads tab, whose first game is the Xbox 360's.
app() { # presses, then when to stop
    HOME="$T/rt" XDG_RUNTIME_DIR="$T/rt" SDL_VIDEODRIVER=offscreen SDL_AUDIODRIVER=dummy ROMM_SYNC_DATA="$T/data" APPDIR=/ours \
        ROMMPS_PRESS="$1" ROMMPS_SHOT="$T/shot.ppm" ROMMPS_SHOT_AFTER="$2" timeout 60 "$ROMMDECK_BIN" > "$T/app.log" 2>&1
}
app "2.0:r1,4.0:cross,5.5:cross" 12
grep -q "starting" "$T/app.log" || fail "the app started nothing: $(tail -5 "$T/app.log")"
[[ -s "$T/ran" ]] || fail "nothing ran: $(cat "$T/app.log")"
[[ "$(sed -n 2p "$T/ran")" == none && "$(tail -1 "$T/ran")" == over ]] || fail "how it ran: $(cat "$T/ran")"
grep -q "closed after" "$T/app.log" && grep -q "the frame is saved" "$T/app.log" || fail "the app after it: $(tail -5 "$T/app.log")"
echo OK
