#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# AmiPi603 Card Maker: a macOS app (built on this Mac) and a Windows exe (PyInstaller under Wine in Docker), each with
# the PAL and NTSC release folders, the pinned Raspberry Pi and Wi-Fi firmware and the latest PFS3 handler inside.
# Usage: tools/build/build-card-app.sh <release dir with AmiPi603-X-pal and AmiPi603-X-ntsc> <version>
# Needs: Python 3.12 with Tk (Homebrew python-tk@3.12), rsvg-convert (Homebrew librsvg) and Docker. Output: build/card-app/out/
set -eu
REL=$(cd "$1" && pwd); VER=$2
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
W=$ROOT/build/card-app
PYI=pyinstaller==6.22.3
mkdir -p "$W/data" "$W/out"
rsync -a --delete "$REL/AmiPi603-$VER-pal/" "$W/data/pal/"     # nothing stays from an earlier version
rsync -a --delete "$REL/AmiPi603-$VER-ntsc/" "$W/data/ntsc/"
python3 "$ROOT/tools/mkcard/firmware_fetch.py" --cache-dir "$W/data/firmware"     # pins checked; the latest pfs3aio
cp "$ROOT/licenses/pfs3aio-BSD.txt" "$W/data/"               # its licence goes with the binary
# Window artwork from the logo (rsvg-convert: Homebrew librsvg), the version shown in the window, the macOS icon
A=$ROOT/tools/mkcard/assets
mkdir -p "$W/data/assets" "$W/AppIcon.iconset"
rsvg-convert -w 300 "$A/banner.svg" -o "$W/data/assets/banner.png"
rsvg-convert -w 128 "$A/icon.svg" -o "$W/data/assets/icon.png"
echo "$VER" > "$W/data/VERSION"
for s in 16 32 128 256 512; do
  rsvg-convert -w $s "$A/app-icon.svg" -o "$W/AppIcon.iconset/icon_${s}x${s}.png"
  rsvg-convert -w $((s * 2)) "$A/app-icon.svg" -o "$W/AppIcon.iconset/icon_${s}x${s}@2x.png"
done
iconutil -c icns "$W/AppIcon.iconset" -o "$W/AppIcon.icns"

[ -x "$ROOT/build/venv-gui/bin/python" ] || /opt/homebrew/bin/python3.12 -m venv "$ROOT/build/venv-gui"
"$ROOT/build/venv-gui/bin/pip" install -q -r "$ROOT/tools/mkcard/requirements.txt" "$PYI"
COMMON="--noconfirm --paths $ROOT/tools/mkcard --collect-submodules amitools --collect-submodules pyfatfs --collect-submodules fs"
(cd "$W" && "$ROOT/build/venv-gui/bin/pyinstaller" $COMMON --windowed --name "AmiPi603 Card Maker" --icon "$W/AppIcon.icns" \
  --workpath work --distpath dist --specpath work --osx-bundle-identifier org.amipi603.cardmaker \
  --add-data "$ROOT/tools/mkcard/amipi603-mkcard.py:." --add-data "$ROOT/tools/mkcard/firmware-pins.json:." \
  --add-data "$W/data:data" "$ROOT/tools/mkcard/amipi603-card.py")
(cd "$W/dist" && ditto -c -k --keepParent "AmiPi603 Card Maker.app" "$W/out/AmiPi603-Card-Maker-$VER-macos.zip")

# Windows: Python 3.11 (PyInstaller executables from the 3.12 Wine image fail to load python312.dll under Wine).
# UTF-8 locale: the ISO holds names outside ASCII, which Wine maps through the Unix locale.
cat > "$W/win-build.sh" <<EOF
set -e
cd /src
wine python -m pip install -q -r tools/mkcard/requirements.txt "$PYI"
cd build/card-app
wine pyinstaller --noconfirm --onefile --windowed --name AmiPi603-Card-Maker \\
  --workpath winwork --distpath windist --specpath winwork --paths 'Z:\\src\\tools\\mkcard' \\
  --add-data 'Z:\\src\\tools\\mkcard\\amipi603-mkcard.py;.' --add-data 'Z:\\src\\tools\\mkcard\\firmware-pins.json;.' \\
  --add-data 'Z:\\src\\build\\card-app\\data;data' \\
  --collect-submodules amitools --collect-submodules pyfatfs --collect-submodules fs \\
  'Z:\\src\\tools\\mkcard\\amipi603-card.py'
EOF
docker run --rm --platform linux/amd64 -e LANG=C.UTF-8 -e LC_ALL=C.UTF-8 -v "$ROOT":/src tobix/pywine:3.11 bash -c 'bash /src/build/card-app/win-build.sh 2>&1 | cat'   # Wine needs a pipe, not a file
cp "$W/windist/AmiPi603-Card-Maker.exe" "$W/out/AmiPi603-Card-Maker-$VER-windows.exe"
(cd "$W/out" && shasum -a 256 AmiPi603-Card-Maker-$VER-* > SHA256SUMS-card-maker.txt && cat SHA256SUMS-card-maker.txt)
