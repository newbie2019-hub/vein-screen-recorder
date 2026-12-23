#!/bin/sh
# Wraps dist/Vein.app (built first if it isn't there) into dist/Vein-VERSION.dmg, with an
# Applications link to drag it onto.
set -eu
cd "$(dirname "$0")/.."
[ -d dist/Vein.app ] || scripts/bundle.sh
version=$(plutil -extract CFBundleShortVersionString raw dist/Vein.app/Contents/Info.plist)
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
ditto dist/Vein.app "$stage/Vein.app"
ln -s /Applications "$stage/Applications"
hdiutil create -quiet -ov -volname Vein -srcfolder "$stage" -format UDZO "dist/Vein-$version.dmg"
echo "dist/Vein-$version.dmg: $(du -h "dist/Vein-$version.dmg" | cut -f1)"
