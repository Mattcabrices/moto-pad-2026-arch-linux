#!/bin/bash
# On the tablet as root, decoder loaded, hw-test (built from hw-test.c, static) next to this file: seeks, size changes, MPEG-4 and H.263.
# hw-test.sh clips   makes the clips (once)     hw-test.sh run [h264|hevc|vp9]...     hw-test.sh old   MPEG-4 and H.263
# hw-test.sh comp [h264|hevc|vp9]   v4l2-compliance with its streaming tests (needs gcc, python3)
cd "$(dirname "$(realpath "$0")")" || exit 1; bad=0
for v in /sys/class/video4linux/video*; do [ "$(cat "$v/name" 2>/dev/null)" != mtk-vcp-vdec ] || dev=/dev/${v##*/}; done
clip() {	# codec size frames options; c-CODEC-SIZE, .ref = hashes in display order
	local o=c-$1-$2 n=$3 m=$1; case $1 in vp9) m=ivf ;; mpeg4) m=m4v ;; esac
	ffmpeg -v error -nostdin -y -f lavfi -i "testsrc2=size=$2:rate=30" -vf "noise=alls=6:allf=t:all_seed=7,format=yuv420p" -frames:v "$n" "${@:4}" -f $m "$o" &&
	ffmpeg -v error -nostdin -y -f $m -i "$o" -fps_mode passthrough -pix_fmt nv12 -f rawvideo "$o.nv12" && ./hw-test ref "${2%x*}" "${2#*x}" "$o.nv12" > "$o.ref"
	case $1 in mpeg4|h263) ;; *) rm -f "$o.nv12" ;; esac; echo "clip $o: $(wc -l < "$o.ref") frames"
}
clips() {
	local s
	for s in 640x480 1920x1080 1280x720 720x1280 322x242; do
		clip h264 $s 30 -c:v libx264 -preset veryfast -bf 3 -g 15 -x264-params aud=1:open-gop=0 &
		clip hevc $s 30 -c:v libx265 -preset ultrafast -g 15 -x265-params aud=1:log-level=error:repeat-headers=1:open-gop=0 & wait
		clip vp9 $s 30 -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -lag-in-frames 0 -auto-alt-ref 0 -g 15
	done
	for s in 640x480 1280x720; do clip mpeg4 $s 30 -c:v mpeg4 -g 15 -q:v 5; done
	for s in 352x288 176x144; do clip h263 $s 30 -c:v h263 -g 15 -q:v 5; done
}
# These two need not be exact: the standards leave the rounding open. Every frame, and at least 45 dB.
old() {
	local x z p q
	for x in mpeg4-640x480 mpeg4-1280x720 h263-352x288 h263-176x144; do
		z=${x#*-}; q=$(HW_DUMP=d-$x timeout 20 ./hw-test "$dev" "${x%-*}" "c-$x" | tail -1)
		p=$(ffmpeg -nostdin -hide_banner -f rawvideo -pix_fmt nv12 -s "$z" -i "d-$x" -f rawvideo -pix_fmt nv12 -s "$z" -i "c-$x.nv12" -lavfi psnr -f null - 2>&1 | sed -n 's/.* min:\([0-9]*\).*/\1/p')
		if [[ $q == "OK: 30 frames"* ]] && [ "$(stat -c %s "d-$x")" = "$(stat -c %s "c-$x.nv12")" ] && [ "${p:-0}" -ge 45 ]; then echo "PASS $x: worst frame $p dB"; else echo "FAIL $x: $q, ${p:-?} dB"; bad=1; fi
		rm -f "d-$x"
	done
}
# v4l2-compliance tests only the default format, so preload picks another at each open. Its files have a header per piece.
comp() {
	local c f
	[ preload.so -nt compliance-preload.c ] || gcc -shared -fPIC -o preload.so compliance-preload.c -ldl || exit 1
	for c in "$@"; do
		case $c in h264) f=H264 ;; hevc) f=HEVC ;; vp9) f=VP90 ;; esac
		python3 - $c c-$c-640x480 h-$c <<'P'
import re, sys
c, i, o = sys.argv[1:]; d = open(i, 'rb').read(); p = []
if c == 'vp9':
    x = 32
    while x + 12 <= len(d): n = int.from_bytes(d[x:x + 4], 'little'); p.append(d[x + 12:x + 12 + n]); x += 12 + n
