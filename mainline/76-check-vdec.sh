#!/bin/bash
# WSL, root. The decoder driver's protocol layer (video-decode/vdec): compares every structure offset with Lenovo's own module, builds for the
# flashed kernel, and runs it in an emulator against a pretend firmware that also misbehaves in every way listed. Under a minute.
set -euo pipefail
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin
H=${H:-/mnt/c/mpad26/MotoPadArch/mainline}; W=${W:-/build/mainline}; D=$W/vdec; T=$(mktemp -d); trap 'rm -rf $T' EXIT
bad() { echo "FAIL $1"; exit 1; }
rm -rf $D; cp -r $H/video-decode/vdec $D; cp $H/video-decode/vcp-start/vcp_*.h $D/; cd $D
cc -Wall -Wextra -Werror -o $T/l layout.c; $T/l > $T/all; grep -v = $T/all | sort -u > $T/mine
N=$(grep -oE '^[a-z_0-9]+' $T/mine | sort -u); python3 $H/video-decode/read-btf.py $W/btf/mtk-vcodec-dec-v1.btf $N > $T/raw
awk '/^#/{next} / size /{s=$1; print s, "size", $3; next} /NOT HERE/{print; next} s!="mtk_video_fmt" && s!="mtk_codec_framesizes" && /^ +[0-9]+ /{print s, $1}' $T/raw | sort -u > $T/theirs
diff $T/mine $T/theirs || bad "layout differs from Lenovo's module"; echo "PASS layout: $(wc -l < $T/mine) offsets and sizes equal Lenovo's"
for w in IPI SET_PARAM INPUT_DRIVEN VDEC_ MEM_TYPE FMT_; do python3 $H/video-decode/read-btf.py $W/btf/mtk-vcodec-dec-v1.btf --enums $w; done | tr ' ' '\n' | grep = | sort -u > $T/nums
grep = $T/all | while read -r l; do grep -qxF "$l" $T/nums || echo "$l"; done > $T/wrong; [ ! -s $T/wrong ] || { cat $T/wrong; bad "numbers differ from Lenovo's module"; }
echo "PASS numbers: $(grep -c = $T/all) message, parameter and codec numbers equal Lenovo's"
make -s -C $W/build ARCH=arm64 LLVM=1 M=$D W=1 KBUILD_EXTRA_SYMBOLS=$W/vmod/Module.symvers modules > $D/log 2>&1 || { cat $D/log; exit 1; }
if grep -E 'warning|undefined' $D/log; then bad "build is not clean"; fi
[ "$(modinfo -F vermagic pad_vdec_core.ko)" = "$(modinfo -F vermagic $W/crash/pad_crash.ko)" ] || bad vermagic; echo "PASS clean build, same kernel as on the tablet"
mkdir -p $T/rd/{bin,proc}; cp $(find $W/qemu/rd $W/dl-busybox -name 'busybox*' -type f | head -1) $T/rd/bin/busybox; cp pad_vdec_core.ko pad_vdec_sim.ko $T/rd/
cat > $T/rd/init <<'I'
#!/bin/busybox sh
b() { /bin/busybox "$@"; }
b mount -t proc proc /proc; b insmod /pad_vdec_core.ko; b insmod /pad_vdec_sim.ko; b rmmod pad_vdec_core && b echo "unload: ok"; b echo TEST-END; b poweroff -f
I
chmod +x $T/rd/init; (cd $T/rd && find . | cpio -o -H newc --quiet) > $T/rd.cpio
q() { timeout 50 qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp $1 -m 1G -nographic -no-reboot -kernel $W/build-qemu/arch/arm64/boot/Image \
	-initrd $T/rd.cpio -append "console=ttyAMA0 slub_debug=FZPU quiet loglevel=7" < /dev/null 2>&1 | tr -d '\r' > $D/qemu-$1.log || true; }
q 1 & q 4 & wait
for c in 1 4; do L=$D/qemu-$c.log; echo "-- $c processor(s)"; grep -aE 'pad-vdec-test|unload|BUG|WARNING:|Oops|Call trace' $L | sed 's/.*pad-vdec-test: //'
	grep -aq TEST-END $L || bad "did not finish"; ! grep -aqE 'BUG|WARNING:|Oops|Call trace|FAIL' $L || bad "see above"
	grep -aq 'finished, 19 passed, 0 failed' $L && grep -aq 'unload: ok' $L || bad "not all tests ran"; done
echo "ALL PASS"
