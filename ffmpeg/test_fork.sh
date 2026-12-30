#!/usr/bin/env bash
# Tests an FFmpeg build patched with ffmpeg/apply.py against the vmf1 tools.
#
#   FF=/path/to/ffmpeg-vmf1/ffmpeg TOOLS=/path/to/bin ./ffmpeg/test_fork.sh
#
# FF is the patched ffmpeg, TOOLS holds the ancle and anle command-line tools built from this
# repository, SYSFF is any other ffmpeg (used by the Python vmf1 tool, default: ffmpeg on PATH).
# Every check prints PASS or FAIL; the script exits non-zero if any check failed.
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
FF=${FF:?set FF to the patched ffmpeg}
FFPROBE=${FFPROBE:-$(dirname "$FF")/ffprobe}
TOOLS=${TOOLS:?set TOOLS to the folder with the ancle and anle tools}
SYSFF=${SYSFF:-ffmpeg}
export ANCLE_LIB=${ANCLE_LIB:-$TOOLS/../lib/libancle.so}
W=$(mktemp -d /tmp/vmf1-fork-test.XXXXXX)
fails=0
ok()   { echo "PASS  $1"; }
bad()  { echo "FAIL  $1"; fails=$((fails + 1)); }
same() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1 ($2 vs $3)"; fi; }
pcm()  { "$FF" -v error -i "$1" "${@:3}" -f "$2" - | md5sum | cut -d' ' -f1; }
q()    { "$FF" -v error -y "$@"; }
vmf1() { PYTHONPATH="$here/python" python3 -m vmf1 "$@"; }

echo "work folder: $W"
# Test material: 12 s of tones and noise, stereo, at CD rate and at 24-bit/96 kHz, and a short
# H.264 + AAC video and an .m4a.
q -f lavfi -i "aevalsrc='0.4*sin(2*PI*(220+40*sin(2*PI*0.3*t))*t)+0.15*sin(2*PI*1760*t)*lt(mod(t,1),0.1)|0.35*sin(2*PI*330*t)':s=44100:d=12" \
  -f lavfi -i "anoisesrc=d=12:a=0.04:r=44100:c=pink" -filter_complex "[1]pan=stereo|c0=c0|c1=c0[n];[0][n]amix=normalize=0" \
  -c:a pcm_s16le "$W/cd.wav"
q -i "$W/cd.wav" -af aresample=96000 -c:a pcm_s24le "$W/hi.wav"
q -f lavfi -i "testsrc2=s=320x240:r=24:d=6" -i "$W/cd.wav" -t 6 -c:v libx264 -preset veryfast -pix_fmt yuv420p \
  -c:a aac -b:a 128k "$W/x264.mp4"
q -i "$W/cd.wav" -t 6 -c:a aac -b:a 160k "$W/song.m4a"

echo "--- ANLE"
"$TOOLS/anle" encode "$W/cd.wav" "$W/cli.anne" 2>/dev/null
same "anle CLI file decodes in FFmpeg bit for bit" "$(pcm "$W/cli.anne" s16le)" "$(pcm "$W/cd.wav" s16le)"
q -i "$W/cd.wav" -c:a libanle "$W/ff.anne"
"$TOOLS/anle" test "$W/ff.anne" >/dev/null 2>&1 && ok "FFmpeg's .anne passes anle test (PCM hash)" || bad "anle test on FFmpeg's .anne"
"$TOOLS/anle" decode "$W/ff.anne" "$W/ff_anne.wav" 2>/dev/null
same "FFmpeg's .anne decodes with the anle CLI bit for bit" "$(pcm "$W/ff_anne.wav" s16le)" "$(pcm "$W/cd.wav" s16le)"
# Compare the audio data only: the two files carry different "encoder" tags.
cp "$W/ff.anne" "$W/ff_notags.anne"; cp "$W/cli.anne" "$W/cli_notags.anne"
"$TOOLS/anle" tag "$W/ff_notags.anne" --clear >/dev/null 2>&1; "$TOOLS/anle" tag "$W/cli_notags.anne" --clear >/dev/null 2>&1
same "FFmpeg's .anne is the same size as the CLI's (tags removed)" "$(stat -c%s "$W/ff_notags.anne")" "$(stat -c%s "$W/cli_notags.anne")"
q -i "$W/hi.wav" -c:a libanle "$W/hi.anne"
"$TOOLS/anle" test "$W/hi.anne" >/dev/null 2>&1 && ok "24-bit/96 kHz .anne passes anle test" || bad "anle test on 24-bit/96 kHz .anne"
same "24-bit/96 kHz .anne round trip" "$(pcm "$W/hi.anne" s32le)" "$(pcm "$W/hi.wav" s32le)"
q -i "$W/cd.wav" -c:a libanle -anle_level 9 "$W/l9.anne"
"$TOOLS/anle" test "$W/l9.anne" >/dev/null 2>&1 && ok "level 9 .anne passes anle test" || bad "anle test on level 9 .anne"
python3 - "$W/l9.anne" "$W/ff.anne" <<'PY' && ok "level 9 saves at most 6.35%" || bad "level 9 saving out of range"
import os, sys
a, b = os.path.getsize(sys.argv[1]), os.path.getsize(sys.argv[2])
print(f"      level 9 is {100 * (1 - a / b):.2f}% smaller than lossless")
sys.exit(0 if 0 <= 1 - a / b <= 0.0635 + 0.002 else 1)
PY
same "seek in .anne lands on the same samples" "$(pcm "$W/ff.anne" s16le -ss 7.31 -t 1)" \
     "$("$FF" -v error -i "$W/cd.wav" -ss 7.31 -t 1 -f s16le - | md5sum | cut -d' ' -f1)"
