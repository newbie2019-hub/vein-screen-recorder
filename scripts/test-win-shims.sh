#!/bin/sh
# Runs scripts/win_shims_test.c: the parts of the Windows shims that don't need Windows.
# keycodes_win.h is checked against the key tables in settings.blood and keys.blood (cut out
# here, so they can't drift apart), and stills_win.c reads a recording and pictures made on the
# spot. Needs clang and third_party/ffmpeg. The background-image part needs an FFmpeg that reads
# images, as the Windows one does and the small macOS one (scripts/ffmpeg-lgpl.sh) doesn't:
#   FFMPEG_DIR="$(brew --prefix ffmpeg)" scripts/test-win-shims.sh
set -eu
cd "$(dirname "$0")/.."
ff=${FFMPEG_DIR:-$PWD/third_party/ffmpeg}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
table() { sed -n "/priv const $2: \[u32; [0-9]*\] = \[/,/^\]/p" "$1" | sed '1d;$d' | tr -d ' \n'; }
{
    echo "static const unsigned MAC[] = {$(table settings.blood KEY_CODES)};"
    echo "static const unsigned WIN[] = {$(table settings.blood KEY_CODES_WIN)};"
    echo "static const unsigned KEYCAP[] = {$(table keys.blood KEYCAP_CODES)};"
} > "$tmp/keytables.h"
clang -Wall -O2 -I. -I"$tmp" -I"$ff/include" scripts/win_shims_test.c stills_win.c source.c \
    -L"$ff/lib" -lavcodec -lavformat -lavutil -lswscale -lswresample -lm -Wl,-rpath,"$ff/lib" -o "$tmp/t"
"$tmp/t" "$tmp"
