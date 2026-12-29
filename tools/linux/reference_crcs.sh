#!/bin/sh
# Writes the reference checksums of tests/vulkan_decode_tests.cpp: one CRC-32 per picture, presentation order, decoded by ffmpeg in
# software (both codecs define their output exactly). A development tool: neither the engine nor its tests need ffmpeg.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
out="$root/tests/data/vulkan_decode"
mkdir -p "$out"
for file in compat/x264_high_default.mp4 compat/x264_start_offset.mp4 compat/h264_aac_two_audio.mkv compat/stts_last_zero.mp4 \
            mkv/h264_opus.mkv mkv/hevc_aac.mkv mkv/hevc10_aac.mkv; do
    case $file in *hevc10*) format=p010le ;; *) format=nv12 ;; esac
    case $file in *.mp4) option="-ignore_editlist 1" ;; *) option="" ;; esac
    name=$(basename "$file"); name=${name%.*}
    # $option is two words on purpose.
    sums=$(ffmpeg -v error -nostdin $option -i "$root/assets/test_fixtures/$file" -map 0:v:0 -fps_mode passthrough -pix_fmt $format \
           -f framehash -hash crc32 - | awk -F, '!/^#/ {gsub(/ /, "", $6); print $6}')
    printf '# %s: CRC-32 of each picture (%s)\n%s\n' "$file" "$format" "$sums" > "$out/$name.crc"
    echo "$name: $(printf '%s\n' "$sums" | wc -l) pictures"
done