q -i "$W/x264.mp4" -vn -c:a libanle -sample_fmt s16 "$W/x264.anne"
same "audio of an H.264 video to .anne" "$(pcm "$W/x264.anne" s16le)" "$(pcm "$W/x264.mp4" s16le -vn -sample_fmt s16)"
q -i "$W/song.m4a" -c:a libanle -sample_fmt s16 "$W/m4a.anne"
same ".m4a to .anne" "$(pcm "$W/m4a.anne" s16le)" "$(pcm "$W/song.m4a" s16le -sample_fmt s16)"

echo "--- ANCLE"
"$TOOLS/ancle" encode "$W/cd.wav" "$W/cli.ancl" -q 6 2>/dev/null
"$TOOLS/ancle" decode "$W/cli.ancl" "$W/cli_ancl.wav" --bits 32 2>/dev/null
same "ancle CLI file decodes in FFmpeg exactly like ancle decode" "$(pcm "$W/cli.ancl" f32le)" "$(pcm "$W/cli_ancl.wav" f32le)"
same "decoded length matches the source" "$("$FFPROBE" -v error -show_entries stream=duration_ts -of csv=p=0 "$W/cli_ancl.wav")" \
     "$("$FFPROBE" -v error -show_entries stream=duration_ts -of csv=p=0 "$W/cd.wav")"
q -i "$W/cd.wav" -c:a libancle -q:a 6 "$W/ff.ancl"
"$TOOLS/ancle" info "$W/ff.ancl" >/dev/null 2>&1 && ok "ancle info reads FFmpeg's .ancl" || bad "ancle info on FFmpeg's .ancl"
"$TOOLS/ancle" decode "$W/ff.ancl" "$W/ff_ancl.wav" --bits 32 2>/dev/null
same "FFmpeg's .ancl decodes in the ancle CLI like in FFmpeg" "$(pcm "$W/ff_ancl.wav" f32le)" "$(pcm "$W/ff.ancl" f32le)"
same "FFmpeg's .ancl keeps the source length" "$("$FFPROBE" -v error -show_entries stream=duration_ts -of csv=p=0 "$W/ff_ancl.wav")" \
     "$("$FFPROBE" -v error -show_entries stream=duration_ts -of csv=p=0 "$W/cd.wav")"
same "FFmpeg's .ancl decodes to the same audio as the CLI's (same timing too)" "$(pcm "$W/ff.ancl" f32le)" "$(pcm "$W/cli.ancl" f32le)"
"$TOOLS/ancle" decode "$W/cli.ancl" "$W/seek_ref.wav" --bits 32 --start 5 --duration 2 2>/dev/null
same "seek in .ancl lands on the same samples as ancle decode --start" \
     "$(pcm "$W/cli.ancl" f32le -ss 5 -t 2)" "$(pcm "$W/seek_ref.wav" f32le)"
q -i "$W/x264.mp4" -vn -c:a libancle -b:a 128k "$W/x264.ancl" && "$TOOLS/ancle" info "$W/x264.ancl" >/dev/null 2>&1 \
  && ok "audio of an H.264 video to .ancl at 128 kbit/s" || bad "H.264 video audio to .ancl"

