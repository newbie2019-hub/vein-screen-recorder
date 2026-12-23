#!/bin/sh
# Runs scripts/win_pipeline_test.c: the parts of the Windows recorder that don't need Windows
# (the BGRA -> NV12 conversion and source.c fed the way capture_win.c feeds it). Needs clang
# and third_party/ffmpeg (scripts/dev-ffmpeg.sh). With ffprobe around, it also shows the file.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -Wall -O2 -I. -Ithird_party/ffmpeg/include scripts/win_pipeline_test.c source.c \
    -Lthird_party/ffmpeg/lib -lavcodec -lavformat -lavutil -lswresample -lm \
    -Wl,-rpath,"$PWD/third_party/ffmpeg/lib" -o "$tmp/t"
"$tmp/t" "$tmp/out.mp4"
if command -v ffprobe >/dev/null; then
    ffprobe -v error -count_frames -show_entries stream=codec_name,width,height,color_space,color_range,sample_rate,nb_read_frames,duration:stream_tags=name -of compact "$tmp/out.mp4"
fi
