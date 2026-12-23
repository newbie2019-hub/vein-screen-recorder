#!/bin/sh
# Copies Homebrew's FFmpeg headers and libraries into third_party/ffmpeg (Blood only builds
# against files inside the package). Dev only: release builds bundle LGPL dylibs instead.
set -eu
src=$(brew --prefix ffmpeg)
dst=$(dirname "$0")/../third_party/ffmpeg
rm -rf "$dst" && mkdir -p "$dst/include" "$dst/lib"
for l in avcodec avformat avutil swscale swresample; do
    cp -R "$src/include/lib$l" "$dst/include/"
    cp "$src/lib/lib$l.dylib" "$dst/lib/"
done
