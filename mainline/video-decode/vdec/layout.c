// SPDX-License-Identifier: GPL-2.0
/* Prints this driver's offsets the way read-btf.py prints Lenovo's: "struct offset" and "struct size", and all numbers as NAME=0x.. */
#include <stddef.h>
#include <stdio.h>
#include "vdec_msg.h"
#define Z(l, t) printf(l " size %zu\n", sizeof(t))
#define O(l, t, m) printf(l " %zu\n", offsetof(t, m))
int main(void)
{
#define V(m) O("vdec_vsi", struct vdec_vsi, m);
	Z("share_obj", struct vdec_obj); O("share_obj", struct vdec_obj, id); O("share_obj", struct vdec_obj, len); O("share_obj", struct vdec_obj, buf);
	Z("vdec_vsi", struct vdec_vsi);
	V(free_bs) V(free_fb) V(disp) V(dec) V(pic) V(color_desc) V(crop) V(time_per_frame) V(formats) V(sizes) V(aspect_ratio) V(fix_buffers)
	V(fix_buffers_svp) V(interlacing) V(codec_type) V(input_driven) V(align_mode) V(wait_align) V(src_cnt) V(dst_cnt) V(crc_path) V(golden_path)
	V(general_dma) V(general_fd) V(general_size) V(meta_dma) V(meta_fd) V(meta_size) V(ipi_blocked) V(interlacing_fieldseq) V(hdr10plus)
	V(hdr10) V(hdr10_valid) V(trick_mode) V(flush_type) V(ctx_id) V(op_rate) V(priority) V(codec_fmt) V(target_freq) V(unknown) V(high_loading)
#define D(m) O("vdec_dec_info", struct vdec_dec, m);
	Z("vdec_dec_info", struct vdec_dec); D(dpb_sz) D(changed) D(bs_dma) D(bs_fd) D(fb_dma) D(fb_fd) D(bs) D(fb) D(fb_planes) D(index) D(wait_key)
	D(error_map) D(timestamp) D(queued) D(vpeek)
#define P(m) O("vdec_pic_info", struct vdec_pic, m);
	Z("vdec_pic_info", struct vdec_pic); P(pic_w) P(pic_h) P(buf_w) P(buf_h) P(fb_sz) P(bitdepth) P(layout_mode) P(fourcc) P(field)
#define B(m) O("ring_bs_list", struct vdec_bs_ring, m);
	Z("ring_bs_list", struct vdec_bs_ring); B(bs) B(rd) B(wr) B(count) B(reserved)
#define F(m) O("ring_fb_list", struct vdec_fb_ring, m);
	Z("ring_fb_list", struct vdec_fb_ring); F(fb) F(rd) F(wr) F(count) F(reserved)
#define E(m) O("vdec_fb_entry", struct vdec_fb_entry, m);
	Z("vdec_fb_entry", struct vdec_fb_entry); E(fb) E(timestamp) E(field) E(frame_type) E(flag)
#define G(m) O("vdec_ipi_fb", struct vdec_give_fb, m);
	Z("vdec_ipi_fb", struct vdec_give_fb); G(fb) G(y) G(c) G(general) G(general_size) G(index)
#define M(m) O("vcodec_mem_obj", struct vdec_mem, m);
	Z("vcodec_mem_obj", struct vdec_mem); M(type) M(len) M(iova) M(pa) M(va)
#define HD(l, t) Z(l, t); O(l, t, h.msg_id); O(l, t, h.ctx_id); O(l, t, h.status); O(l, t, h.reserved); O(l, t, h.ap_inst)
	HD("vdec_vcu_ipi_ack", struct vdec_ack); O("vdec_vcu_ipi_ack", struct vdec_ack, codec_id); O("vdec_vcu_ipi_ack", struct vdec_ack, no_need_put);
	O("vdec_vcu_ipi_ack", struct vdec_ack, payload);
	HD("vdec_vcu_ipi_mem_op", struct vdec_mem_op); O("vdec_vcu_ipi_mem_op", struct vdec_mem_op, mem); O("vdec_vcu_ipi_mem_op", struct vdec_mem_op, fw_addr);
	HD("vdec_vcu_ipi_init_ack", struct vdec_init_ack); O("vdec_vcu_ipi_init_ack", struct vdec_init_ack, fw_inst);
	HD("vdec_ap_ipi_query_cap", struct vdec_query); O("vdec_ap_ipi_query_cap", struct vdec_query, ap_data); O("vdec_ap_ipi_query_cap", struct vdec_query, id);
	HD("vdec_vcu_ipi_query_cap_ack", struct vdec_query_ack); O("vdec_vcu_ipi_query_cap_ack", struct vdec_query_ack, ap_data);
	O("vdec_vcu_ipi_query_cap_ack", struct vdec_query_ack, fw_data); O("vdec_vcu_ipi_query_cap_ack", struct vdec_query_ack, id);
#define HA(l, t) Z(l, t); O(l, t, msg_id); O(l, t, ctx_id); O(l, t, fw_inst)
	HA("vdec_ap_ipi_cmd", struct vdec_cmd); O("vdec_ap_ipi_cmd", struct vdec_cmd, drain_type); O("vdec_ap_ipi_cmd", struct vdec_cmd, reserved);
	HA("vdec_ap_ipi_init", struct vdec_init); O("vdec_ap_ipi_init", struct vdec_init, ap_inst);
	HA("vdec_ap_ipi_dec_start", struct vdec_start); O("vdec_ap_ipi_dec_start", struct vdec_start, data);
	HA("vdec_ap_ipi_set_param", struct vdec_param); O("vdec_ap_ipi_set_param", struct vdec_param, id); O("vdec_ap_ipi_set_param", struct vdec_param, reserved);
	O("vdec_ap_ipi_set_param", struct vdec_param, data);
	Z("mtk_video_fmt", struct vdec_fmt); Z("mtk_codec_framesizes", struct vdec_size);
	/* codec numbers: codec_of() in pad_vdec_core.c */
#define N(name, v) printf(#name "=0x%x\n", (unsigned)(v));
	N(AP_IPIMSG_DEC_INIT, VDEC_INIT) N(AP_IPIMSG_DEC_START, VDEC_START) N(AP_IPIMSG_DEC_DEINIT, VDEC_DEINIT) N(AP_IPIMSG_DEC_RESET, VDEC_RESET)
	N(AP_IPIMSG_DEC_SET_PARAM, VDEC_SET_PARAM) N(AP_IPIMSG_DEC_QUERY_CAP, VDEC_QUERY_CAP) N(AP_IPIMSG_DEC_FRAME_BUFFER, VDEC_FRAME_BUFFER)
	N(VCU_IPIMSG_DEC_INIT_DONE, VDEC_INIT + VDEC_ANSWER) N(VCU_IPIMSG_DEC_START_DONE, VDEC_START + VDEC_ANSWER)
	N(VCU_IPIMSG_DEC_DEINIT_DONE, VDEC_DEINIT + VDEC_ANSWER) N(VCU_IPIMSG_DEC_RESET_DONE, VDEC_RESET + VDEC_ANSWER)
	N(VCU_IPIMSG_DEC_SET_PARAM_DONE, VDEC_SET_PARAM + VDEC_ANSWER) N(VCU_IPIMSG_DEC_QUERY_CAP_DONE, VDEC_QUERY_CAP + VDEC_ANSWER)
	N(VCU_IPIMSG_DEC_DONE, VDEC_FRAME_BUFFER + VDEC_ANSWER) N(VCU_IPIMSG_DEC_PUT_FRAME_BUFFER, VDEC_FW_PUT_FRAME)
	N(VCU_IPIMSG_DEC_LOCK_CORE, VDEC_FW_LOCK_CORE) N(VCU_IPIMSG_DEC_UNLOCK_CORE, VDEC_FW_UNLOCK_CORE) N(VCU_IPIMSG_DEC_MEM_ALLOC, VDEC_FW_MEM_ALLOC)
	N(VCU_IPIMSG_DEC_MEM_FREE, VDEC_FW_MEM_FREE) N(VCU_IPIMSG_DEC_CHECK_CODEC_ID, VDEC_FW_CHECK_CODEC)
	N(AP_IPIMSG_DEC_PUT_FRAME_BUFFER_DONE, VDEC_FW_PUT_FRAME + VDEC_ANSWER) N(AP_IPIMSG_DEC_LOCK_CORE_DONE, VDEC_FW_LOCK_CORE + VDEC_ANSWER)
	N(AP_IPIMSG_DEC_UNLOCK_CORE_DONE, VDEC_FW_UNLOCK_CORE + VDEC_ANSWER) N(AP_IPIMSG_DEC_MEM_ALLOC_DONE, VDEC_FW_MEM_ALLOC + VDEC_ANSWER)
	N(AP_IPIMSG_DEC_MEM_FREE_DONE, VDEC_FW_MEM_FREE + VDEC_ANSWER) N(AP_IPIMSG_DEC_CHECK_CODEC_ID_DONE, VDEC_CHECK_CODEC_DONE)
	N(IPI_VDEC_COMMON, VDEC_CH_COMMON) N(IPI_VDEC_RESOURCE, VDEC_CH_RESOURCE) N(SET_PARAM_FRAME_SIZE, VDEC_PAR_FRAME_SIZE)
	N(SET_PARAM_FB_NUM_PLANES, VDEC_PAR_PLANES) N(SET_PARAM_OPERATING_RATE, VDEC_PAR_OPERATING_RATE)
	N(SET_PARAM_TOTAL_FRAME_BUFQ_COUNT, VDEC_PAR_FRAME_COUNT) N(NON_INPUT_DRIVEN, VDEC_PAIRED) N(INPUT_DRIVEN_CB_FRM, VDEC_FW_ASKS_FRAMES)
	N(INPUT_DRIVEN_PUT_FRM, VDEC_FRAMES_AHEAD) N(VDEC_FLUSH, VDEC_FLUSH) N(VDEC_DRAIN, VDEC_DRAIN) N(VDEC_DRAIN_EOS, VDEC_DRAIN_EOS)
	N(VDEC_RES_CHANGE, VDEC_CHG_RES) N(VDEC_REALLOC_MV_BUF, VDEC_CHG_MV) N(VDEC_HW_NOT_SUPPORT, VDEC_CHG_UNSUPPORTED)
	N(VDEC_NEED_SEQ_HEADER, VDEC_CHG_NEED_HEADER) N(VDEC_NEED_MORE_OUTPUT_BUF, VDEC_CHG_MORE_FRAMES) N(VDEC_CROP_CHANGED, VDEC_CHG_CROP)
	N(VDEC_OUTPUT_NOT_GENERATED, VDEC_CHG_NO_OUTPUT) N(MEM_TYPE_FOR_SW, VDEC_MEM_SW) N(MEM_TYPE_FOR_HW, VDEC_MEM_HW)
	N(MEM_TYPE_FOR_UBE_HW, VDEC_MEM_UBE_HW) N(MEM_TYPE_FOR_SHM, VDEC_MEM_SHM) N(GET_PARAM_VDEC_CAP_SUPPORTED_FORMATS, VDEC_CAP_FORMATS)
	N(GET_PARAM_VDEC_CAP_FRAME_SIZES, VDEC_CAP_SIZES) N(MTK_FMT_DEC, VDEC_FMT_DECODER) N(VDEC_H264, 1) N(VDEC_H265, 2) N(VDEC_VP8, 4) N(VDEC_VP9, 5)
	N(VDEC_MPEG4, 6) N(VDEC_H263, 7) N(VDEC_AV1, 12)
	return 0;
}
