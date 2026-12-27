#!/bin/bash
# On the tablet as root, decoder loaded, hw-test (built from hw-test.c, static) next to this file: seeks, size changes, MPEG-4 and H.263.
# hw-test.sh clips   makes the clips (once)     hw-test.sh run [h264|hevc|vp9]...     hw-test.sh old   MPEG-4 and H.263
# hw-test.sh features [h264|hevc|vp9]...   less common streams, and formats that must be refused
# hw-test.sh crop [h264|hevc|vp9]...   another visible part in frame buffers of the same size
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
# Two sizes in a row, plain and with both kinds of seek. The firmware is silent if the frame buffers keep their size: the driver must notice.
crop() {
	local c a b x l
	for c in "$@"; do
		case $c in h264) l="1280x720:1278x718 1278x718:1280x720 1280x720:1280x736 1264x720:1262x718 1280x720:1264x720" ;; hevc) l="1280x720:1278x718 1278x718:1280x720 1280x720:1272x712 1280x760:1280x720 1270x700:1280x720 1920x1080:1280x720" ;;
			vp9) l="1280x720:1278x718 1278x718:1280x720 1280x760:1280x720 1270x700:1280x720" ;; esac
		for x in ${l//:/ }; do [ -s c-$c-$x.ref ] || case $c in h264) clip h264 $x 30 -c:v libx264 -preset veryfast -bf 3 -g 15 -x264-params aud=1:open-gop=0 ;;
			hevc) clip hevc $x 30 -c:v libx265 -preset ultrafast -g 15 -x265-params aud=1:log-level=error:repeat-headers=1:open-gop=0 ;;
			vp9) clip vp9 $x 30 -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -lag-in-frames 0 -auto-alt-ref 0 -g 15 ;; esac; done
		for x in $l; do a=c-$c-${x%:*} b=c-$c-${x#*:}; t "$x" $c $a $b; t "$x, seek" $c $a@12! $b; t "$x, seek with both queues" $c $a@12= $b; done
	done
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
	local what=$1 c=$2 i=0 a f got r out next; shift 2; out=$(timeout 60 ./hw-test "$dev" "$c" "$@"); r=$?; local w= n=0
	for a in "$@"; do
		f=${a%[=!]}; f=${f%@*}; got=$(sed -n "s/^f $i [0-9]* //p" <<< "$out")
		[ -s "$f.ref" ] || { echo "FAIL no $f.ref"; bad=1; return; }
		[ -z "$got" ] || [ -z "$(grep -vxFf "$f.ref" <<< "$got")" ] || w="$w; segment $i has $(grep -cvxFf "$f.ref" <<< "$got") wrong frames"
		next=$((i + 2)); case $a${!next:-} in *[=!]*|*@*) [ -n "$got" ] || n=$((n + 1)) ;; *) [ "$got" = "$(cat "$f.ref")" ] || w="$w; segment $i: $(grep -c . <<< "$got") of $(wc -l < "$f.ref") frames, or out of order" ;; esac
		i=$((i + 1))
	done
	[ $n = 0 ] && n= || n="; $n cut segments without a frame"
	if [ $r = 0 ] && [ -z "$w" ]; then echo "PASS $c $what: $(tail -1 <<< "$out")$n"; else echo "FAIL $c $what: $(tail -1 <<< "$out")$w$n"; bad=1; fi
}
run() {
	local c a b d p o x y z
	for c in "$@"; do
		a=c-$c-640x480 b=c-$c-1920x1080 d=c-$c-1280x720 p=c-$c-720x1280 o=c-$c-322x242
		t "one size" $c $a
		t "odd size" $c $o
		x="$a $b $d $p $a $o $b"; y="$a@12! $b@5= $d@9! $p@2= $a@14! $b"; z="$a $b@1! $a $b@2= $d"
		t "size changes" $c $x
		t "seeks, bitstream queue" $c $b@3! $b@11! $b@20! $b@1! $b@7! $b
		t "seeks, both queues" $c $b@3= $b@11= $b@20= $b@1= $b@7= $b
		t "seeks to another size" $c $y
		t "size change, then seek at once" $c $z
		t "seek to where it is, 20 times" $c $(for i in $(seq 20); do echo $a@$((i % 5 + 1))!; done) $a
	done
}
# Less common streams. "ok" must be exact; "no" is something the firmware does not decode: it must end with an error, and the next video must work.
features() {
	local x k c n z o m q j=0; mkdir -p feat
	while read -r k c n z o; do
		[ -n "$k" ] || continue; [ $# = 0 ] || [[ " $* " == *" $c "* ]] || continue
		x=feat/$c-$n; m=$c; case $c in h264) o="-c:v libx264 -preset veryfast -x264-params aud=1:$o" ;; hevc) o="-c:v libx265 -preset ultrafast -x265-params aud=1:repeat-headers=1:log-level=error:$o" ;; vp9) m=ivf; o="-c:v libvpx-vp9 -deadline good -cpu-used 5 -row-mt 1 $o" ;; esac
		[ -s $x ] || ( ffmpeg -v error -nostdin -y -f lavfi -i "testsrc2=size=$z:rate=30" -vf "noise=alls=6:allf=t:all_seed=7,format=$(case $n in *-10bit*) echo yuv420p10 ;; *-422) echo yuv422p ;; *-444) echo yuv444p ;; *-gray) echo gray ;; *) echo yuv420p ;; esac)" \
			-frames:v 40 $o -f $m $x.tmp && ffmpeg -v error -nostdin -y -f $m -i $x.tmp -fps_mode passthrough -pix_fmt nv12 -f rawvideo $x.nv12 && ./hw-test ref ${z%x*} ${z#*x} $x.nv12 > $x.ref && mv $x.tmp $x; rm -f $x.nv12 ) &
		j=$((j + 1)); [ $((j % 6)) != 0 ] || wait
	done <<< "$FEATURES"; wait
	while read -r k c n z o; do
		[ -n "$k" ] || continue; [ $# = 0 ] || [[ " $* " == *" $c "* ]] || continue
		x=feat/$c-$n; [ -s $x ] || { echo "FAIL $c $n: no clip"; bad=1; continue; }
		if [ $k = ok ]; then t "$n" $c $x; continue; fi
		q=$(timeout 20 ./hw-test "$dev" $c $x | tail -1)
		if [ -z "$q" ] || [[ $q == OK* ]]; then echo "FAIL $c $n: not refused: ${q:-hangs}"; bad=1; else echo "PASS $c $n: refused: $q"; fi
		t "after $n" $c feat/$c-plain
	done <<< "$FEATURES"
	# The firmware wants hidden frames twice. If a bitstream buffer gets lost each time, this runs out of them.
	x=feat/vp9-altref; [ ! -s $x ] || [[ " $* " != *" vp9 "* ]] || { t "hidden frames, 8 videos" vp9 $x $x $x $x $x $x $x $x; t "hidden frames and seeks" vp9 $x@7! $x@18! $x@19= $x@20! $x@33! $x@2! $x $x; }
}
FEATURES='
ok h264 plain 640x480 bframes=2
ok h264 baseline 640x480 bframes=0:cabac=0:8x8dct=0:weightp=0
ok h264 slices 640x480 slices=8:bframes=2
ok h264 refs16 640x480 ref=16:bframes=2:b-adapt=0
ok h264 pyramid 640x480 bframes=8:b-adapt=0:b-pyramid=normal:weightb=1:weightp=2:ref=5
ok h264 interlaced 640x480 tff=1:bframes=2
ok h264 interlaced-1080 1920x1080 bff=1:bframes=2
ok h264 opengop 640x480 open-gop=1:keyint=12:bframes=3:b-adapt=0
ok h264 matrices 640x480 cqm=jvt:8x8dct=1
ok h264 intra 640x480 keyint=1
ok h264 refresh 640x480 intra-refresh=1:keyint=20:bframes=0
ok h264 constrained 640x480 constrained-intra=1:bframes=2
ok h264 nodeblock 640x480 no-deblock=1
ok h264 lowqp 1280x720 qp=4
ok h264 small 64x64 bframes=2
ok h264 qcif 176x144 bframes=2
ok h264 2560 2560x1440 bframes=2
no h264 high-10bit 640x480 bframes=2
no h264 high-422 640x480 bframes=2
no h264 high-444 640x480 bframes=2
ok hevc plain 640x480 bframes=2
ok hevc slices 640x480 slices=4:bframes=2
ok hevc ctu16 640x480 ctu=16:max-tu-size=16
ok hevc ctu32 640x480 ctu=32
ok hevc tools 640x480 ctu=64:rect=1:amp=1:tskip=1:sao=1:weightb=1:weightp=1:bframes=4:ref=4:tu-inter-depth=3:tu-intra-depth=3
ok hevc nowpp 640x480 wpp=0:sao=0:deblock=0
ok hevc matrices 640x480 scaling-list=default
ok hevc opengop 640x480 open-gop=1:keyint=12:bframes=3:b-adapt=0
ok hevc intra 640x480 keyint=1
ok hevc lossless 640x480 lossless=1
ok hevc small 64x64 ctu=16:max-tu-size=16
ok hevc 2560 2560x1440 bframes=2
no hevc main-422 640x480 bframes=2
ok vp9 plain 640x480 -b:v 2M
ok vp9 altref 640x480 -b:v 1M -lag-in-frames 16 -auto-alt-ref 1 -arnr-strength 4
ok vp9 tiles 1920x1080 -b:v 4M -tile-columns 2 -tile-rows 1
ok vp9 lossless 640x480 -lossless 1
ok vp9 resilient 640x480 -b:v 2M -error-resilient 1 -frame-parallel 1
ok vp9 small 64x64 -b:v 200k
ok vp9 2560 2560x1440 -b:v 6M -deadline realtime -cpu-used 8
no vp9 p2-10bit 640x480 -b:v 2M
no vp9 p1-444 640x480 -b:v 2M
'
w=${1:-}; shift; [ $# -gt 0 ] || set -- h264 hevc vp9
case $w in clips) clips; exit ;; run) run "$@" ;; old) old ;; crop) crop "$@" ;; comp) comp "$@" ;; features) features "$@" ;; *) echo "clips, run, old, crop, comp or features"; exit 2 ;; esac
[ $bad = 0 ] && echo "ALL PASS" || echo "SOMETHING FAILED"; exit $bad
