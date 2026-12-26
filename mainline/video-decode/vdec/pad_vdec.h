/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PAD_VDEC_H
#define PAD_VDEC_H
#include <linux/types.h>
#include "vdec_msg.h"

struct pad_vdec;
struct pad_vdec_ses;

struct pad_vdec_buf { u32 type; size_t size; u64 iova; void *priv; };

/* What the hardware (or the simulator) provides. All may sleep. */
struct pad_vdec_ops {
	int (*send)(void *hw, const struct vdec_obj *obj, unsigned int words);
	int (*alloc)(void *hw, struct pad_vdec_buf *b);		/* type and size in, iova and priv out */
	void (*free)(void *hw, struct pad_vdec_buf *b);
	int (*power)(void *hw, bool on);			/* the decoder core's power and clocks */
	int (*dead)(void *hw);					/* firmware is not to be trusted any more: stop it. 0: it is stopped */
	int (*run)(void *hw, bool on);				/* start or stop a healthy firmware. NULL: it always runs */
};

struct pad_vdec_shm { void *va; u64 iova; size_t size; u64 prop_iova, log_iova; };

struct pad_vdec_frame { u32 index; u64 y, c; };			/* index below VDEC_RING */
struct pad_vdec_done { u32 index; u64 timestamp; bool show, no_output, eos; };

struct pad_vdec *pad_vdec_create(const struct pad_vdec_ops *ops, void *hw, const struct pad_vdec_shm *shm, unsigned int timeout_ms);
void pad_vdec_destroy(struct pad_vdec *d);			/* after the last session and after the last pad_vdec_rx() */
void pad_vdec_rx(struct pad_vdec *d, const struct vdec_obj *obj);	/* a message arrived; any context */
int pad_vdec_query(struct pad_vdec *d, u32 id, void *out, size_t size);
/* Everything that talks to the firmware needs it running: get before, put after. It stops a while after the last put. */
int pad_vdec_get(struct pad_vdec *d);
void pad_vdec_put(struct pad_vdec *d);
int pad_vdec_sleep(struct pad_vdec *d);				/* the tablet wants to sleep: stops it, or -EBUSY while it is in use */
void pad_vdec_wake(struct pad_vdec *d);

/* ready: finished frames or bitstream buffers can be fetched, or the firmware is dead. Called from the message worker: must not send commands. */
struct pad_vdec_ses *pad_vdec_open(struct pad_vdec *d, u32 fourcc, void (*ready)(void *priv), void *priv);
void pad_vdec_close(struct pad_vdec_ses *s);
int pad_vdec_decode(struct pad_vdec_ses *s, u32 bs_index, u64 bs_iova, u32 bytes, u32 length, u64 timestamp,
		    const struct pad_vdec_frame *fb, u32 *changed);
int pad_vdec_give_frame(struct pad_vdec_ses *s, const struct pad_vdec_frame *fb);	/* VDEC_FRAMES_AHEAD only. NULL: stop waiting for one */
int pad_vdec_reset(struct pad_vdec_ses *s, u32 how);
int pad_vdec_set_param(struct pad_vdec_ses *s, u32 id, u32 a, u32 b);
/* A session's next_frame and next_bs must not run at the same time as each other: the caller has a lock for them. */
int pad_vdec_next_frame(struct pad_vdec_ses *s, struct pad_vdec_done *f);	/* 1: got one, 0: none, < 0: error */
int pad_vdec_next_bs(struct pad_vdec_ses *s, u32 *bs_index);
void pad_vdec_info(struct pad_vdec_ses *s, struct vdec_pic *pic, struct vdec_rect *crop, u32 *frames);
u32 pad_vdec_mode(struct pad_vdec_ses *s);			/* VDEC_PAIRED: a frame with every pad_vdec_decode(). Valid after the first one */
bool pad_vdec_blocked(struct pad_vdec_ses *s);			/* the firmware takes no bitstream now */
void pad_vdec_block(struct pad_vdec_ses *s, bool block);
bool pad_vdec_dead(struct pad_vdec *d);
bool pad_vdec_may_free(struct pad_vdec *d);			/* false: the firmware could not be stopped, its buffers must never be freed */
u32 pad_vdec_fourcc(u32 fw);					/* the firmware's name of a codec to V4L2's, 0: not one of ours */

/* pad_vdec_v4l2.c: the /dev/videoN node */
struct device;
struct module;
struct vb2_mem_ops;
struct pad_vdec_node;
struct pad_vdec_node *pad_vdec_v4l2_register(struct device *dev, struct pad_vdec *d, struct module *owner,
					    const struct vb2_mem_ops *mem);	/* NULL: ordinary contiguous memory. One node at a time */
void pad_vdec_v4l2_unregister(struct pad_vdec_node *n);
#endif
