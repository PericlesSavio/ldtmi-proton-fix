#!/bin/bash
# Makes an encrypted HLS like the game's: 2 s red, 2 s green, 2 s blue, two audio tracks, key not on disk.
set -euo pipefail
out=$1; rm -f "$out"/*.ts "$out"/*.m3u8; mkdir -p "$out"; cd "$out"
printf 'ldtmi-proton-tst' > test.secret
printf 'file.key\n%s\n%s\n' "$PWD/test.secret" 000102030405060708090a0b0c0d0e0f > keyinfo
v() { echo "color=$1:s=1280x720:r=30:d=2"; }
ffmpeg -v error -y -f lavfi -i "$(v red)" -f lavfi -i "$(v lime)" -f lavfi -i "$(v blue)" \
  -filter_complex '[0][1][2]concat=n=3,format=yuv420p[v]' -map '[v]' -c:v libx264 -g 30 -colorspace bt709 -color_primaries bt709 -color_trc bt709 \
  -hls_time 2 -hls_playlist_type vod -hls_key_info_file keyinfo -hls_segment_filename 'stream_0_%04d.ts' stream_0.m3u8
for i in 1 2; do
  ffmpeg -v error -y -f lavfi -i "sine=f=$((440*i)):r=48000:d=6" -c:a aac -ac 2 \
    -hls_time 2 -hls_playlist_type vod -hls_segment_filename "stream_${i}_%04d.ts" stream_$i.m3u8
done
cat > master.m3u8 <<M
#EXTM3U
#EXT-X-VERSION:3
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="audio",NAME="first",DEFAULT=YES,AUTOSELECT=YES,LANGUAGE="zh",URI="stream_1.m3u8"
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="audio",NAME="second",DEFAULT=NO,AUTOSELECT=YES,LANGUAGE="zh",URI="stream_2.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=1256000,RESOLUTION=1280x720,CODECS="avc1.640028,mp4a.40.2",AUDIO="audio"
stream_0.m3u8
M
