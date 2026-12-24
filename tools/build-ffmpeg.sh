#!/bin/bash
# Builds a minimal static FFmpeg for Windows x86-64 into build/ffmpeg (only what the game needs).
set -euo pipefail
V=9.0.3
SHA256=ca9648b3add91f598ae8fecdddc18d8e58adc210efff22fd14a3ed39664aa7da
cd "$(dirname "$0")/.."; mkdir -p build; ROOT=$PWD/build
[ -f "$ROOT/ffmpeg/lib/libavformat.a" ] && exit 0
cd "$ROOT"
[ -f ffmpeg-$V.tar.xz ] || curl -fL -A curl -o ffmpeg-$V.tar.xz https://ffmpeg.org/releases/ffmpeg-$V.tar.xz
echo "$SHA256  ffmpeg-$V.tar.xz" | sha256sum -c -
[ -d ffmpeg-$V ] || tar xf ffmpeg-$V.tar.xz
cd ffmpeg-$V
./configure --prefix="$ROOT/ffmpeg" --arch=x86_64 --target-os=mingw32 --cross-prefix=x86_64-w64-mingw32- \
  --enable-static --disable-shared --disable-everything --disable-programs --disable-doc --disable-debug \
  --disable-autodetect --enable-w32threads --disable-network --disable-avdevice \
  --enable-protocol=file,crypto,data --enable-demuxer=hls,mpegts,mov,aac,mp3,wav,ogg,matroska \
  --enable-decoder=h264,hevc,aac,mp3,vorbis,opus,pcm_s16le,pcm_s24le,pcm_f32le \
  --enable-parser=h264,hevc,aac,mpegaudio,vorbis,opus --enable-bsf=h264_mp4toannexb,aac_adtstoasc,extract_extradata \
  --enable-filter=abuffer,abuffersink,atempo,aresample,aformat
make -j"$(nproc)"
make install