echo "--- Tags and cover art"
q -f lavfi -i "color=c=orange:s=64x64:d=1" -frames:v 1 "$W/cover.png"
q -i "$W/song.m4a" -i "$W/cover.png" -map 0 -map 1 -c copy -disposition:v attached_pic \
  -metadata title="Ünïcode Song" -metadata artist=Blaze -metadata album="Test LP" "$W/tagged.m4a"
tag() { "$FFPROBE" -v error -show_entries format_tags="$2" -of csv=p=0 "$1"; }
pics() { "$FFPROBE" -v error -select_streams v -show_entries stream=codec_name -of csv=p=0 "$1"; }
for t in "ancl libancle" "anne libanle -sample_fmt s16"; do
  set -- $t; ext=$1; shift
  q -i "$W/tagged.m4a" -map 0 -c:a "$@" -c:v copy "$W/ff_tags.$ext"
  same "FFmpeg keeps the title in .$ext" "$(tag "$W/ff_tags.$ext" title)" "Ünïcode Song"
  same "FFmpeg keeps the cover art in .$ext" "$(pics "$W/ff_tags.$ext")" "png"
  q -i "$W/ff_tags.$ext" -map 0:v -c copy -f image2 "$W/cover_out_$ext.png"
  same "the .$ext cover comes back byte for byte" "$(md5sum < "$W/cover_out_$ext.png")" "$(md5sum < "$W/cover.png")"
done
"$TOOLS/ancle" tags "$W/ff_tags.ancl" 2>/dev/null | grep -q "Ünïcode Song" && ok "ancle tags reads FFmpeg's .ancl tags" || bad "ancle tags on FFmpeg's .ancl"
"$TOOLS/anle" tags "$W/ff_tags.anne" 2>/dev/null | grep -q "cover art" && ok "anle tags reads FFmpeg's .anne cover" || bad "anle tags on FFmpeg's .anne"
"$TOOLS/anle" test "$W/ff_tags.anne" >/dev/null 2>&1 && ok "a tagged .anne still passes anle test" || bad "anle test on a tagged .anne"
"$TOOLS/ancle" encode "$W/tagged.m4a" "$W/cli_tags.ancl" 2>/dev/null
same "FFmpeg reads the ancle CLI's tags" "$(tag "$W/cli_tags.ancl" artist)" "Blaze"
same "FFmpeg reads the ancle CLI's cover" "$(pics "$W/cli_tags.ancl")" "png"
"$TOOLS/anle" encode "$W/tagged.m4a" "$W/cli_tags.anne" 2>/dev/null
same "FFmpeg reads the anle CLI's tags" "$(tag "$W/cli_tags.anne" album)" "Test LP"

echo "--- Noise reduction"
q -i "$W/cd.wav" -c:a libancle -q:a 6 -denoise 6 "$W/dn.ancl"
python3 - "$W/dn.ancl" "$W/ff.ancl" <<'PY' && ok "-denoise 6 makes a noisy .ancl smaller" || bad "-denoise 6 did not shrink the file"
import os, sys
a, b = os.path.getsize(sys.argv[1]), os.path.getsize(sys.argv[2])
print(f"      -denoise 6 is {100 * (1 - a / b):.1f}% smaller")
sys.exit(0 if a < b else 1)
PY
same "default ANCLE output is unchanged (noise reduction is off)" "$(pcm "$W/ff.ancl" f32le)" "$(pcm "$W/cli.ancl" f32le)"

