/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Messages and shared memory of the MT6835 video decoder firmware ("VCP"), as Lenovo's 5.15 mtk-vcodec-dec-v1.ko has them (read from its
 * type data with read-btf.py; 76-check-vdec.sh compares every offset). Behaviour from MediaTek's vdec_vcp_if.c, GPL-2.0.
 */
#ifndef VDEC_MSG_H
#define VDEC_MSG_H
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t s32;
#endif

#define VDEC_RING	64
#define VDEC_CAPS	128
#define VDEC_PLANES	8
#define VDEC_SHM_SIZE	0x78000		/* vcp-mem-tbl, entry 0 */
#define VDEC_OBJ_WORDS	18

/* Request ids. The answer to id n is n + 0x1000, in both directions, with one exception: VDEC_CHECK_CODEC_DONE. */
enum {
	VDEC_INIT = 0xa000, VDEC_START, VDEC_DEINIT, VDEC_RESET, VDEC_SET_PARAM, VDEC_QUERY_CAP, VDEC_FRAME_BUFFER, VDEC_BACKUP,
	VDEC_FW_PUT_FRAME = 0xc000, VDEC_FW_LOCK_CORE, VDEC_FW_UNLOCK_CORE, VDEC_FW_LOCK_LAT, VDEC_FW_UNLOCK_LAT, VDEC_FW_MEM_ALLOC,
	VDEC_FW_MEM_FREE, VDEC_FW_WAITISR, VDEC_FW_GET_FRAME, VDEC_FW_CHECK_CODEC, VDEC_FW_SLICE_ISR,
};
#define VDEC_ANSWER	0x1000
#define VDEC_CHECK_CODEC_DONE	0xd008

/* SET_PARAM */
enum { VDEC_PAR_FRAME_SIZE = 1, VDEC_PAR_PLANES = 6, VDEC_PAR_OPERATING_RATE = 9, VDEC_PAR_FRAME_COUNT = 10 };
enum { VDEC_PAIRED, VDEC_FW_ASKS_FRAMES, VDEC_FRAMES_AHEAD };		/* vdec_vsi.input_driven */
#define VDEC_FMT_DECODER	0					/* vdec_fmt.type; 1 is an encoder, 2 a raw frame */

enum { VDEC_CH_COMMON = 1, VDEC_CH_RESOURCE = 2 };			/* vdec_obj.id */
enum { VDEC_FLUSH, VDEC_DRAIN, VDEC_DRAIN_EOS };			/* RESET */
enum { VDEC_CAP_FORMATS = 8, VDEC_CAP_SIZES = 9 };			/* QUERY_CAP */
enum { VDEC_MEM_SW, VDEC_MEM_HW, VDEC_MEM_UBE_HW, VDEC_MEM_SHM = 6 };	/* the others are for protected video */
enum { VDEC_CHG_RES = 1, VDEC_CHG_MV = 2, VDEC_CHG_UNSUPPORTED = 4, VDEC_CHG_NEED_HEADER = 8, VDEC_CHG_MORE_FRAMES = 16,
	VDEC_CHG_CROP = 32, VDEC_CHG_NO_OUTPUT = 64 };

struct vdec_obj { s32 id; u32 len; u8 buf[64]; };	/* what goes through the mailbox */

struct vdec_cmd { u32 msg_id, ctx_id; u64 fw_inst; u32 drain_type, reserved; };
struct vdec_init { u32 msg_id, ctx_id; u64 fw_inst, ap_inst; };
struct vdec_start { u32 msg_id, ctx_id; u64 fw_inst; u32 data[6]; };
struct vdec_param { u32 msg_id, ctx_id; u64 fw_inst; u32 id, reserved, data[10]; };
struct vdec_head { u32 msg_id, ctx_id; s32 status; u32 reserved; u64 ap_inst; };
struct vdec_query { struct vdec_head h; u64 ap_data; u32 id; };
struct vdec_ack { struct vdec_head h; s32 codec_id; u32 no_need_put; u64 payload; };
struct vdec_init_ack { struct vdec_head h; u64 fw_inst; };
struct vdec_query_ack { struct vdec_head h; u64 ap_data, fw_data; u32 id; };
struct vdec_mem { u32 type, len; u64 iova, pa, va; };
struct vdec_mem_op { struct vdec_head h; struct vdec_mem mem; u32 fw_addr[2]; };
struct vdec_give_fb { u64 fb; u64 y, c, general; s32 general_size; u32 index; };

struct vdec_bs_ring { u64 bs[VDEC_RING]; u32 rd, wr, count, reserved; };
struct vdec_fb_entry { u64 fb, timestamp; u16 field, frame_type; u32 flag; };
struct vdec_fb_ring { struct vdec_fb_entry fb[VDEC_RING]; u32 rd, wr, count, reserved; };
struct vdec_dec { u32 dpb_sz, changed; u64 bs_dma, bs_fd, fb_dma[VDEC_PLANES], fb_fd[VDEC_PLANES], bs, fb; u32 fb_planes, index, wait_key,
	error_map; u64 timestamp; u32 queued, vpeek; };
struct vdec_pic { u32 pic_w, pic_h, buf_w, buf_h, fb_sz[VDEC_PLANES], bitdepth, layout_mode, fourcc, field; };
struct vdec_rect { s32 left, top; u32 width, height; };
struct vdec_fmt { u32 fourcc, type, planes, reserved; };
struct vdec_size { u32 fourcc, profile, level, reserved, min_w, max_w, step_w, min_h, max_h, step_h; };

struct vdec_vsi {	/* one per session, in the shared memory, placed there by the firmware */
	struct vdec_bs_ring free_bs;
	struct vdec_fb_ring free_fb, disp;
	struct vdec_dec dec;
	struct vdec_pic pic;
	u32 color_desc[18];
	struct vdec_rect crop;
	u32 time_per_frame[2];
	struct vdec_fmt formats[VDEC_CAPS];
	struct vdec_size sizes[VDEC_CAPS];
	u32 aspect_ratio, fix_buffers, fix_buffers_svp, interlacing, codec_type, input_driven;
	u8 align_mode, wait_align, src_cnt, dst_cnt;
	u8 crc_path[256], golden_path[256];
	u64 general_dma; s32 general_fd; u32 general_size;
	u64 meta_dma; s32 meta_fd; u32 meta_size;
	u32 ipi_blocked, interlacing_fieldseq;
	u8 hdr10plus[132], hdr10[40], hdr10_valid, trick_mode, flush_type;
	u32 ctx_id; s32 op_rate, priority; u32 codec_fmt; s32 target_freq; u32 unknown;
	u8 high_loading;
};
#endif
