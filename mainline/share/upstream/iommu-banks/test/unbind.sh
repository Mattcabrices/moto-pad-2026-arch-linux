# Unbinds the driver three times from a device that has only the registers of an MT8195 infra IOMMU, without ("old") and with the patch ("new").
# Needs: an arm64 build tree with CONFIG_MTK_IOMMU=m and KASAN (B), a git tree with mainline (W/send), a static busybox (BB). The lookup of the
# pericfg registers is stubbed in both, as the test kernel has no syscon; it is only used when a device attaches.
exec 2>&1; export LC_ALL=C PATH=/usr/local/bin:/usr/bin:/bin; W=/build/mainline; B=$W/build-iocheck; T=/tmp/bkm; rm -rf $T; mkdir -p $T; cd $T; BB=/tmp/bt/bin/busybox
qemu-system-aarch64 -M virt,gic-version=3,dumpdtb=$T/v.dtb -cpu cortex-a76 -smp 2 -m 1G -nographic >/dev/null 2>&1; dtc -q -I dtb -O dts v.dtb > v.dts
python3 - <<'P'
s=open('/tmp/bkm/v.dts').read(); i=s.rindex('};')
irq=' '.join('<0 %d 4>,'%(100+n) for n in range(5)).rstrip(',')
s=s[:i]+'''	pericfg@a100000 { compatible = "mediatek,mt8195-pericfg_ao", "syscon"; reg = <0x0 0xa100000 0x0 0x1000>; };
	iommu@7f000000 { compatible = "mediatek,mt8195-iommu-infra"; reg = <0x0 0x7f000000 0x0 0x5000>; #iommu-cells = <1>; interrupts = %s; };
};
'''%irq
open('/tmp/bkm/n.dts','w').write(s)
P
dtc -q -I dts -O dtb n.dts > n.dtb || exit 1
for v in old new; do mkdir -p $v/m $v/rd/{bin,proc,sys,dev}; git -C $W/send show a79543c10:drivers/iommu/mtk_iommu.c > $v/m/mtk_iommu.c; [ $v = old ] || python3 - $T/new/m/mtk_iommu.c <<'P'
import sys
p=sys.argv[1]; s=open(p).read(); a='devm_kmalloc(dev, banks_num * sizeof(*data->bank), GFP_KERNEL)'; assert s.count(a)==1; open(p,'w').write(s.replace(a,'devm_kcalloc(dev, banks_num, sizeof(*data->bank), GFP_KERNEL)'))
P
sed -i 's/data->pericfg = syscon_regmap_lookup_by_compatible(p);/data->pericfg = NULL; \/* test only *\//' $v/m/mtk_iommu.c; grep -c 'test only' $v/m/mtk_iommu.c; echo 'obj-m := mtk_iommu.o' > $v/m/Kbuild; make -s -C $B ARCH=arm64 LLVM=1 M=$T/$v/m modules KBUILD_MODPOST_WARN=1 2>&1 | grep -E "error|warning: .*mtk" ; cp $v/m/mtk_iommu.ko $(find $B -name 'mtk-smi.ko' | head -1) $v/rd/; cp $BB $v/rd/bin/
cat > $v/rd/init <<'I'
#!/bin/busybox sh
b=/bin/busybox; $b mount -t proc p /proc; $b mount -t sysfs s /sys; $b insmod /mtk-smi.ko; $b insmod /mtk_iommu.ko || echo "NO MODULE"; $b sleep 1
D=/sys/bus/platform/drivers/mtk-iommu; $b ls $D | $b grep 7f000000 || echo "NOT BOUND"
for i in 1 2 3; do echo "ROUND $i"; echo 7f000000.iommu > $D/unbind; echo 7f000000.iommu > $D/bind; done; echo TEST-END; $b poweroff -f
I
chmod +x $v/rd/init; (cd $v/rd && find . | cpio -o -H newc --quiet) > $v/rd.cpio
timeout 60 qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 2 -m 1G -nographic -no-reboot -dtb n.dtb -kernel $B/arch/arm64/boot/Image -initrd $v/rd.cpio -append "console=ttyAMA0 slub_debug=P mem=960M" 2>&1 | tr -d '\r' > $v/out & done; wait
for v in old new; do echo "=== $v"; grep -aE "7f000000|NO MODULE|NOT BOUND|ROUND|WARNING|BUG|Trying|pc :|devm_free|mtk_iommu_remove|TEST-END|panic|unknown symbol" $v/out | cut -c1-150 | head -24; done
