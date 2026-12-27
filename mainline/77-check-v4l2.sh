#!/bin/bash
# WSL, root. The decoder as /dev/videoN (video-decode/vdec/pad_vdec_v4l2.c), on this PC: builds it and the V4L2 core for two kernels, the tablet's
# and one with memory, lock and sleep checking, then lets a program play made-up videos on a pretend decoder in emulators: directly, and through the hardware part
# (pad_vdec_hw.c, pad_vdec_mem.c) with modelled registers, real interrupts and the tablet's address windows.
# About 3 minutes; "77-check-v4l2.sh direct" (1) or "... hw" (2) does one half (not both at the same time: same build folder).
# First time only: build the checking kernel with "77-check-v4l2.sh kernel" (a few minutes).
set -euo pipefail
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin
H=${H:-/mnt/c/mpad26/MotoPadArch/mainline}; W=${W:-/build/mainline}; D=$W/v4l2; B=$W/build-check; T=$(mktemp -d); trap 'rm -rf $T' EXIT
M='mc videodev v4l2-mem2mem videobuf2-common videobuf2-memops videobuf2-v4l2 videobuf2-dma-contig'
bad() { echo "FAIL $1"; exit 1; }
if [ "${1:-}" = kernel ]; then
	mkdir -p $B; cd $W/linux; make -s O=$B ARCH=arm64 LLVM=1 KCONFIG_ALLCONFIG=$H/video-decode/check-kernel.config allnoconfig
	nice make -s -j10 O=$B ARCH=arm64 LLVM=1 Image modules_prepare modules; exit
