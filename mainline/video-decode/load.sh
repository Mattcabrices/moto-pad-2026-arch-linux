#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# On the tablet, as root, next to the modules from build.sh: load the decoder and make /dev/videoN.
#   load.sh           load it    load.sh check   only look whether it could start
#   load.sh off       unload it. "in use" means a video is still open
set -euo pipefail
cd "$(dirname "$(realpath "$0")")"
case ${1:-run} in
off) rmmod pad_vdec_mt6835 pad_vdec_hw_lib pad_vdec_v4l2 pad_vdec_core; exit ;;
run|check) ;;
*) sed -n 4,5p "$0"; exit 2 ;;
esac
[ ! -d /sys/module/pad_vdec_mt6835 ] || { echo "already loaded"; exit; }
for m in mc videodev videobuf2-common videobuf2-memops videobuf2-v4l2 videobuf2-dma-contig v4l2-mem2mem pad_vdec_core pad_vdec_v4l2 pad_vdec_hw_lib; do
	[ -d /sys/module/${m//-/_} ] || insmod $m.ko
done
if [ "${1:-run}" = check ]; then	# the check never stays loaded, so insmod always reports an error
	insmod pad_vdec_mt6835.ko 2>/dev/null || true; dmesg | grep -a "pad-v" | tail -4; exit
fi
insmod pad_vdec_mt6835.ko mode=run
for v in /sys/class/video4linux/video*; do [ "$(cat $v/name)" != pad-vdec ] || echo "decoder: /dev/${v##*/}"; done