else:
    s = [m.start() for m in re.finditer(rb'\0\0\0\x01' + (rb'\x46' if c == 'hevc' else rb'\x09'), d)] + [len(d)]; p = [d[a:b] for a, b in zip(s, s[1:])]
open(o, 'wb').write(b''.join(b'rdhV' + len(q).to_bytes(4, 'big') + q for q in p))
P
		PRE_FMT=$f LD_PRELOAD=$PWD/preload.so timeout 55 stdbuf -oL v4l2-compliance -d "$dev" -s20 --stream-from-hdr $f=h-$c > comp-$c.log 2>&1
		if grep -aq "Failed: 0, Warnings: 0" comp-$c.log && [ "$(grep -ac "test MMAP.*OK$" comp-$c.log)" = 4 ]; then echo "PASS compliance $c: $(tail -1 comp-$c.log)"
		else echo "FAIL compliance $c: $(grep -ao "fail:.*" comp-$c.log | sort -u | head -5)"; bad=1; fi
	done
}
# each frame must be one of its clip's; segments must have every frame, once, unless a seek cuts them or the one after them off
t() {
	local what=$1 c=$2 i=0 a f got r out next; shift 2; out=$(timeout 60 ./hw-test "$dev" "$c" "$@"); r=$?; local w=
	for a in "$@"; do
		f=${a%[=!]}; f=${f%@*}; got=$(sed -n "s/^f $i [0-9]* //p" <<< "$out")
		[ -s "$f.ref" ] || { echo "FAIL no $f.ref"; bad=1; return; }
		[ -z "$got" ] || [ -z "$(grep -vxFf "$f.ref" <<< "$got")" ] || w="$w; segment $i has $(grep -cvxFf "$f.ref" <<< "$got") wrong frames"
		next=$((i + 2)); case $a${!next:-} in *[=!]*|*@*) ;; *) [ "$got" = "$(cat "$f.ref")" ] || w="$w; segment $i: $(grep -c . <<< "$got") of $(wc -l < "$f.ref") frames, or out of order" ;; esac
		i=$((i + 1))
	done
	if [ $r = 0 ] && [ -z "$w" ]; then echo "PASS $c $what: $(tail -1 <<< "$out")"; else echo "FAIL $c $what: $(tail -1 <<< "$out")$w"; bad=1; fi
}
run() {
	local c a b d p o x y z
	for c in "$@"; do
		a=c-$c-640x480 b=c-$c-1920x1080 d=c-$c-1280x720 p=c-$c-720x1280 o=c-$c-322x242
		t "one size" $c $a
		t "odd size" $c $o
		# HEVC: the firmware keeps the crop of an earlier size if the new one has none, so there the cropped sizes (b, o) come last
		[ $c = hevc ] && { x="$a $d $p $a $d $b $o $b"; y="$a@12! $d@5= $p@9! $a@2= $d@14! $b"; z="$a $d@1! $a $p@2= $b"; } ||
			{ x="$a $b $d $p $a $o $b"; y="$a@12! $b@5= $d@9! $p@2= $a@14! $b"; z="$a $b@1! $a $b@2= $d"; }
		t "size changes" $c $x
		t "seeks, bitstream queue" $c $b@3! $b@11! $b@20! $b@1! $b@7! $b
		t "seeks, both queues" $c $b@3= $b@11= $b@20= $b@1= $b@7= $b
		t "seeks to another size" $c $y
		t "size change, then seek at once" $c $z
		t "seek to where it is, 20 times" $c $(for i in $(seq 20); do echo $a@$((i % 5 + 1))!; done) $a
		[ $c != hevc ] || { ./hw-test "$dev" hevc $b $d | grep -q "picture 1280x720" && echo "NEW: the firmware's crop bug is gone" || echo "KNOWN hevc 1080p, then 720p: picture 8 lines short (firmware)"; }
	done
}
w=${1:-}; shift; [ $# -gt 0 ] || set -- h264 hevc vp9
case $w in clips) clips; exit ;; run) run "$@" ;; old) old ;; comp) comp "$@" ;; *) echo "clips, run, old or comp"; exit 2 ;; esac
[ $bad = 0 ] && echo "ALL PASS" || echo "SOMETHING FAILED"; exit $bad
