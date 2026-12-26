#!/bin/bash
# WSL, root. Builds the co-processor test module (video-decode/vcp-start) for the flashed kernel and tests what can be tested off the tablet:
# layout maths, symbols, and in an emulator with the tablet's memory layout: taking the shared buffer, also when its first places are in use,
# giving it back, refusing on a machine without that address. The secure calls can only be tested on the tablet. Under a minute.
set -euo pipefail
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin
H=${H:-/mnt/c/mpad26/MotoPadArch/mainline}; W=${W:-/build/mainline}; D=$W/vcp-start; T=$(mktemp -d); trap 'rm -rf $T' EXIT
n=0; ok() { echo "PASS $1"; n=$((n+1)); }; bad() { echo "FAIL $1"; exit 1; }
rm -rf $D; cp -r $H/video-decode/vcp-start $D; cd $D
cc -Wall -Wextra -Werror -Wno-unused-function -o $T/t test.c && $T/t > /dev/null && ok "layout maths"
make -s -C $W/build ARCH=arm64 LLVM=1 M=$D W=1 modules > $D/log 2>&1 || { cat $D/log; exit 1; }
if grep -E 'warning|undefined' $D/log; then cat $D/log; bad "build is not clean"; fi
[ "$(modinfo -F vermagic pad_vcp.ko)" = "$(modinfo -F vermagic $W/crash/pad_crash.ko)" ]; ok "clean build, same kernel as on the tablet"
mkdir -p $T/rd/{bin,proc,dev,t}; cp $(find $W/qemu/rd $W/dl-busybox -name 'busybox*' -type f | head -1) $T/rd/bin/busybox; cp pad_vcp.ko $T/rd/; aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -Werror -o $T/rd/same same.c
cat > $T/rd/init <<'I'
#!/bin/busybox sh
b() { /bin/busybox "$@"; }
b mount -t proc proc /proc; b mount -t devtmpfs dev /dev; b mount -t tmpfs -o size=7g t /t
free() { b awk '/MemFree/{print $2}' /proc/meminfo; }
t() { b insmod /pad_vcp.ko mode=memory 2>&1 | b sed 's/^/start: /'; }
if b grep -q fillup /proc/cmdline; then
b dd if=/dev/zero bs=1M count=64 2>/dev/null | b tr '\0' 'x' > /t/seed; i=0
while [ $(free) -gt 900000 ]; do for k in 1 2 3 4; do b cp /t/seed /t/f$i & i=$((i+1)); done; wait; done; b echo "filled $i files, free $(free) kB"
fi
a=$(free); t; t; t; b echo "leak $((a - $(free))) kB"
if [ -e /t/f0 ]; then b printf x | b dd of=/t/f1 bs=1 seek=1 conv=notrunc 2>/dev/null; /same /t/f[0-9]*; b printf y | b dd of=/t/f1 bs=1 seek=9 conv=notrunc 2>/dev/null; /same /t/f1 | b sed "s/^/self-test, /"; fi
b echo TEST-END; b poweroff -f
I
chmod +x $T/rd/init; (cd $T/rd && find . | cpio -o -H newc --quiet) > $T/rd.cpio
q() { timeout ${LIMIT:-90} qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m $1 -nographic -no-reboot -kernel $W/build-qemu/arch/arm64/boot/Image \
	-initrd $T/rd.cpio -append "console=ttyAMA0 init_on_alloc=0 quiet loglevel=7 $3" < /dev/null 2>&1 | tr -d '\r' > $D/qemu-$2.log || true; }
q 8G big "" & q 7300M full fillup & q 2G small "" & wait	# 7300M ends at 0x208400000: the window is near the top and fills up
for m in big full small; do L=$D/qemu-$m.log; grep -aE 'pad-vcp|leak|filled|damaged|BUG|WARNING|Oops|Call trace' $L | sed "s/^/$m: /"
	grep -aq TEST-END $L || bad "$m did not finish"; ! grep -aqE 'BUG|WARNING:|Oops|Call trace' $L || bad "kernel complaint in $m"; done
l() { [ "$(sed -n 's/^leak \(-*[0-9]*\) kB.*/\1/p' $D/qemu-$1.log)" -lt 4000 ]; }
[ $(grep -acE 'shared buffer at 0x00000001e[0-9a-f]{7} \(0\)' $D/qemu-big.log) -ge 3 ] && l big || bad "take and give back"; ok "emulator: take, give back, three times"
grep -aqE '^files damaged: 0 of [1-9]' $D/qemu-full.log && grep -aq 'self-test, files damaged: 1 of 1' $D/qemu-full.log && grep -aqE 'shared buffer at 0x00000001e[0-9a-f]{7} \(0\)' $D/qemu-full.log || bad "full memory"; ok "emulator: memory full of files: finds a place, all data intact"
grep -aq 'shared buffer at 0x0000000000000000 (-6)' $D/qemu-small.log || bad small; ok "emulator: refuses where that address does not exist"
echo "ALL $n PASS"
