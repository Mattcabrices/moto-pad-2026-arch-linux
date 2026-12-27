#!/bin/bash
# On the tablet as root, in the test kernel: loads the decoder and compares each frame with ffmpeg's software decoder.
# The first run makes the clips and takes about two minutes, later ones less than one.
#   check.sh           the clips        check.sh sleep    20 seconds of sleep first, then the clips
cd "$(dirname "$(realpath "$0")")" || exit 1; bad=0; T=$(mktemp -d /var/tmp/vdec.XXXX); trap 'rm -rf "$T"' EXIT
mark="vdec check $$"; echo "$mark" > /dev/kmsg
clip() {	# name size frames codec options: the clip, and the sums of its frames, in no order
	local f=$1-$2.$4; [ ! -s "${f%.*}.sums" ] || return 0
	ffmpeg -v error -nostdin -y -f lavfi -i "testsrc2=size=$2:rate=30" -vf "noise=alls=6:allf=t:all_seed=7,format=yuv420p" -frames:v "$3" "${@:5}" -f "$4" "$f" &&
	ffmpeg -v error -nostdin -f "$4" -i "$f" -fps_mode passthrough -pix_fmt nv12 -f rawvideo - | split -b $((${2%x*} * ${2#*x} * 3 / 2)) --filter=sha256sum | sort > "$T/sums" &&
	[ "$(wc -l < "$T/sums")" = "$3" ] && mv "$T/sums" "${f%.*}.sums" || { echo "FAIL cannot make the clip $f"; exit 1; }
}
clip small 640x480 60 h264 -c:v libx264 -preset veryfast -b:v 2M -x264-params aud=1
clip plain 1920x1080 90 h264 -c:v libx264 -preset ultrafast -b:v 6M -x264-params aud=1:bframes=0
clip bframes 1920x1080 90 h264 -c:v libx264 -preset veryfast -b:v 6M -x264-params aud=1:bframes=3
clip h265 1920x1080 60 hevc -c:v libx265 -preset ultrafast -b:v 5M -x265-params aud=1:log-level=error
./load.sh || exit 1
for v in /sys/class/video4linux/video*; do [ "$(cat "$v/name")" != mtk-vcp-vdec ] || dev=/dev/${v##*/}; done
[ "${1:-}" != sleep ] || { echo "sleeping 20 seconds"; sync; rtcwake -m mem -s 20 > /dev/null || { echo "FAIL sleep"; bad=1; }; }
for f in *.h264 *.hevc; do	# name-WIDTHxHEIGHT.codec, sums of its frames in name.sums, in no order
	s=${f%.*}; s=${s##*-}; w=${s%x*}; h=${s#*x}; mkfifo "$T/p"
	split -b $((w * h * 3 / 2)) --filter='sha256sum' "$T/p" | sort > "$T/got" & p=$!
	timeout 60 ./play-file "$dev" "${f##*.}" "$w" "$h" "$f" "$T/p" > "$T/log" 2>&1; r=$?
	[ -s "$T/got" ] || ! kill -0 $p 2>/dev/null || { sleep 2; [ $r = 0 ] || kill $p 2>/dev/null; }; wait $p 2>/dev/null; rm -f "$T/p"
	if [ $r = 0 ] && [ "$(cat "$T/got")" = "$(cat "${f%.*}.sums")" ]; then echo "PASS $f: every frame exact, $(grep -o '[0-9.]* frames/s' "$T/log")"
	else echo "FAIL $f (exit $r, $(comm -12 "$T/got" "${f%.*}.sums" | wc -l) of $(wc -l < "${f%.*}.sums") frames exact)"; tail -4 "$T/log" | cut -c1-300; bad=1; fi
done
dmesg | sed -n "/$mark/,\$p" > "$T/d"
grep -qF "$mark" "$T/d" || { echo "FAIL the start mark is gone from the kernel log"; bad=1; }
grep -aiE 'vcp|vdec|iommu|larb|smi|secure banks|WARNING|BUG|Oops|fault' "$T/d" > "$T/k"; [ ! -s "$T/k" ] || { echo "kernel messages:"; tail -30 "$T/k"; }
grep -aE 'WARNING:|BUG:|Oops|Call trace:|fault type=' "$T/d" > "$T/e"; [ ! -s "$T/e" ] || { echo "FAIL kernel errors:"; cat "$T/e"; bad=1; }
[ $bad = 0 ] && echo "ALL PASS" || echo "SOMETHING FAILED"; exit $bad
