#!/bin/bash
# WSL, root. The video decoder drivers written for mainline (share/upstream/vdec-rfc), on this PC: the unchanged sources from /build/mainline/linux-up in emulators with
# memory, lock, DMA and sleep checking, against modelled registers and a pretend firmware (video-decode/upstream-test). Needs /build/mainline/build-upcheck. About a minute.
# talk-0 (not in the default list): the firmware never stops asking while a video is closed.
# SRC=DIR takes the drivers from another tree. With IOMMU=1, gone-0: the first user of the IOMMU goes and comes back, reuse-0: page tables are freed while the hardware may still walk them, reuse-1: also while the IOMMU is about to be switched off, badhyp-0: the first update of the hypervisor's copy fails, the later ones for each buffer do not; NOBIND=1 gone-1: the IOMMU driver fails to start.
# IOMMU=1: with the real IOMMU and SMI drivers in between, on a model that loses its registers with the power. Needs /build/mainline/build-iocheck.
set -euo pipefail
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin
H=/mnt/c/mpad26/MotoPadArch/mainline; W=/build/mainline; L=${SRC:-$W/linux-up}; B=$W/build-upcheck; [ -z "${IOMMU:-}" ] || B=$W/build-iocheck; D=$W/${IOMMU:+io-}upcheck${TAG:-}; DTS=test${IOMMU:+-iommu}.dtsi; T=$(mktemp -d); trap 'rm -rf $T' EXIT
rm -rf $D; mkdir -p $D/m $T/r/{bin,proc,sys,dev}
for f in $H/video-decode/upstream-test/* $H/video-decode/vdec/{vdec_msg,fake_stream}.h $H/video-decode/vcp-start/vcp_layout.h; do tr -d '\r' < $f > $D/m/${f##*/}; done
cp $L/drivers/remoteproc/mtk_vcp.c $L/drivers/mailbox/mtk-vcp-mailbox.c $L/drivers/media/platform/mediatek/vcp-vdec/*.[ch] $D/m/
[ -z "${IOMMU:-}" ] || cp $L/drivers/iommu/mtk_iommu.c $L/drivers/memory/mtk-smi.c $D/m/
sed -i 's/VDEC_IDLE_MS\t\t3000/VDEC_IDLE_MS\t\t100/' $D/m/mtk_vcp_vdec_fw.c		# the only change
[ -z "${NOBIND:-}" ] || sed -i 's/ret = component_master_add_with_match(dev, &mtk_iommu_com_ops, match);/ret = -ENOMEM;/' $D/m/mtk_iommu.c
make -s -C $B ARCH=arm64 LLVM=1 ${IOMMU:+REAL=1} M=$D/m modules > $D/log 2>&1 || { grep -E 'error|undefined|warning' $D/log | head -30; echo "FAIL build"; exit 1; }
! grep -E 'warning|undefined' $D/log || { echo "FAIL warnings"; exit 1; }
aarch64-linux-gnu-gcc -O1 -static -pthread -Wall -Wextra -Werror -o $T/r/t $D/m/v4l2-test.c
cp $(find $W/qemu/rd $W/dl-busybox -name 'busybox*' -type f | head -1) $T/r/bin/busybox
for m in mc videodev v4l2-mem2mem videobuf2-common videobuf2-memops videobuf2-v4l2 videobuf2-dma-contig; do cp $(find $B/drivers -name $m.ko) $T/r/ 2>/dev/null || true; done
cp $D/m/*.ko $T/r/
[ ! -e $W/v4lc.tgz ] || tar -C $T/r -xzf $W/v4lc.tgz		# v4l2-compliance and its libraries, copied from the tablet
cat > $T/r/init <<'I'
#!/bin/busybox sh
b() { /bin/busybox "$@"; }
b mount -t proc proc /proc; b mount -t sysfs sysfs /sys; b mount -t devtmpfs dev /dev; b mount -t debugfs d /sys/kernel/debug
P=/sys/module/fake_vcp/parameters; read -r L < /proc/cmdline; MODE=${L##*padmode=}; MODE=${MODE%% *}; WHAT=${L##*padwhat=}; WHAT=${WHAT%% *}
say() { b echo "v4l2-test: $*"; }; set_() { b echo $2 > $P/$1; }; get() { b cat $P/$1; }
load() { b insmod /mtk-vcp-vdec.ko; b sleep ${1:-1}; [ -e /dev/video0 ]; }
for m in mc videodev videobuf2-common videobuf2-memops videobuf2-v4l2 videobuf2-dma-contig v4l2-mem2mem; do [ ! -e /$m.ko ] || b insmod /$m.ko || b echo "FAIL insmod $m"; done
b insmod /fake_vcp.ko mode=$MODE $([ $WHAT != badhyp ] || b echo badhyp=1); [ ! -e /mtk_iommu.ko ] || { b insmod /mtk-smi.ko; b insmod /mtk_iommu.ko; b sleep 1; [ -e /sys/class/iommu/mtk-iommu.0x000000001e802000 ] || [ $WHAT$MODE = gone1 ] || { say "FAIL no IOMMU"; b cat /sys/kernel/debug/devices_deferred; }; }; b insmod /mtk-vcp-mailbox.ko; b insmod /mtk_vcp.ko
case $WHAT in
main|random)
	[ ! -e /mtk_iommu.ko ] || { set_ display 1; set_ display 0; [ $MODE = 0 ] || set_ display 1; }
	load || { say "FAIL no video device"; b cat /sys/kernel/debug/devices_deferred; b dmesg | b tail -20; }; case $MODE in 2) A=ahead ;; *) A=paired ;; esac; /t $A $WHAT; b sleep 1
	[ ! -e /mtk_iommu.ko ] || { b rmmod mtk-vcp-vdec; [ $MODE = 0 ] || set_ display 0; b sleep 1; say "IOMMU power losses $(get iommu_naps)"; load; }
	say "driver mistakes $(get bad), stops $(get deaths), idle stops $(get rests)" ;;
gone)
	G=$(b ls /sys/kernel/iommu_groups | b wc -l)
	if [ $MODE = 1 ]; then [ $G = 0 ] && say "ok: no groups left behind" || say "FAIL $G groups left behind"
	else set_ display 1; set_ display 0; set_ display 2; b sleep 1; say "groups $G, then $(b ls /sys/kernel/iommu_groups | b wc -l)"; set_ display 3; set_ display 1 && say "ok: the display is back"; set_ display 0; load && /t one "after the display came back"; fi; say "driver mistakes $(get bad)" ;;
badhyp)
	load && /t one "after a refused first update"; b dmesg | b grep -q "hypervisor pgtable update failed" && say "ok: update failed"; say "driver mistakes $(get bad)" ;;
reuse)
	set_ display 1; set_ reuse 0 && set_ reuse 1 && { [ $MODE = 0 ] || set_ reuse 2; } && say "ok: tables freed twice"; set_ display 0; say "driver mistakes $(get bad)" ;;
talk)
	load; set_ talk 1; /t one "while the firmware never stops asking" > /o & T=$!; i=0; while [ -e /proc/$T/stat ] && [ $i -lt 14 ]; do b sleep 1; i=$((i+1)); done; [ $(get asked) -gt 100 ] || say "FAIL asked $(get asked)"
	[ ! -e /proc/$T/stat ] && say "ok: closed while it asked" || { say "FAIL stuck in close: $(b cat /proc/$T/stack | b head -4 | b tr '\n' ' ')"; }
	say "asked $(get asked)"; set_ talk 0; b sleep 1; b sed "s/PASS/played/;s/FAIL/slow, as expected:/" /o; /t one "after that"; say "driver mistakes $(get bad)" ;;
comp)
	set_ noav1 1 1; load; /usr/bin/v4l2-compliance -d /dev/video0; say "driver mistakes $(get bad)" ;;
odd)
	set_ noready 1; load 7 && say "FAIL started without firmware" || say "ok: firmware does not start: no video device"; b rmmod mtk-vcp-vdec; set_ noready 0
	load && /t one "after a failed start"; b rmmod mtk-vcp-vdec && load && /t one "driver loaded again"; b rmmod mtk_vcp 2>/dev/null && say "FAIL VCP driver unloaded" || say "ok: the VCP driver stays"
	b echo 1 > /sys/class/remoteproc/remoteproc0/state 2>/dev/null; say "remoteproc: $(b cat /sys/class/remoteproc/remoteproc0/state)"
	/t die; b sleep 1; /t one "after a hang"; say "stops $(get deaths)"
	set_ noflush 1; /t one "with a refused flush" | b sed 's/PASS/played/'; set_ noflush 0; b sleep 1; [ $(get deaths) = 2 ] && say "ok: stopped after a refused flush"; /t one "after a refused flush"
	set_ badmsg 1; /t one "x" | b grep -q PASS || say "ok: error after a bad message"; b sleep 1; [ $(get deaths) = 3 ] && /t one "after a bad message"
	b echo platform > /sys/power/pm_test; b echo 1 > /sys/module/suspend/parameters/pm_test_delay
	/t hold & b sleep 2; b echo freeze 2>/dev/null > /sys/power/state && say "FAIL slept with a video open" || say "ok: sleep refused while a video is open"; wait
	/t one "after a refused sleep"; b echo freeze > /sys/power/state && say "ok: slept" || say "FAIL no sleep"; /t one "after sleep"; b echo freeze > /sys/power/state; /t one "after another sleep"
	b sleep 1; set_ nostop 1; /t die; b sleep 1; /t one "x" | b grep -q PASS && say "FAIL works with a firmware that does not stop" || say "ok: refused after a firmware that does not stop"
	b rmmod mtk-vcp-vdec && say "ok: unloaded"; say "driver mistakes $(get bad)" ;;
esac
[ $WHAT$MODE = gone1 -o $WHAT = reuse -o $WHAT = badhyp ] && say "ok: unloaded" || [ $WHAT = odd ] || { b rmmod mtk-vcp-vdec && say "ok: unloaded"; }
b dmesg | b grep -aE 'BUG|WARNING|Oops|Call trace|FAIL|DMA-API|mtk-vcp|remoteproc|vcodec|fake firmware' ; b echo TEST-END; b poweroff -f
I
chmod +x $T/r/init; (cd $T/r && find . | cpio -o -H newc --quiet) > $T/rd
qemu-system-aarch64 -M virt,gic-version=3,dumpdtb=$T/v.dtb -cpu cortex-a76 -smp 4 -m 2G -nographic > /dev/null 2>&1; dtc -q -I dtb -O dts $T/v.dtb > $T/v.dts
GIC=$(sed -n 's/^\tinterrupt-parent = <\(0x[0-9a-f]*\)>.*/\1/p' $T/v.dts | head -1); sed "s/<GIC>/<$GIC>/" $D/m/$DTS >> $T/v.dts; dtc -q -I dts -O dtb $T/v.dts > $D/v.dtb
q() { local n=$1-$2; timeout 170 qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp ${3:-2} -m 2G -dtb $D/v.dtb -nographic -no-reboot -kernel $B/arch/arm64/boot/Image -initrd $T/rd \
	-append "console=ttyAMA0 slub_debug=FZPU quiet loglevel=5 no_console_suspend oops=panic panic=-1 fw_devlink=off padwhat=$1 padmode=$2 " < /dev/null 2>&1 | tr -d '\r' > $D/$n.log || true; }
