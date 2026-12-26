# SPDX-License-Identifier: GPL-2.0
C := -DCONFIG_MEDIA_SUPPORT_MODULE=1 -DCONFIG_VIDEO_DEV_MODULE=1 -DCONFIG_MEDIA_CONTROLLER=1 -DCONFIG_MEDIA_CONTROLLER_REQUEST_API=1 -DCONFIG_V4L2_MEM2MEM_DEV_MODULE=1 -DCONFIG_VIDEOBUF2_CORE_MODULE=1 -DCONFIG_VIDEOBUF2_V4L2_MODULE=1 -DCONFIG_VIDEOBUF2_MEMOPS_MODULE=1 -DCONFIG_VIDEOBUF2_DMA_CONTIG_MODULE=1
ccflags-y += $(C)
obj-m += mc.o videodev.o v4l2-mem2mem.o videobuf2-common.o videobuf2-memops.o videobuf2-v4l2.o videobuf2-dma-contig.o
mc-objs := mc/mc-device.o mc/mc-devnode.o mc/mc-entity.o mc/mc-request.o
videodev-objs := v4l2/v4l2-dev.o v4l2/v4l2-ioctl.o v4l2/v4l2-device.o v4l2/v4l2-fh.o v4l2/v4l2-event.o v4l2/v4l2-subdev.o v4l2/v4l2-common.o v4l2/v4l2-ctrls-core.o v4l2/v4l2-ctrls-api.o v4l2/v4l2-ctrls-request.o v4l2/v4l2-ctrls-defs.o v4l2/v4l2-mc.o v4l2/v4l2-trace.o v4l2/v4l2-spi.o
CFLAGS_v4l2-trace.o := -I$(src)/v4l2
v4l2-mem2mem-objs := v4l2/v4l2-mem2mem.o
videobuf2-common-objs := vb2/videobuf2-core.o vb2/frame_vector.o vb2/vb2-trace.o
videobuf2-memops-objs := vb2/videobuf2-memops.o
videobuf2-v4l2-objs := vb2/videobuf2-v4l2.o
videobuf2-dma-contig-objs := vb2/videobuf2-dma-contig.o
