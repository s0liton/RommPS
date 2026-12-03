#!/usr/bin/env bash
# Packages RommDeck for release, from the builds in build/steamdeck: run it in
# the Deck build image (tools/deck-build.sh), after `make steamdeck` and the
# app's CMake build.
#
#   platform/steamdeck/package.sh 1.5.0 [OUT_DIR]
#
# Writes to OUT_DIR (build/steamdeck/release by default):
#   rommdeck-<version>-<arch>.tar.gz   the app, RomM Sync and install.sh (--steam adds it to Steam)
#   RommDeck-<version>-<arch>.AppImage one file: each launch installs or updates RomM Sync, the
#                                      background service, then opens the app
#   RommDeck-<version>-<arch>.AppImage.zsync
#                                      for AppImageUpdate and Gear Lever, which find it through the
#                                      update information in the AppImage (UPDATE below)
#   RommDeck-Installer.desktop         what most people download: double-clicked, it runs
#   rommdeck-installer.sh              the latest release's installer, which installs, updates
#                                      or removes the AppImage, the service and the Steam shortcut
# The tarball and the AppImage carry licenses/ (tools/stage-notices.py): every part's licence, beside the programs.
set -euo pipefail
VERSION="${1:?usage: package.sh VERSION [OUT_DIR]}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${2:-$ROOT/build/steamdeck/release}"
B="$ROOT/build/steamdeck"
HERE="$ROOT/platform/steamdeck"
# The AppStream id: the metainfo's, the .desktop's, the icon's and the window's (main.cpp).
ID=io.github.s0liton.RommDeck
# What it was built for, which is the machine this runs on (the build image's):
# x86_64 for the Deck, aarch64 for the ARM build.
ARCH="$(uname -m)"
APPIMAGE="RommDeck-$VERSION-$ARCH.AppImage"
# Where an AppImage looks for its successor: the .zsync of the latest release
# (never a prerelease), for its own kind of machine.
UPDATE="gh-releases-zsync|s0liton|RommDeck|latest|RommDeck-*-$ARCH.AppImage.zsync"

for f in "$B/romm-sync" "$B/app/rommdeck" "$B/app/assets"; do
    [[ -e "$f" ]] || { echo "package.sh: $f isn't built" >&2; exit 1; }
done
# AppImageHub tests every AppImage on the oldest Ubuntu LTS still in support,
# 22.04 with glibc 2.35, and anything wanting newer fails there. So does
# anyone on an older distro. Raise this when 22.04 retires (April 2027).
MAX_GLIBC=2.35
for f in "$B/romm-sync" "$B/app/rommdeck"; do
    need=$(objdump -T "$f" | grep -oE 'GLIBC_[0-9.]+' | cut -d_ -f2 | sort -Vu | tail -n1)
    if [[ $(printf '%s\n' "$need" "$MAX_GLIBC" | sort -V | tail -n1) != "$MAX_GLIBC" ]]; then
        echo "package.sh: $(basename "$f") needs glibc $need, newer than $MAX_GLIBC:" >&2
        objdump -T "$f" | grep -E "GLIBC_$need\b" >&2
        exit 1
    fi
done
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$OUT"

python3 "$HERE/tools/make-steam-art.py" "$WORK/steam-art" >/dev/null
python3 "$HERE/tools/stage-notices.py" "$WORK/licenses"

# The tarball: what install.sh expects beside it.
T="$WORK/rommdeck"
mkdir -p "$T"
cp "$B/app/rommdeck" "$B/romm-sync" "$T/"
cp -a "$B/app/assets" "$WORK/steam-art" "$WORK/licenses" "$T/"
cp "$HERE/install.sh" "$HERE/install-service.sh" "$HERE/add-to-steam.py" "$T/"
chmod 755 "$T/rommdeck" "$T/romm-sync" "$T/install.sh" "$T/install-service.sh" "$T/add-to-steam.py"
tar -C "$WORK" -czf "$OUT/rommdeck-$VERSION-$ARCH.tar.gz" rommdeck