fi
[ -e $B/arch/arm64/boot/Image ] || bad "no checking kernel: run '$0 kernel' first"
mkdir -p $D
build() { # name, kernel
	local V=$D/$1-media P=$D/$1; mkdir -p $V
	if [ ! -e $V/.done ] || [ $2/Module.symvers -nt $V/.done ]; then rm -rf $V; mkdir -p $V; cp -r $W/vmod/{Kbuild,mc,v4l2,vb2} $V/; find $V -name '*.o' -delete; make -s -C $2 ARCH=arm64 LLVM=1 M=$V modules > $V/log 2>&1 && touch $V/.done || { tail -20 $V/log; return 1; }; fi
	rm -rf $P; cp -r $H/video-decode/vdec $P; cp $H/video-decode/vcp-start/vcp_*.h $P/
	make -s -C $2 ARCH=arm64 LLVM=1 M=$P W=1 KBUILD_EXTRA_SYMBOLS=$V/Module.symvers modules > $P/log 2>&1 || { cat $P/log; return 1; }
	if grep -E 'warning|undefined' $P/log; then return 1; fi
	mkdir -p $T/$1/{bin,proc,sys,dev}; cp $(find $W/qemu/rd $W/dl-busybox -name 'busybox*' -type f | head -1) $T/$1/bin/busybox
	for m in $M; do cp $V/$m.ko $T/$1/; done; cp $P/pad_vdec_{core,v4l2,hw_lib,fake}.ko $T/$1/
}
build tablet $W/build & a=$!; build check $B & b=$!; wait $a || bad "build for the tablet's kernel"; wait $b || bad "build for the checking kernel"
[ "$(modinfo -F vermagic $D/tablet/pad_vdec_v4l2.ko)" = "$(modinfo -F vermagic $W/crash/pad_crash.ko)" ] || bad vermagic; echo "PASS clean builds"
aarch64-linux-gnu-gcc -O1 -static -pthread -Wall -Wextra -Werror -o $T/t $H/video-decode/vdec/v4l2-test.c
cat > $T/init <<'I'
#!/bin/busybox sh
b() { /bin/busybox "$@"; }
b mount -t proc proc /proc; b mount -t sysfs sysfs /sys; b mount -t devtmpfs dev /dev
P=/sys/module/pad_vdec_fake/parameters; read -r L < /proc/cmdline; MODE=${L##*padmode=}; MODE=${MODE%% *}; HW=${L##*padhw=}; HW=${HW%% *}; MODE="$MODE hw=$HW"
for m in mc videodev videobuf2-common videobuf2-memops videobuf2-v4l2 videobuf2-dma-contig v4l2-mem2mem pad_vdec_core pad_vdec_v4l2 pad_vdec_hw_lib; do b insmod /$m.ko || b echo "FAIL insmod $m"; done
if [ $HW = 2 ]; then	# the worst start: no life sign, and it does not stop either
	b insmod /pad_vdec_fake.ko hw=1 noready=1 nostop=1 2>/dev/null && b echo "FAIL started" || b echo "v4l2-test: refused: neither starts nor stops"
	b insmod /pad_vdec_fake.ko hw=1 2>/dev/null && b echo "FAIL started again" || b echo "v4l2-test: refused: second start"
	b rmmod pad_vdec_hw_lib && b rmmod pad_vdec_v4l2 && b rmmod pad_vdec_core && b echo "unload: ok"; b dmesg | b grep -aE 'pad-vdec|BUG|WARNING|Oops|Call trace'; b echo TEST-END; b poweroff -f
fi
left() { b cat /sys/module/pad_vdec_v4l2/parameters/buffers; }
read -r I < /proc/cmdline; I=${I##*padidle=}; b echo ${I%% *} > /sys/module/pad_vdec_core/parameters/idle_ms
b insmod /pad_vdec_fake.ko mode=$MODE; case "$MODE" in 2*) /t ahead ;; *) /t ;; esac; b sleep 1
b echo "v4l2-test: driver mistakes $(b cat $P/bad), stops $(b cat $P/deaths)"; b echo "v4l2-test: idle stops: $(b cat $P/rests)"; b rmmod pad_vdec_fake
b echo "v4l2-test: buffers not given back: $(left)"
b insmod /pad_vdec_fake.ko mode=$MODE; /t die; b echo "v4l2-test: after a hang: driver mistakes $(b cat $P/bad), stops $(b cat $P/deaths), leaked $(b cat /sys/module/pad_vdec_v4l2/parameters/leaked)"; b rmmod pad_vdec_fake
b echo "v4l2-test: after a hang, buffers not given back: $(left)"
if [ $HW = 1 ]; then
	b insmod /pad_vdec_fake.ko noready=1 mode=$MODE 2>/dev/null && b echo "FAIL started without firmware" || b echo "v4l2-test: refused: firmware does not start"
	b insmod /pad_vdec_fake.ko mode=$MODE; b cat /proc/interrupts | b grep -c pad-vdec | b sed 's/^/v4l2-test: its interrupts: /'
	if [ -e /sys/power/pm_test ]; then	# everything but the last step: devices and power domains really go off
		b echo platform > /sys/power/pm_test; b echo 1 > /sys/module/suspend/parameters/pm_test_delay; b echo 600000 > /sys/module/pad_vdec_core/parameters/idle_ms
		/t hold & b sleep 2; b echo freeze 2>/dev/null > /sys/power/state && b echo "FAIL slept with a video open" || b echo "v4l2-test: sleep refused: a video is open"; wait
		b echo freeze > /sys/power/state && b echo "v4l2-test: slept with the firmware idle" || b echo "FAIL no sleep"
		/t one; b echo freeze > /sys/power/state && /t one; b echo "v4l2-test: after sleeping: naps $(b cat $P/naps), driver mistakes $(b cat $P/bad)"
	fi; b rmmod pad_vdec_fake
