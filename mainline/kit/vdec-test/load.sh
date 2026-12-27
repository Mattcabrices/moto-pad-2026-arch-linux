#!/bin/bash
# On the tablet as root, in the test kernel: load the rebuilt video decoder. At startup pad-vdec.service does this.
#   load.sh       load it        load.sh off    unload the decoder ("in use" means a video is open); the co-processor's driver stays until a restart
set -euo pipefail
cd "$(dirname "$(realpath "$0")")"; [ "$(uname -r)" = "$(modinfo -F vermagic ./mtk_vcp.ko | cut -d' ' -f1)" ] || { echo "STOP: these modules are for another kernel"; exit 1; }
if [ "${1:-}" = off ]; then rmmod mtk_vcp_vdec; exit; fi
[ ! -d /sys/module/mtk_vcp_vdec ] || { echo "already loaded"; exit; }
# Before its driver is loaded, sleep switches the co-processor off, and its firmware does not start again after that.
if [ ! -d /sys/module/mtk_vcp ] && [ "$(cat /sys/power/suspend_stats/success 2>/dev/null || echo 0)" != 0 ]; then echo "STOP: the tablet has slept since it started. Restart it, then load before it sleeps."; exit 1; fi
modprobe v4l2-mem2mem; modprobe videobuf2-dma-contig
for m in mtk-vcp-mailbox mtk_vcp mtk-vcp-vdec; do [ -d /sys/module/${m//-/_} ] || insmod ./$m.ko; done
for _ in $(seq 50); do
	for v in /sys/class/video4linux/video*; do [ "$(cat "$v/name" 2>/dev/null)" != mtk-vcp-vdec ] || { echo "decoder: /dev/${v##*/}"; exit 0; }; done; sleep 0.2
done
echo "FAIL: loaded, but there is no video device"; dmesg | grep -aiE 'vcp|vdec|iommu|larb' | tail -20; exit 1
