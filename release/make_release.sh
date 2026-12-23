#!/bin/sh
# Assembles the shareable package: release/make_release.sh <AincradDLSS.addon64> <out_dir> [dlss-only]
# dlss-only leaves out AMD's FSR files (nearly all of the download size) for RTX players.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ADDON=$1; OUT=$(cd "$2" && pwd)
if grep -qa 'live switching test build' "$ADDON"; then echo "This is the live switching test build. Run build.bat without 'live' for a release."; exit 1; fi
VER=$(grep -o 'Aincrad DLSS [0-9.]* loaded' "$ROOT/src/main.cpp" | awk '{print $3}')
# The zip holds only the Game folder, to copy into the game by hand. No .bat files: Nexus Mods'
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
(cd "$PKG" && rm -f "$OUT/$NAME.zip" && zip -qr "$OUT/$NAME.zip" Game)
echo "$PKG"
