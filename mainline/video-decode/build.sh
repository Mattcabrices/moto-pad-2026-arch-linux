#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Builds the decoder driver and the V4L2 core as modules for one kernel. The port's kernel has no media support, so its V4L2 core is built from
# that same source tree, out of tree. Needs clang/LLVM. Touches no device.
#   build.sh KERNEL_SOURCE KERNEL_BUILD OUT
# KERNEL_BUILD: where that kernel was built with O=, the one that runs on the tablet. Result: OUT/modules/*.ko, to be loaded with load.sh.
set -euo pipefail
[ $# = 3 ] || { sed -n 5,6p "$0"; exit 2; }
SRC=$(realpath "$1"); B=$(realpath "$2"); mkdir -p "$3"; OUT=$(realpath "$3"); HERE=$(dirname "$(realpath "$0")")
grep -q mtk_iommu_hyp_sync "$SRC/drivers/iommu/mtk_iommu.c" || { echo "this kernel lacks iommu/0001-*.patch: the decoder would refuse to start"; exit 1; }
rm -rf "$OUT"/{media,vdec,modules}; mkdir -p "$OUT"/{media,vdec,modules}
cp -r "$SRC/drivers/media/mc" "$OUT/media/mc"; cp -r "$SRC/drivers/media/v4l2-core" "$OUT/media/v4l2"; cp -r "$SRC/drivers/media/common/videobuf2" "$OUT/media/vb2"
rm -f "$OUT"/media/*/{Makefile,Kconfig}; tr -d '\r' < "$HERE/media-core.Kbuild" > "$OUT/media/Kbuild"
cp "$HERE"/vdec/* "$HERE"/vcp-start/vcp_*.h "$OUT/vdec/"
mk() { make -s -C "$B" ARCH=arm64 LLVM=1 -j"$(nproc)" "$@" modules; }
mk M="$OUT/media"; mk M="$OUT/vdec" KBUILD_EXTRA_SYMBOLS="$OUT/media/Module.symvers"
for m in "$OUT"/media/*.ko "$OUT"/vdec/pad_vdec_{core,v4l2,hw_lib,mt6835}.ko; do llvm-strip --strip-debug -o "$OUT/modules/${m##*/}" "$m"; done
cp "$HERE/load.sh" "$OUT/modules/"; echo "for $(modinfo -F vermagic "$OUT/modules/pad_vdec_core.ko"):"; ls "$OUT/modules"