# The AppImage: the same files under usr/lib/rommdeck (the app finds assets/
# and add-to-steam.py beside itself, install-service.sh the licences), and a
# launcher that keeps the service installed. The .desktop, the metainfo and
# the icon go where AppStream looks, named after the id; the top level gets
# links to the .desktop and the icon, which is all appimagetool reads.
A="$WORK/RommDeck.AppDir"
mkdir -p "$A/usr/lib/rommdeck" "$A/usr/share/applications" "$A/usr/share/metainfo" \
    "$A/usr/share/icons/hicolor/512x512/apps"
cp "$B/app/rommdeck" "$B/romm-sync" "$HERE/install-service.sh" "$HERE/add-to-steam.py" "$A/usr/lib/rommdeck/"
cp -a "$B/app/assets" "$WORK/licenses" "$WORK/steam-art" "$A/usr/lib/rommdeck/"
cp "$WORK/steam-art/icon.png" "$A/usr/share/icons/hicolor/512x512/apps/$ID.png"
cp "$HERE/$ID.appdata.xml" "$A/usr/share/metainfo/"
cat > "$A/usr/share/applications/$ID.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=RommDeck
Comment=Your RomM library and save sync, for RetroDECK, EmuDeck and standalone emulators
Exec=rommdeck
Icon=$ID
StartupWMClass=$ID
Categories=Game;
Keywords=RomM;ROM;emulation;saves;sync;RetroDECK;EmuDeck;
Terminal=false
X-AppImage-Version=$VERSION
EOF
ln -s "usr/share/applications/$ID.desktop" "$A/$ID.desktop"
ln -s "usr/share/icons/hicolor/512x512/apps/$ID.png" "$A/$ID.png"
cat > "$A/AppRun" <<'EOF'
#!/bin/sh
# RommDeck's AppImage: RomM Sync, the background service, has to outlive the
# app, so its copy is installed (or updated) outside the AppImage first.
#
# rommdeck-installer.sh borrows the rest of an install from in here, so the
# release being installed is the one that knows how:
#   --install-service       install or update the service, and nothing else
#   --add-to-steam ARGS...  add-to-steam.py, with this AppImage's artwork
#   --icon                  the icon, a PNG on stdout, for the menu entry
HERE="$(dirname "$(readlink -f "$0")")"
L="$HERE/usr/lib/rommdeck"
case "${1:-}" in
    --install-service) exec bash "$L/install-service.sh" "$L/romm-sync" ;;
    --add-to-steam) shift; exec python3 "$L/add-to-steam.py" --art "$L/steam-art" "$@" ;;
    --icon) exec cat "$L/steam-art/icon.png" ;;
esac
bash "$L/install-service.sh" "$L/romm-sync" >&2 || echo "RommDeck: couldn't install its background service" >&2
exec "$L/rommdeck" "$@"
EOF
chmod 755 "$A/AppRun" "$A/usr/lib/rommdeck/rommdeck" "$A/usr/lib/rommdeck/romm-sync" \
    "$A/usr/lib/rommdeck/install-service.sh" "$A/usr/lib/rommdeck/add-to-steam.py"
# appimagetool checks the .desktop and the metainfo (offline: a link that's down
# today is no reason to fail a build), embeds UPDATE, and has zsyncmake write
# the .zsync where it runs, pointing at the AppImage beside it.
(cd "$OUT" && ARCH="$ARCH" AS_VALIDATE_NONET=1 appimagetool -u "$UPDATE" \
    --runtime-file /opt/appimage-runtime "$A" "$APPIMAGE" >/dev/null)
[[ -s "$OUT/$APPIMAGE.zsync" ]] || { echo "package.sh: appimagetool made no $APPIMAGE.zsync" >&2; exit 1; }

# The installer: the same two files in every release, so a .desktop kept from
# an old one still runs the newest installer.
cp "$HERE/RommDeck-Installer.desktop" "$HERE/rommdeck-installer.sh" "$OUT/"
ls -la "$OUT"
