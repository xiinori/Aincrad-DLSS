#!/bin/sh
# Assembles the shareable package: release/make_release.sh <AincradDLSS.addon64> <out_dir> [dlss-only]
# dlss-only leaves out AMD's FSR files (nearly all of the download size) for RTX players.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ADDON=$1; OUT=$(cd "$2" && pwd)
if grep -qa 'live switching test build' "$ADDON"; then echo "This is the live switching test build. Run build.bat without 'live' for a release."; exit 1; fi
# "0.20", or "0.20-test2" for a test build
NUM=$(sed -n 's/^#define ADLSS_VERSION_NUMBER "\([0-9.]*\)".*/\1/p' "$ROOT/src/common.hpp")
SUFFIX=$(sed -n 's/^#define ADLSS_VERSION ADLSS_VERSION_NUMBER " \([^"]*\)".*/\1/p' "$ROOT/src/common.hpp")
TEXT="Aincrad DLSS $NUM${SUFFIX:+ $SUFFIX} loaded"   # what this version logs at start
VER="$NUM${SUFFIX:+-$(echo "$SUFFIX" | tr -d ' ')}"
if [ -z "$NUM" ]; then echo "No version number found in src/common.hpp"; exit 1; fi
if ! grep -q "^local SCRIPT_VERSION = \"$NUM\"" "$ROOT/ue4ss/AincradDLSS/Scripts/main.lua"; then echo "SCRIPT_VERSION in main.lua isn't $NUM"; exit 1; fi
if ! grep -qaF "$TEXT" "$ADDON"; then echo "$ADDON isn't version $VER. Run build.bat again."; exit 1; fi
SEVENZIP=$(command -v 7z || command -v 7zz || command -v 7za || ls "/c/Program Files/7-Zip/7z.exe" 2>/dev/null) || { echo "7-Zip not found"; exit 1; }
# The .7z holds only the Game folder, to copy into the game by hand. No .bat files: Nexus Mods'
# automatic scan has trouble with them. No AincradDLSS.ini either: the add-on writes it at the first start, and an
# update must not overwrite the player's settings.
NAME="AincradDLSS-v$VER"; if [ "$3" = dlss-only ]; then NAME="$NAME-DLSS-only"; fi
PKG="$OUT/$NAME"
rm -rf "$PKG"; W="$PKG/Game/EchoesofAincrad/Binaries/Win64"; DOCS="$W/AincradDLSS_docs"
mkdir -p "$W/streamline" "$W/ue4ss/Mods" "$DOCS"
cp "$ADDON" "$W/AincradDLSS.addon64"
for f in sl.interposer.dll sl.common.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll; do cp "$ROOT/third_party/streamline/bin/$f" "$W/streamline/"; done
cp -r "$ROOT/ue4ss/AincradDLSS" "$W/ue4ss/Mods/"
for f in README.txt REQUIRED_DOWNLOADS.txt LICENSE.txt LICENSE-AMD-FSR.txt; do cp "$ROOT/release/$f" "$DOCS/"; done
cp "$ROOT/THIRD_PARTY_NOTICES.txt" "$DOCS/"
sed -i "1s/.*/Aincrad DLSS $VER/" "$DOCS/README.txt"
if [ "$3" = dlss-only ]; then
  sed -i '/^- fsr\\/,/LICENSE-AMD-FSR.txt/d' "$DOCS/REQUIRED_DOWNLOADS.txt"
  sed -i '2a\
\
DLSS-ONLY DOWNLOAD: AMD'"'"'s FSR files are not included, so FSR and FSR Frame Generation do not work.\
It is for NVIDIA RTX cards. Get the full download for any other card, or to use FSR.' "$DOCS/README.txt"
else
  mkdir "$W/fsr"; cp "$ROOT"/third_party/ffx/bin/*.dll "$W/fsr/"
fi
# Windows line endings for text files
find "$PKG" -name '*.txt' -o -name '*.lua' | while read -r f; do sed -i 's/\r$//; s/$/\r/' "$f"; done
(cd "$PKG" && rm -f "$OUT/$NAME.7z" && "$SEVENZIP" a -t7z -mx=9 -bso0 -bsp0 "$OUT/$NAME.7z" Game)
echo "$PKG"