RUNS=${*:-main-0 main-2 random-0 random-2 odd-0 odd-2 comp-0}; for r in $RUNS; do q ${r%-*} ${r#*-} & done; wait
R=0
for n in $RUNS; do f=0; g=$D/$n.log; echo "-- $n"; grep -aE 'v4l2-test: |FAIL|BUG|WARNING:|DMA-API' $g | grep -av 'PASS' || true
	grep -aq TEST-END $g && ! grep -aqE 'BUG|WARNING:|Oops|Call trace|FAIL|DMA-API:.*(leak|not |wrong)|INFO: (task|rcu)|possible (circular|recursive)|suspicious|insmod:' $g && grep -aq 'driver mistakes 0' $g && grep -aq 'ok: unloaded' $g || f=1
	case $n in gone-0) grep -aq 'ok: the display is back' $g && grep -aq 'PASS after the display' $g || f=1 ;; gone-1) grep -aq 'ok: no groups' $g || f=1 ;; badhyp-0) grep -aq 'PASS after a refused' $g && grep -aq 'ok: update failed' $g || f=1 ;; talk-*) grep -aq 'ok: closed while it asked' $g && grep -aq 'PASS after that' $g || f=1 ;; reuse-*) grep -aq 'ok: tables freed twice' $g || f=1 ;; comp*) grep -aE 'fail|warn|Total' $g || true; grep -aq 'Failed: 0,' $g || f=1 ;; main*) grep -aq "finished, $([ $n = main-0 ] && echo 21 || echo 20) passed, 0 failed" $g || f=1 ;; random*) grep -aq 'finished, 4 passed, 0 failed' $g || f=1 ;; *) [ "$(grep -ac 'v4l2-test: ok:' $g)" = 8 ] && [ "$(grep -ac 'v4l2-test: PASS after\|PASS driver loaded' $g)" = 8 ] || f=1 ;; esac
	[ $f = 0 ] && echo "PASS $n" || { echo "FAIL $n, see $g"; R=1; }; done
[ $R = 0 ] && echo "ALL PASS"; exit $R
