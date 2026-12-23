#!/bin/sh
# Builds a small LGPL FFmpeg into third_party/ffmpeg, in place of the Homebrew copy that
# scripts/dev-ffmpeg.sh makes. It has only what Vein uses (VideoToolbox H.264/HEVC and AAC,
# in MP4), no GPL parts, needs no other library, and runs on macOS 15. Ship this one.
set -eu
cd "$(dirname "$0")/.."
version=9.1
sha256=1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-15.0}"
dst=$PWD/third_party/ffmpeg
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

curl -fsSL -o "$work/ffmpeg.tar.xz" "https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"
echo "$sha256  $work/ffmpeg.tar.xz" | shasum -a 256 -c -
tar -xf "$work/ffmpeg.tar.xz" -C "$work"
cd "$work/ffmpeg-$version"
# A new codec or container in media.c / source.c needs adding here too.
./configure --prefix="$dst" --enable-shared --disable-static --disable-programs --disable-doc \
    --disable-autodetect --disable-network --disable-avdevice --disable-avfilter \
    --disable-everything --enable-videotoolbox \
    --enable-encoder=h264_videotoolbox,hevc_videotoolbox,aac \
    --enable-decoder=h264,hevc,aac \
    --enable-parser=h264,hevc,aac \
    --enable-muxer=mp4,mov --enable-demuxer=mov \
    --enable-bsf=aac_adtstoasc,extract_extradata,h264_mp4toannexb,hevc_mp4toannexb \
    --enable-protocol=file
make -j"$(sysctl -n hw.ncpu)"
rm -rf "$dst"
make install
# Blood reads only a package's regular files, so each symlink becomes a copy of its target.
find "$dst" -type l | while IFS= read -r l; do cp "$l" "$l.tmp" && mv -f "$l.tmp" "$l"; done
cp COPYING.LGPLv2.1 LICENSE.md "$dst/"
echo "third_party/ffmpeg: FFmpeg $version, $(grep -m1 'define FFMPEG_LICENSE' config.h | cut -d'"' -f2)"