echo "--- VMF1"
if vmf1 encode "$W/x264.mp4" "$W/tool.vmf1" --video av1-sw --crf 40 --preset 10 >/dev/null 2>&1; then
  vmf1 export "$W/tool.vmf1" "$W/tool.mkv" >/dev/null 2>&1
  same "VMF1 (AV1) video from the vmf1 tool decodes like its MKV export" \
       "$("$FF" -v error -i "$W/tool.vmf1" -map 0:v -f framemd5 - | grep -v '^#' | cut -d, -f6)" \
       "$("$FF" -v error -i "$W/tool.mkv" -map 0:v -f framemd5 - | grep -v '^#' | cut -d, -f6)"
  vmf1 demux "$W/tool.vmf1" --audio "$W/tool_audio.ancl" >/dev/null 2>&1
  "$TOOLS/ancle" decode "$W/tool_audio.ancl" "$W/tool_audio.wav" --bits 32 2>/dev/null
  same "VMF1 ANCLE audio decodes like ancle decode" "$(pcm "$W/tool.vmf1" f32le -map 0:a)" "$(pcm "$W/tool_audio.wav" f32le)"
  q -i "$W/tool.vmf1" -c copy "$W/copy.vmf1"
  vmf1 verify "$W/copy.vmf1" >/dev/null 2>&1 && ok "stream copy to a new .vmf1 passes vmf1 verify" || bad "vmf1 verify on a stream-copied file"
  same "stream copy keeps every video frame" \
       "$("$FF" -v error -i "$W/copy.vmf1" -map 0:v -f framemd5 - | grep -v '^#' | cut -d, -f6 | md5sum)" \
       "$("$FF" -v error -i "$W/tool.vmf1" -map 0:v -f framemd5 - | grep -v '^#' | cut -d, -f6 | md5sum)"
  same "seek in .vmf1 gives the same video frames as the MKV export" \
       "$("$FF" -v error -ss 3.5 -i "$W/tool.vmf1" -map 0:v -frames:v 10 -f framemd5 - | grep -v '^#' | cut -d, -f6)" \
       "$("$FF" -v error -ss 3.5 -i "$W/tool.mkv" -map 0:v -frames:v 10 -f framemd5 - | grep -v '^#' | cut -d, -f6)"
else
  bad "the vmf1 tool could not make a test file (needs numpy and an ffmpeg with libsvtav1)"
fi
for v in "libsvtav1 -crf 40 -preset 10" "libx265 -crf 30 -preset ultrafast"; do
  set -- $v
  out="$W/ff_$1.vmf1"
  if q -i "$W/x264.mp4" -c:v $v -c:a libancle "$out"; then
    vmf1 verify "$out" >/dev/null 2>&1 && ok "vmf1 verify passes on FFmpeg's .vmf1 ($1)" || bad "vmf1 verify on FFmpeg's .vmf1 ($1)"
    vmf1 export "$out" "$W/ff_$1.mkv" >/dev/null 2>&1
    same "FFmpeg's .vmf1 ($1) and the vmf1 tool's MKV export decode to the same frames" \
         "$("$FF" -v error -i "$out" -map 0:v -f framemd5 - | grep -v '^#' | cut -d, -f6 | md5sum)" \
         "$("$FF" -v error -i "$W/ff_$1.mkv" -map 0:v -f framemd5 - | grep -v '^#' | cut -d, -f6 | md5sum)"
    same "FFmpeg's .vmf1 ($1) has every frame" "$("$FF" -v error -i "$out" -map 0:v -f framemd5 - | grep -vc '^#')" 144
  else
    bad "FFmpeg could not write .vmf1 with $1"
  fi
done
# The audio in FFmpeg's .vmf1 is the same as an .ancl made from the same audio.
q -i "$W/x264.mp4" -vn -c:a libancle "$W/x264_default.ancl"
same "ANCLE audio in FFmpeg's .vmf1 decodes like the same audio as .ancl" \
     "$(pcm "$W/ff_libsvtav1.vmf1" f32le -map 0:a)" "$(pcm "$W/x264_default.ancl" f32le)"
# A damaged cluster: decoding goes on after it (keyframe every second).
q -i "$W/x264.mp4" -c:v libsvtav1 -crf 40 -preset 10 -g 24 -c:a libancle "$W/gop.vmf1"
cp "$W/gop.vmf1" "$W/damaged.vmf1"
python3 - "$W/damaged.vmf1" <<'PY'
import sys
p = sys.argv[1]; b = bytearray(open(p, "rb").read())
i = b.find(b"VMCL", len(b) // 2)
for k in range(i + 40, i + 60): b[k] ^= 0x5A
open(p, "wb").write(b)
PY
n=$("$FF" -v error -i "$W/damaged.vmf1" -map 0:v -f framemd5 - 2>/dev/null | grep -vc '^#')
[ "$n" -gt 100 ] && [ "$n" -lt 144 ] && ok "a damaged cluster is skipped and decoding goes on ($n of 144 frames)" \
  || bad "damaged file: $n frames"
a=$("$FF" -v error -i "$W/damaged.vmf1" -map 0:a -f f32le - 2>/dev/null | wc -c)
b=$("$FF" -v error -i "$W/gop.vmf1" -map 0:a -f f32le - | wc -c)
same "lost audio in the damaged cluster is concealed, so the length stays" "$a" "$b"

echo
if [ "$fails" -eq 0 ]; then echo "all checks passed"; rm -rf "$W"; else echo "$fails checks failed (files kept in $W)"; fi
exit "$fails"