fi
b echo 600000 > /sys/module/pad_vdec_core/parameters/idle_ms	# or it is found out before the videos start
b insmod /pad_vdec_fake.ko mode=$MODE nostop=1; /t die; b echo "v4l2-test: cannot be stopped: leaked $(b cat /sys/module/pad_vdec_v4l2/parameters/leaked)"; b rmmod pad_vdec_fake
[ $(left) -gt 0 ] && b echo "v4l2-test: its buffers were kept, as it must be: $(left)"
b rmmod pad_vdec_hw_lib && b rmmod pad_vdec_v4l2 && b rmmod pad_vdec_core && b echo "unload: ok"; b dmesg | b grep -aE 'BUG|WARNING|Oops|Call trace|FAIL|fake firmware' ; b echo TEST-END; b poweroff -f
I
chmod +x $T/init
for k in tablet check; do cp $T/t $T/init $T/$k/; (cd $T/$k && find . | cpio -o -H newc --quiet) > $T/$k.cpio; done
q() { # name, kernel, processors, mode, 1: through the hardware part, memory
	local t=$T/$1-$3-$4-$5; qemu-system-aarch64 -M virt,gic-version=3,dumpdtb=$t.dtb -cpu cortex-a76 -smp $3 -m $6 -nographic > /dev/null 2>&1
	dtc -q -I dtb -O dts $t.dtb > $t.dts; cat >> $t.dts <<'N'
/ { padpd: power-controller { compatible = "mediatek,mt6835-power-controller"; #power-domain-cells = <1>; phandle = <0xf001>; };
    padck: clock-controller { compatible = "mediatek,mt6835-topckgen"; #clock-cells = <1>; phandle = <0xf002>; }; };
N
	dtc -q -I dts -O dtb $t.dts > $t.dtb
	timeout ${LIMIT:-180} qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp $3 -m $6 -dtb $t.dtb -nographic -no-reboot -kernel $2/arch/arm64/boot/Image -initrd $T/$1.cpio \
	-append "console=ttyAMA0 slub_debug=FZPU quiet loglevel=5 no_console_suspend ${EXTRA:-} oops=panic panic=-1 padmode=$4 padhw=$5 padidle=$([ $1 = check ] && echo 1 || echo 100) " < /dev/null 2>&1 | tr -d '\r' > $D/$1-$3-$4-$5.log || true; }
# what to run: "direct" (the V4L2 part alone), "hw" (through pad_vdec_hw.c, 8 GB: the tablet's own address windows), nothing: both
RUNS=; for w in ${1:-direct hw}; do case $w in
direct) RUNS="$RUNS tablet-4-0-0 tablet-4-2-0 check-2-0-0 check-2-2-0" ;; hw) RUNS="$RUNS tablet-4-0-1 tablet-4-2-1 check-2-0-1 check-2-2-1 check-2-0-2" ;; esac; done
[ -z "${ONLY:-}" ] || RUNS=$ONLY
for r in $RUNS; do IFS=- read -r k c m h <<< "$r"; [ $k = tablet ] && K=$W/build-qemu || K=$B; M=1536M; [ $h = 0 ] || M=2G; [ $k$h != tablet1 ] || M=8G; q $k $K $c $m $h $M & done; wait
R=0
for r in $RUNS; do L=$D/$r.log; echo "-- $r (kernel, processors, frame mode, hardware part)"; f=0
	grep -aE 'v4l2-test: (FAIL|finished|driver|buffers|after|cannot|its|refused|idle|sle)|unload|FAIL|BUG|WARNING:' $L || true
	grep -aq TEST-END $L || { echo "did not finish"; f=1; }
	! grep -aqE 'BUG|WARNING:|Oops|Call trace|FAIL|INFO: (task|rcu)|possible (circular|recursive)|suspicious' $L || f=1
	case $r in *-2) ! grep -aqE 'BUG|WARNING:|Oops|Call trace|FAIL' $L && grep -aq 'refused: neither starts nor stops' $L && grep -aq 'refused: second start' $L && grep -aq 'could not be stopped before' $L && grep -aq 'NOT stopped' $L && grep -aq 'unload: ok' $L || f=1
		[ $f = 0 ] && echo "PASS $r" || { echo "FAIL $r, see $L"; R=1; }; continue ;; esac
	[ "$(grep -ac 'v4l2-test: finished, .* 0 failed' $L)" = 3 ] && grep -aq 'finished, 19 passed' $L && grep -aq 'driver mistakes 0, stops 0' $L && grep -aq 'after a hang: driver mistakes 0, stops 1, leaked N' $L || f=1
	grep -aq 'test: buffers not given back: 0' $L && grep -aq 'hang, buffers not given back: 0' $L && grep -aq 'leaked Y' $L && grep -aq 'were kept' $L && grep -aq 'unload: ok' $L || f=1
	case $r in *-1) grep -aq 'refused: firmware does not start' $L && grep -aq 'interrupts: 5' $L && [ "$(sed -n 's/.*idle stops: //p' $L)" -ge $([ ${r%%-*} = check ] && echo 5 || echo 2) ] || f=1 ;; esac
	case $r in tablet*-1) grep -aq 'sleep refused: a video' $L && grep -aq 'slept with the firmware idle' $L && grep -aq 'naps 0, driver mistakes 0' $L && [ "$(grep -ac 'after sleep: a video' $L)" = 2 ] || f=1 ;; esac
	[ $f = 0 ] && echo "PASS $r" || { echo "FAIL $r, see $L"; R=1; }; done
[ $R = 0 ] && echo "ALL PASS"; exit $R
