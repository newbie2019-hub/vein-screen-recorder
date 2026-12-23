#!/bin/sh
# Builds dist/Vein.app: the release binary, the icon, and every library that isn't part of
# macOS copied into Contents/Frameworks, so the app runs on a Mac with no Homebrew.
# Run scripts/ffmpeg-lgpl.sh once first for an app to give to other people: with Homebrew's
# FFmpeg (scripts/dev-ffmpeg.sh) the app is GPL and only runs on this Mac's macOS or newer.
#
#   scripts/bundle.sh                                  ad-hoc signed: fine for your own Mac
#   VEIN_SIGN_ID="Developer ID Application: ..." scripts/bundle.sh
#                                                      hardened runtime + timestamp, ready to notarise
set -eu
cd "$(dirname "$0")/.."
export PATH="$HOME/.blood/bin:$PATH"
# The oldest macOS the code runs on (SCStreamConfiguration.captureMicrophone is 15.0).
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-15.0}"
sign=${VEIN_SIGN_ID:--}

app=dist/Vein.app
exe=$app/Contents/MacOS/Vein
fw=$app/Contents/Frameworks
res=$app/Contents/Resources
plist=$app/Contents/Info.plist
version=$(sed -n 's/^ *version: "\(.*\)".*/\1/p' package.blood | head -1)
[ -n "$version" ] || { echo "bundle.sh: no version in package.blood" >&2; exit 1; }

rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$fw" "$res/licenses"
blood build --release -o dist/vein
mv dist/vein "$exe"
codesign --remove-signature "$exe"
cp assets/icon/Vein.icns "$res/"
cp assets/Info.plist "$plist"
[ ! -f LICENSE ] || cp LICENSE "$res/licenses/Vein.txt"

# Lists what a file loads that macOS doesn't ship, one path a line.
loads() { otool -L "$1" | sed -n '2,$s/^[[:space:]]*\(.*\) (compatibility version .*/\1/p' | grep -v -e '^/System/' -e '^/usr/lib/' || true; }
IFS='
'

# Copies each one into Frameworks, points the file at the copy, then does the same for the copy.
set -- "$exe"
while [ $# -gt 0 ]; do
    f=$1; shift
    for dep in $(loads "$f"); do
        name=$(basename "$dep")
        [ "$dep" != "@rpath/$name" ] || continue
        if [ ! -e "$fw/$name" ]; then
            real=$(realpath "$dep")
            cp "$real" "$fw/$name"
            chmod 644 "$fw/$name"
            codesign --remove-signature "$fw/$name"
            install_name_tool -id "@rpath/$name" "$fw/$name"
            set -- "$@" "$fw/$name"
            # A library two levels under its package (PREFIX/lib/libx.dylib) brings its licence.
            from=$(dirname "$(dirname "$real")")
            to=$res/licenses/$(basename "$(dirname "$from")")-$(basename "$from")
            for l in "$from"/LICEN[CS]E* "$from"/COPYING*; do
                [ ! -f "$l" ] || { mkdir -p "$to"; cp "$l" "$to/"; }
            done
        fi
        install_name_tool -change "$dep" "@rpath/$name" "$f"
    done
done
install_name_tool -add_rpath @executable_path/../Frameworks "$exe"

# Check: everything loaded is macOS's or sits in Frameworks.
for f in "$exe" "$fw"/*.dylib; do
    for dep in $(loads "$f"); do
        [ -e "$fw/${dep#@rpath/}" ] || { echo "bundle.sh: $f still loads $dep" >&2; exit 1; }
    done
done

# The app can't claim to run on an older macOS than its libraries were built for.
minos=$(for f in "$exe" "$fw"/*.dylib; do vtool -show-build "$f" | awk '/minos/ { print $2 }'; done | sort -t. -k1,1n -k2,2n | tail -1)
plutil -replace CFBundleShortVersionString -string "$version" "$plist"
plutil -replace CFBundleVersion -string "$version" "$plist"
plutil -replace LSMinimumSystemVersion -string "$minos" "$plist"

# Sign inside out. Ad-hoc is enough to run; a real identity also gets what notarising needs.
if [ "$sign" = - ]; then
    codesign --force --sign - --timestamp=none "$fw"/*.dylib
    codesign --force --sign - --timestamp=none "$app"
else
    codesign --force --sign "$sign" --timestamp --options runtime "$fw"/*.dylib
    codesign --force --sign "$sign" --timestamp --options runtime --entitlements assets/Vein.entitlements "$app"
fi
codesign --verify --deep --strict "$app"

echo "$app: Vein $version, macOS $minos or later, $(ls "$fw" | wc -l | tr -d ' ') bundled libraries, $(du -sh "$app" | cut -f1)"
