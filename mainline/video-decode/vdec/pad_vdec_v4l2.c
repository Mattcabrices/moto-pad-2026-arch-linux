// SPDX-License-Identifier: GPL-2.0
/*
 * Moto Pad 2026 (MT6835): the decoder as a standard V4L2 stateful decoder (Documentation/userspace-api/media/v4l/dev-decoder.rst).
 * Sits on pad_vdec_core.c; behaviour towards the firmware follows MediaTek's mtk_vcodec_dec.c.
 *
 * The firmware keeps using a frame after it was shown, as a reference. So a frame buffer has three independent flags: mine (V4L2 gave it to
 * the driver), fw (the firmware has it), ready (it waits in the m2m queue for the next decode). It gets ready only when mine and not fw.
 *
 * Locks: queue_lock (V4L2's, streaming calls) > state (everything below). Neither is held while a command is sent except queue_lock, and the
 * message worker and the decode job never take queue_lock.
 */
#include <linux/cleanup.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>
#include "pad_vdec.h"

#define PIX_FMT_M21S	v4l2_fourcc('M', '2', '1', 'S')
#define MAX_SIDE	8192
#define MAX_BITSTREAM	SZ_16M
#define STAMPS		128
#define RETRIES		64		/* decodes of one bitstream buffer that lead nowhere */

/* Frame layouts we can describe to programs. 10 bit has its own ones, not here yet: such a stream is refused. */
static const struct layout { u32 fourcc; u8 planes; const char *name; } layouts[] = {
	{ PIX_FMT_M21S, 1, "Mediatek 8-bit Block, one plane" },	/* as MM21, but the colours follow the brightness directly */
	{ V4L2_PIX_FMT_MM21, 2, "" },
};

struct pad_vdec_node {
	struct v4l2_device v4l2;
	struct video_device vdev;
	struct v4l2_m2m_dev *m2m;
	struct device *dev;
	struct pad_vdec *d;
	struct module *owner;
	struct workqueue_struct *wq;
	unsigned int codecs;
	struct codec { u32 fourcc; struct v4l2_frmsize_stepwise size; } codec[8];
};

struct buf {
	struct v4l2_m2m_buffer m2m;		/* first */
	bool mine, fw, ready;
	bool returned;				/* bitstream: the firmware is done with it */
};

struct frame_fmt {
	const struct layout *l;
	u32 w, h, size[2];			/* of the memory */
	struct v4l2_rect crop;			/* of the picture in it */
	u32 frames;				/* buffers the stream needs */
};

struct ctx {
	struct v4l2_fh fh;
	struct pad_vdec_node *n;
	struct v4l2_ctrl_handler ctrls;
	struct mutex queue_lock, state;
	struct work_struct job, give;
	struct pad_vdec_ses *ses;
	u32 ses_codec;
	bool uses_fw;				/* pad_vdec_get() is done */

	/* formats */
	u32 codec, out_w, out_h, out_size;
	struct frame_fmt fmt;
	u32 colorspace, xfer, ycbcr, quant;

	/* state */
	bool out_on, cap_on;
	bool header;				/* the firmware has told us the frame format */
	bool resize;				/* it has seen a header; to be handled when it is done with everything before it */
	bool change;				/* a new format: wait until the program has restarted the frame queue */
	bool drain, eos_wait, stopped;		/* STOP was asked for; mode VDEC_FRAMES_AHEAD: its end is on the way; done */
	bool want_last;				/* the next frame buffer goes back empty, as the last one */
	bool hold;				/* flushing: give the firmware nothing */
	bool tell;				/* tell the firmware about the frame buffers before the next decode */
	bool failed;
	u32 in_fw;				/* bitstream buffers not in the queue any more that the firmware still reads */
	u32 drain_left;				/* bitstream buffers from before STOP */
	u32 mode, tries;
	u32 seq_out, seq_cap;
	u64 stamp[STAMPS];
	u32 stamps;
};

static bool leaked;	/* the firmware runs on and may write to frames: do not give their memory back */
module_param(leaked, bool, 0444);
static atomic_t buffers;	/* that exist now */
module_param_named(buffers, buffers.counter, int, 0444);
static const struct vb2_mem_ops *base;	/* where buffers come from */
static struct vb2_mem_ops mem_ops;	/* the same, counted */
static unsigned long registered;

static struct ctx *to_ctx(struct file *file) { return container_of(file_to_v4l2_fh(file), struct ctx, fh); }
static struct buf *to_buf(struct vb2_v4l2_buffer *v) { return container_of(v, struct buf, m2m.vb); }
static struct vb2_queue *out_q(struct ctx *c) { return v4l2_m2m_get_src_vq(c->fh.m2m_ctx); }
static struct vb2_queue *cap_q(struct ctx *c) { return v4l2_m2m_get_dst_vq(c->fh.m2m_ctx); }

static struct buf *nth(struct vb2_queue *q, u32 i)
{
	struct vb2_buffer *vb = i < q->max_num_buffers ? vb2_get_buffer(q, i) : NULL;

	return vb ? to_buf(to_vb2_v4l2_buffer(vb)) : NULL;
}

/* ---- buffers; all with ctx->state held ---- */

static void fail(struct ctx *c, const char *why)
{
	if (c->failed)
		return;
	c->failed = true;
	dev_warn(c->n->dev, "video decoding stopped: %s\n", why);
	vb2_queue_error(out_q(c));
	vb2_queue_error(cap_q(c));
}

static void done(struct buf *b, enum vb2_buffer_state state)
{
	b->mine = false;
	v4l2_m2m_buf_done(&b->m2m.vb, state);
}

static void make_ready(struct ctx *c, struct buf *b)
{
	if (b->mine && !b->fw && !b->ready) {
		b->ready = true;
		v4l2_m2m_buf_queue(c->fh.m2m_ctx, &b->m2m.vb);
	}
}

static struct buf *take_frame(struct ctx *c)
{
	struct vb2_v4l2_buffer *v = v4l2_m2m_dst_buf_remove(c->fh.m2m_ctx);

	if (!v)
		return NULL;
	to_buf(v)->ready = false;
	return to_buf(v);
}

static void frame_done(struct ctx *c, struct buf *b, bool picture)
{
	struct vb2_v4l2_buffer *v = &b->m2m.vb;
	int i;

	for (i = 0; i < v->vb2_buf.num_planes; i++)
		vb2_set_plane_payload(&v->vb2_buf, i, picture ? c->fmt.size[i] : 0);
	v->field = V4L2_FIELD_NONE;
	v->flags &= ~V4L2_BUF_FLAG_LAST;
	v->sequence = c->seq_cap;
	if (picture) {
		c->seq_cap++;
	} else {
		v->flags |= V4L2_BUF_FLAG_LAST;
		v->vb2_buf.timestamp = 0;
	}
	done(b, VB2_BUF_STATE_DONE);
}

/* An empty buffer marked "last" ends a stream, or the part of it before a new size. */
static void send_last(struct ctx *c)
{
	struct buf *b = take_frame(c);

	c->want_last = !b;
	if (b)
		frame_done(c, b, false);
}

static void drained(struct ctx *c)
{
	static const struct v4l2_event eos = { .type = V4L2_EVENT_EOS };

	c->drain = false;
	c->eos_wait = false;
	c->stopped = true;
	send_last(c);
	v4l2_event_queue_fh(&c->fh, &eos);
}

/* The firmware keeps only the low 32 bits of the microseconds. Find the time we were given. */
static u64 full_time(struct ctx *c, u64 fw)
{
	u32 want = div_s64(fw, 1000), i;

	for (i = 0; i < min(c->stamps, STAMPS); i++) {
		u64 t = c->stamp[(c->stamps - 1 - i) % STAMPS];

		if ((u32)div_s64(t, 1000) == want)
			return t;
	}
	return fw;
}

/* ---- what the firmware has finished ---- */

static void one_frame(struct ctx *c, const struct pad_vdec_done *f)
{
	struct buf *b = c->cap_on ? nth(cap_q(c), f->index) : NULL;

	if (!b) {
		fail(c, "firmware returned a frame it was never given");
		return;
	}
	if (!b->fw)
		return;
	if (f->show) {
		/* "no output": it comes back once more, as free, and is used again. Shown twice: only if the program is done with it. */
		if (!f->no_output && b->mine) {
			b->m2m.vb.vb2_buf.timestamp = full_time(c, f->timestamp);
			frame_done(c, b, true);
		}
		return;
	}
	b->fw = false;
	make_ready(c, b);
	if (f->eos && c->eos_wait)
		drained(c);
}

static void bitstream_done(struct ctx *c, u32 index)
{
	struct buf *b = nth(out_q(c), index);

	if (!b || !b->fw)		/* already given back, for example after an error */
		return;
	b->returned = true;
	if (!b->ready && b->mine) {	/* not in the queue any more: nobody needs it again */
		b->fw = false;
		c->in_fw--;
		done(b, VB2_BUF_STATE_DONE);
	}
}

/* The firmware's lists have counters both sides write: only look while it waits for us, or has nothing to do. */
static void collect(struct ctx *c, bool frames)
{
	struct pad_vdec_done f;
	int ret = 0;
	u32 i;

	guard(mutex)(&c->state);
	if (!c->ses)
		return;
	if (pad_vdec_dead(c->n->d)) {
		fail(c, "firmware does not work");
		return;
	}
	while (frames && (ret = pad_vdec_next_frame(c->ses, &f)) == 1)
		one_frame(c, &f);
	while (ret >= 0 && (ret = pad_vdec_next_bs(c->ses, &i)) == 1)
		bitstream_done(c, i);
	if (ret < 0)
		fail(c, "broken lists from the firmware");
}

static void go_on(struct ctx *c)
{
	if (READ_ONCE(c->mode) == VDEC_FRAMES_AHEAD)
		queue_work(c->n->wq, &c->give);
	v4l2_m2m_try_schedule(c->fh.m2m_ctx);
}

/* Message worker. */
static void ses_ready(void *priv)
{
	struct ctx *c = priv;

	collect(c, true);
	go_on(c);
}

/* VDEC_FRAMES_AHEAD: the firmware gets every empty frame as soon as there is one. */
static void give(struct work_struct *w)
{
	struct ctx *c = container_of(w, struct ctx, give);

	for (;;) {
		struct pad_vdec_frame fb;
		struct pad_vdec_ses *ses;
		struct buf *b;
		int ret;

		scoped_guard(mutex, &c->state) {
			if (!c->ses || !c->cap_on || !c->header || c->change || c->hold || c->failed || c->mode != VDEC_FRAMES_AHEAD)
				return;
			b = take_frame(c);
			if (!b)
				return;
			b->fw = true;
			ses = c->ses;
			fb.index = b->m2m.vb.vb2_buf.index;
			fb.y = vb2_dma_contig_plane_dma_addr(&b->m2m.vb.vb2_buf, 0);
			fb.c = c->fmt.l->planes > 1 ? vb2_dma_contig_plane_dma_addr(&b->m2m.vb.vb2_buf, 1) : 0;
		}
		ret = pad_vdec_give_frame(ses, &fb);		/* the session closes only after this work is cancelled */
		if (ret) {
			guard(mutex)(&c->state);
			fail(c, "firmware takes no frames");
			return;
		}
	}
}

/* The firmware lets go of everything; nothing more is shown. No decode is running. */
static int flush(struct ctx *c)
{
	int ret = 0;
	u32 i;

	cancel_work_sync(&c->give);		/* the caller has set hold or change, so it does not start again */
	if (c->mode == VDEC_FRAMES_AHEAD)
		ret = pad_vdec_give_frame(c->ses, NULL);
	if (!ret)
		ret = pad_vdec_reset(c->ses, VDEC_FLUSH);
	collect(c, true);

	guard(mutex)(&c->state);
	if (ret) {
		fail(c, "firmware does not let go of its frames");
		return ret;
	}
	for (i = 0; c->cap_on && i < cap_q(c)->max_num_buffers; i++) {	/* not in its lists, but nothing is a reference any more */
		struct buf *b = nth(cap_q(c), i);

		if (b && b->fw) {
			b->fw = false;
			make_ready(c, b);
		}
	}
	for (i = 0; c->in_fw && i < out_q(c)->max_num_buffers; i++) {
		struct buf *b = nth(out_q(c), i);

		if (b && b->fw && !b->ready)
			bitstream_done(c, i);
	}
	return 0;
}

/* ---- decoding ---- */

/* Also called without the lock, to decide whether a job is worth starting; the job looks again. */
static bool can_run(struct ctx *c)
{
	bool input = v4l2_m2m_num_src_bufs_ready(c->fh.m2m_ctx);

	if (!c->ses || !c->out_on || c->failed || c->change || c->stopped || c->eos_wait || c->hold)
		return false;
	if (c->resize)			/* else the firmware may need frames to get there, and a paused player gives none */
		return !c->in_fw;
	if (c->drain && !c->drain_left)
		return true;
	if (!input)
		return false;
	if (!c->header)
		return true;
	if (!c->cap_on)
		return false;
	return c->mode == VDEC_FRAMES_AHEAD ? !pad_vdec_blocked(c->ses) : v4l2_m2m_num_dst_bufs_ready(c->fh.m2m_ctx) > 0;
}

static int job_ready(void *priv) { return can_run(priv); }

static void device_run(void *priv)
{
	struct ctx *c = priv;

	queue_work(c->n->wq, &c->job);		/* may be called from the message worker, and commands wait for that one */
}

static void job_abort(void *priv)
{
	struct ctx *c = priv;

	if (c->ses && READ_ONCE(c->mode) == VDEC_FRAMES_AHEAD)
		pad_vdec_give_frame(c->ses, NULL);
}

static const struct v4l2_m2m_ops m2m_ops = { .device_run = device_run, .job_ready = job_ready, .job_abort = job_abort };

static bool read_fmt(struct ctx *c, struct frame_fmt *f)
{
	struct vdec_rect r;
	struct vdec_pic p;
	u64 y;
	int i;

	memset(f, 0, sizeof(*f));
	pad_vdec_info(c->ses, &p, &r, &f->frames);
	for (i = 0; i < ARRAY_SIZE(layouts); i++)
		if (layouts[i].fourcc == p.fourcc)
			f->l = &layouts[i];
	if (!f->l) {
		dev_warn(c->n->dev, "frame layout %.4s, %u bit: not supported\n", (char *)&p.fourcc, p.bitdepth);
		return false;
	}
	if (!p.pic_w || !p.pic_h || p.buf_w > MAX_SIDE || p.buf_h > MAX_SIDE || p.pic_w > p.buf_w || p.pic_h > p.buf_h ||
	    p.fb_sz[0] > SZ_256M || p.fb_sz[1] > SZ_256M) {
		dev_warn(c->n->dev, "impossible frame size %ux%u in %ux%u\n", p.pic_w, p.pic_h, p.buf_w, p.buf_h);
		return false;
	}
	f->frames = min_t(u32, f->frames, VB2_MAX_FRAME);
	f->w = p.buf_w;
	f->h = p.buf_h;
	y = (u64)p.buf_w * p.buf_h;
	/* never less than a frame of this size needs, whatever the firmware says */
	f->size[0] = max_t(u64, p.fb_sz[0], f->l->planes == 1 ? y + y / 2 : y);
	f->size[1] = f->l->planes == 1 ? 0 : max_t(u64, p.fb_sz[1], y / 2);
	f->crop = (struct v4l2_rect){ 0, 0, p.pic_w, p.pic_h };
	if (r.width && r.height && r.left >= 0 && r.top >= 0 && (u64)r.left + r.width <= f->w && (u64)r.top + r.height <= f->h)
		f->crop = (struct v4l2_rect){ r.left, r.top, r.width, r.height };
	return true;
}

static bool same_buffers(const struct frame_fmt *a, const struct frame_fmt *b)
{
	return a->l == b->l && a->w == b->w && a->h == b->h && a->size[0] == b->size[0] && a->size[1] == b->size[1] &&
		a->crop.left == b->crop.left && a->crop.top == b->crop.top && a->crop.width == b->crop.width && a->crop.height == b->crop.height;
}

/* The stream has a header: its first one, or a new one. The bitstream buffer stays queued and is decoded again. */
static void new_header(struct ctx *c)
{
	static const struct v4l2_event ev = { .type = V4L2_EVENT_SOURCE_CHANGE, .u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION };
	bool had = c->header;
	struct frame_fmt f;

	if (had) {			/* show everything from before it first */
		if (pad_vdec_reset(c->ses, VDEC_DRAIN)) {
			guard(mutex)(&c->state);
			fail(c, "firmware does not finish its frames");
			return;
		}
		collect(c, true);
	}
	mutex_lock(&c->state);
	c->resize = false;
	if (!read_fmt(c, &f)) {
		fail(c, "stream not supported");
		goto out;
	}
	c->mode = pad_vdec_mode(c->ses);
	if (c->mode != VDEC_PAIRED && c->mode != VDEC_FRAMES_AHEAD) {
		fail(c, "firmware wants to ask for frames, not supported");
		goto out;
	}
	c->header = true;
	c->tell = true;
	if (c->cap_on && same_buffers(&f, &c->fmt) && vb2_get_num_buffers(cap_q(c)) >= f.frames) {
		c->fmt = f;		/* the program knew it already */
		goto out;
	}
	c->fmt = f;
	v4l2_event_queue_fh(&c->fh, &ev);	/* before the last buffer: without it, that one would mean the end of the stream */
	if (c->cap_on) {
		c->change = true;
		if (c->mode == VDEC_FRAMES_AHEAD)
			pad_vdec_block(c->ses, true);
		if (had && c->mode == VDEC_FRAMES_AHEAD) {	/* it has all the empty frames, and we need one */
			mutex_unlock(&c->state);
			if (flush(c))
				return;
			mutex_lock(&c->state);
		}
		send_last(c);
	}
out:
	mutex_unlock(&c->state);
}

static void decode(struct ctx *c, struct buf *src, struct buf *dst)
{
	struct vb2_buffer *vb = &src->m2m.vb.vb2_buf;
	bool header = c->header, refused, again;
	struct pad_vdec_frame fb;
	u32 chg = 0;
	int ret = 0;

	if (c->tell) {
		c->tell = false;
		ret = pad_vdec_set_param(c->ses, VDEC_PAR_PLANES, c->fmt.l->planes, 0);
		if (!ret)
			ret = pad_vdec_set_param(c->ses, VDEC_PAR_FRAME_COUNT, vb2_get_num_buffers(cap_q(c)), 0);
	}
	if (!header)
		ret = pad_vdec_set_param(c->ses, VDEC_PAR_FRAME_SIZE, c->out_w, c->out_h);
	if (dst) {
		fb.index = dst->m2m.vb.vb2_buf.index;
		fb.y = vb2_dma_contig_plane_dma_addr(&dst->m2m.vb.vb2_buf, 0);
		fb.c = c->fmt.l->planes > 1 ? vb2_dma_contig_plane_dma_addr(&dst->m2m.vb.vb2_buf, 1) : 0;
	}
	if (ret != -EIO)		/* a refused hint is no reason to stop */
		ret = pad_vdec_decode(c->ses, vb->index, vb2_dma_contig_plane_dma_addr(vb, 0), vb2_get_plane_payload(vb, 0),
				      vb2_plane_size(vb, 0), vb->timestamp, dst ? &fb : NULL, &chg);
	collect(c, c->mode == VDEC_PAIRED);

	scoped_guard(mutex, &c->state) {
		if (ret == -EIO || c->failed) {
			fail(c, "firmware does not work");
			return;
		}
		refused = ret || (chg & (VDEC_CHG_UNSUPPORTED | VDEC_CHG_NEED_HEADER));
		if (refused && dst && dst->fw) {	/* it did not take the frame */
			dst->fw = false;
			make_ready(c, dst);
		}
		if (chg & VDEC_CHG_UNSUPPORTED) {
			fail(c, "stream not supported");
			return;
		}
		again = !refused && (chg & (VDEC_CHG_RES | VDEC_CHG_MORE_FRAMES));
		if (again && ++c->tries > RETRIES) {
			fail(c, "firmware never finishes a buffer");
			return;
		}
		if (again) {
			src->fw = src->returned = false;
		} else {
			c->tries = 0;
			v4l2_m2m_src_buf_remove(c->fh.m2m_ctx);
			src->ready = false;
			if (c->drain && c->drain_left)
				c->drain_left--;
			if (refused || !header || src->returned) {
				src->fw = false;
				done(src, ret ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
			} else {
				c->in_fw++;
			}
		}
		if (header && !refused && (chg & VDEC_CHG_CROP)) {
			struct frame_fmt f;

			if (read_fmt(c, &f) && f.w == c->fmt.w && f.h == c->fmt.h)
				c->fmt.crop = f.crop;
		}
		if (!refused && (chg & VDEC_CHG_RES))
			c->resize = true;	/* the next job */
	}
}

static void job(struct work_struct *w)
{
	struct ctx *c = container_of(w, struct ctx, job);
	struct buf *src = NULL, *dst = NULL;
	bool run, end = false, resize = false;

	scoped_guard(mutex, &c->state) {
		run = can_run(c);
		if (run && c->resize) {
			resize = true;
		} else if (run && c->drain && !c->drain_left) {
			end = true;
			if (!c->header)
				drained(c);
			else
				c->eos_wait = c->mode == VDEC_FRAMES_AHEAD;
		} else if (run) {
			src = to_buf(v4l2_m2m_next_src_buf(c->fh.m2m_ctx));
			src->fw = true;
			src->returned = false;
			c->stamp[c->stamps++ % STAMPS] = src->m2m.vb.vb2_buf.timestamp;
			if (c->stamps == 2 * STAMPS)
				c->stamps = STAMPS;
			if (c->header && c->mode == VDEC_PAIRED) {
				dst = take_frame(c);
				dst->fw = true;
			}
		}
	}
	if (resize) {
		new_header(c);
	} else if (src) {
		decode(c, src, dst);
	} else if (end && c->header && !c->stopped) {
		int ret = pad_vdec_reset(c->ses, VDEC_DRAIN_EOS);

		if (!ret && c->mode == VDEC_PAIRED)
			collect(c, true);
		guard(mutex)(&c->state);
		if (ret)
			fail(c, "firmware does not finish its frames");
		else if (c->mode == VDEC_PAIRED)
			drained(c);
	}
	v4l2_m2m_job_finish(c->n->m2m, c->fh.m2m_ctx);
	go_on(c);
}

/* ---- queues ---- */

static int queue_setup(struct vb2_queue *q, unsigned int *bufs, unsigned int *planes, unsigned int sizes[], struct device *devs[])
{
	struct ctx *c = vb2_get_drv_priv(q);
	unsigned int n, i;
	u32 want[2];

	guard(mutex)(&c->state);
	n = V4L2_TYPE_IS_OUTPUT(q->type) ? 1 : c->fmt.l->planes;
	want[0] = V4L2_TYPE_IS_OUTPUT(q->type) ? c->out_size : c->fmt.size[0];
	want[1] = c->fmt.size[1];
	if (*planes) {
		if (*planes != n)
			return -EINVAL;
		for (i = 0; i < n; i++)
			if (sizes[i] < want[i])
				return -EINVAL;
		return 0;
	}
	*planes = n;
	for (i = 0; i < n; i++)
		sizes[i] = want[i];
	if (V4L2_TYPE_IS_CAPTURE(q->type))
		*bufs = max(*bufs, c->fmt.frames);
	return 0;
}

static int buf_prepare(struct vb2_buffer *vb)
{
	struct ctx *c = vb2_get_drv_priv(vb->vb2_queue);
	int i;

	if (V4L2_TYPE_IS_OUTPUT(vb->type))
		return vb->planes[0].data_offset ? -EINVAL : 0;
	guard(mutex)(&c->state);
	if (c->change)		/* still the old size: accepted, never decoded into; start_streaming() looks again */
		return 0;
	if (vb->num_planes != c->fmt.l->planes)
		return -EINVAL;
	for (i = 0; i < vb->num_planes; i++)
		if (vb2_plane_size(vb, i) < c->fmt.size[i])
			return -EINVAL;
	return 0;
}

static int buf_out_validate(struct vb2_buffer *vb)
{
	to_vb2_v4l2_buffer(vb)->field = V4L2_FIELD_NONE;
	return 0;
}

static void buf_queue(struct vb2_buffer *vb)
{
	struct ctx *c = vb2_get_drv_priv(vb->vb2_queue);
	struct buf *b = to_buf(to_vb2_v4l2_buffer(vb));

	scoped_guard(mutex, &c->state) {
		b->mine = true;
		if (V4L2_TYPE_IS_OUTPUT(vb->type)) {
			b->m2m.vb.sequence = c->seq_out++;
			b->fw = false;
			make_ready(c, b);
		} else if (c->want_last) {
			c->want_last = false;
			frame_done(c, b, false);
		} else {
			make_ready(c, b);
		}
	}
	go_on(c);
}

/* Every buffer of a queue back to V4L2. State lock held. */
static void return_all(struct ctx *c, struct vb2_queue *q, enum vb2_buffer_state state)
{
	bool out = V4L2_TYPE_IS_OUTPUT(q->type);
	u32 i;

	while (out ? v4l2_m2m_src_buf_remove(c->fh.m2m_ctx) : v4l2_m2m_dst_buf_remove(c->fh.m2m_ctx))
		;
	for (i = 0; i < q->max_num_buffers; i++) {
		struct buf *b = nth(q, i);

		if (!b)
			continue;
		b->fw = b->ready = false;
		if (b->mine)
			done(b, state);
	}
	if (out)
		c->in_fw = 0;
}

static int open_session(struct ctx *c)
{
	struct pad_vdec_ses *old = NULL, *ses;

	if (pad_vdec_dead(c->n->d))
		return -EIO;
	if (c->ses && c->ses_codec == c->codec)
		return 0;
	scoped_guard(mutex, &c->state) {
		swap(old, c->ses);
		c->header = c->change = c->resize = c->tell = false;
	}
	if (old)
		pad_vdec_close(old);
	if (!c->uses_fw) {
		int ret = pad_vdec_get(c->n->d);	/* may have to start it: 0.1 s */

		if (ret)
			return ret;
		c->uses_fw = true;
	}
	ses = pad_vdec_open(c->n->d, c->codec, ses_ready, c);
	if (IS_ERR(ses)) {
		pad_vdec_put(c->n->d);
		c->uses_fw = false;
		return PTR_ERR(ses);
	}
	guard(mutex)(&c->state);
	c->ses = ses;
	c->ses_codec = c->codec;
	c->mode = VDEC_PAIRED;
	return 0;
}

static int start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct ctx *c = vb2_get_drv_priv(q);
	bool out = V4L2_TYPE_IS_OUTPUT(q->type);
	int ret = 0, i, k;

	if (out)
		ret = open_session(c);
	guard(mutex)(&c->state);
	if (!out && c->failed)
		ret = -EIO;
	for (i = 0; !out && !ret && i < q->max_num_buffers; i++) {	/* made or queued before the format was known? */
		struct buf *b = nth(q, i);

		if (b && b->m2m.vb.vb2_buf.num_planes != c->fmt.l->planes)
			ret = -EINVAL;
		for (k = 0; b && !ret && k < c->fmt.l->planes; k++)
			if (vb2_plane_size(&b->m2m.vb.vb2_buf, k) < c->fmt.size[k])
				ret = -EINVAL;
	}
	if (ret) {
		return_all(c, q, VB2_BUF_STATE_QUEUED);
		return ret;
	}
	c->stopped = false;
	if (out) {
		c->out_on = true;
		c->drain = c->eos_wait = false;
		c->tries = 0;
		c->stamps = 0;
		c->seq_out = 0;
		if (!c->change)
			c->want_last = false;
		vb2_clear_last_buffer_dequeued(cap_q(c));
	} else {
		c->cap_on = true;
		c->change = false;
		c->tell = c->header;
		c->seq_cap = 0;
		if (c->ses && c->mode == VDEC_FRAMES_AHEAD)
			pad_vdec_block(c->ses, false);
	}
	return 0;
}

/* The program takes buffers back: the firmware has to let go of everything. No job is running (V4L2 waits for it). */
static void stop_streaming(struct vb2_queue *q)
{
	struct ctx *c = vb2_get_drv_priv(q);
	bool out = V4L2_TYPE_IS_OUTPUT(q->type);

	scoped_guard(mutex, &c->state)
		c->hold = true;
	cancel_work_sync(&c->give);
	if (c->ses && c->header && !pad_vdec_dead(c->n->d))
		flush(c);
	if (!pad_vdec_may_free(c->n->d))
		leaked = true;

	scoped_guard(mutex, &c->state) {
		return_all(c, q, VB2_BUF_STATE_ERROR);
		c->drain = out ? false : c->drain && !c->eos_wait;
		c->eos_wait = c->stopped = false;
		c->tries = 0;
		if (out) {
			c->out_on = false;
			c->failed = pad_vdec_dead(c->n->d);
			if (!c->change)
				c->want_last = false;
		} else {
			c->cap_on = false;
			c->want_last = false;
		}
		c->hold = false;
	}
	if (READ_ONCE(c->mode) == VDEC_FRAMES_AHEAD)
		queue_work(c->n->wq, &c->give);
}

static const struct vb2_ops queue_ops = {
	.queue_setup = queue_setup,
	.buf_out_validate = buf_out_validate,
	.buf_prepare = buf_prepare,
	.buf_queue = buf_queue,
	.start_streaming = start_streaming,
	.stop_streaming = stop_streaming,
};

static void *mem_alloc(struct vb2_buffer *vb, struct device *dev, unsigned long size)
{
	void *p = base->alloc(vb, dev, size);

	if (!IS_ERR_OR_NULL(p))
		atomic_inc(&buffers);
	return p;
}

static void mem_put(void *priv)
{
	if (leaked)
		return;
	base->put(priv);
	atomic_dec(&buffers);
}

static int queue_init(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	struct ctx *c = priv;
	int i;

	src->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	dst->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	for (i = 0; i < 2; i++) {
		struct vb2_queue *q = i ? dst : src;
		int ret;

		/* No imported buffers: a program may swap one while the firmware still reads it. Exporting ours is fine. */
		q->io_modes = VB2_MMAP;
		q->drv_priv = c;
		q->buf_struct_size = sizeof(struct buf);
		q->ops = &queue_ops;
		q->mem_ops = &mem_ops;
		q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
		q->lock = &c->queue_lock;
		q->dev = c->n->dev;
		ret = vb2_queue_init(q);
		if (ret)
			return ret;
	}
	return 0;
}

/* ---- ioctls ---- */

static int querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "pad-vdec", sizeof(cap->driver));
	strscpy(cap->card, "pad-vdec", sizeof(cap->card));
	return 0;
}

static int enum_out(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	struct pad_vdec_node *n = to_ctx(file)->n;

	if (f->index >= n->codecs)
		return -EINVAL;
	f->pixelformat = n->codec[f->index].fourcc;
	f->flags = V4L2_FMT_FLAG_COMPRESSED | V4L2_FMT_FLAG_DYN_RESOLUTION;
	return 0;
}

/* The firmware decides the layout, so there is one: the current one. */
static int enum_cap(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	struct ctx *c = to_ctx(file);

	if (f->index)
		return -EINVAL;
	guard(mutex)(&c->state);
	f->pixelformat = c->fmt.l->fourcc;
	strscpy(f->description, c->fmt.l->name, sizeof(f->description));
	return 0;
}

static const struct codec *find_codec(struct pad_vdec_node *n, u32 fourcc)
{
	int i;

	for (i = 0; i < n->codecs; i++)
		if (n->codec[i].fourcc == fourcc)
			return &n->codec[i];
	return NULL;
}

static int enum_framesizes(struct file *file, void *priv, struct v4l2_frmsizeenum *f)
{
	const struct codec *k = find_codec(to_ctx(file)->n, f->pixel_format);

	if (f->index || !k)
		return -EINVAL;
	f->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	f->stepwise = k->size;
	return 0;
}

static void put_colors(struct ctx *c, struct v4l2_pix_format_mplane *p)
{
	p->field = V4L2_FIELD_NONE;
	p->flags = 0;
	p->colorspace = c->colorspace;
	p->xfer_func = c->xfer;
	p->ycbcr_enc = c->ycbcr;
	p->quantization = c->quant;
}

static int g_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	struct ctx *c = to_ctx(file);
	int i;

	guard(mutex)(&c->state);
	put_colors(c, p);
	p->width = c->fmt.w;
	p->height = c->fmt.h;
	p->pixelformat = c->fmt.l->fourcc;
	p->num_planes = c->fmt.l->planes;
	for (i = 0; i < p->num_planes; i++)
		p->plane_fmt[i] = (struct v4l2_plane_pix_format){ .sizeimage = c->fmt.size[i], .bytesperline = c->fmt.w };
	return 0;
}

static int s_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	if (vb2_is_busy(cap_q(to_ctx(file))))
		return -EBUSY;
	return g_cap(file, priv, f);
}

static int g_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	struct ctx *c = to_ctx(file);

	guard(mutex)(&c->state);
	put_colors(c, p);
	p->width = c->out_w;
	p->height = c->out_h;
	p->pixelformat = c->codec;
	p->num_planes = 1;
	p->plane_fmt[0] = (struct v4l2_plane_pix_format){ .sizeimage = c->out_size };
	return 0;
}

static int try_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	struct pad_vdec_node *n = to_ctx(file)->n;
	const struct codec *k = find_codec(n, p->pixelformat) ?: &n->codec[0];
	u32 size = p->num_planes ? p->plane_fmt[0].sizeimage : 0, max_w, max_h;

	p->pixelformat = k->fourcc;
	/* The firmware names its limit lying down (2560x1440); upright video of the same size decodes as well. */
	max_w = p->height > p->width ? k->size.max_height : k->size.max_width;
	max_h = p->height > p->width ? k->size.max_width : k->size.max_height;
	p->width = clamp(p->width, k->size.min_width, max_w);
	p->height = clamp(p->height, k->size.min_height, max_h);
	p->num_planes = 1;
	p->field = V4L2_FIELD_NONE;
	p->flags = 0;
	size = max3(size, p->width * p->height * 3 / 4, (u32)SZ_256K);
	p->plane_fmt[0] = (struct v4l2_plane_pix_format){ .sizeimage = min_t(u32, PAGE_ALIGN(min_t(u32, size, MAX_BITSTREAM)), MAX_BITSTREAM) };
	return 0;
}

/* Before the stream's header is read: what a stream of the announced size will most likely need. */
static void guess_fmt(struct ctx *c)
{
	const struct codec *k = find_codec(c->n, c->codec);
	struct frame_fmt *f = &c->fmt;

	f->l = &layouts[0];
	/* As the firmware will do it: H.264 in steps of 16x32, the others 64x64. A wrong guess costs FFmpeg its first frame. */
	f->w = roundup(c->out_w, k ? max(k->size.step_width, 16U) : 64);
	f->h = roundup(c->out_h, k ? max(k->size.step_height, 32U) : 64);
	f->size[0] = f->w * f->h * 3 / 2;
	f->size[1] = 0;
	f->crop = (struct v4l2_rect){ 0, 0, c->out_w, c->out_h };
	f->frames = 4;
}

static int s_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	struct ctx *c = to_ctx(file);
	int ret;

	if (vb2_is_busy(out_q(c)))
		return -EBUSY;
	ret = try_out(file, priv, f);
	if (ret)
		return ret;
	if (p->pixelformat != c->codec && vb2_is_busy(cap_q(c)))
		return -EBUSY;
	guard(mutex)(&c->state);
	if (p->pixelformat != c->codec)
		c->header = false;
	c->codec = p->pixelformat;
	c->out_w = p->width;
	c->out_h = p->height;
	c->out_size = p->plane_fmt[0].sizeimage;
	c->colorspace = p->colorspace;
	c->xfer = p->xfer_func;
	c->ycbcr = p->ycbcr_enc;
	c->quant = p->quantization;
	if (!c->header && !vb2_is_busy(cap_q(c)))
		guess_fmt(c);
	return 0;
}

static int g_selection(struct file *file, void *priv, struct v4l2_selection *s)
{
	struct ctx *c = to_ctx(file);

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	guard(mutex)(&c->state);
	switch (s->target) {
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		s->r = c->fmt.crop;
		return 0;
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		s->r = (struct v4l2_rect){ 0, 0, c->fmt.w, c->fmt.h };
		return 0;
	}
	return -EINVAL;
}

static int decoder_cmd(struct file *file, void *priv, struct v4l2_decoder_cmd *cmd)
{
	struct ctx *c = to_ctx(file);
	int ret = v4l2_m2m_ioctl_try_decoder_cmd(file, priv, cmd);

	if (ret)
		return ret;
	scoped_guard(mutex, &c->state) {
		if (c->drain)
			return -EBUSY;
		if (cmd->cmd == V4L2_DEC_CMD_START) {
			c->stopped = false;
			if (!c->change)
				c->want_last = false;
			vb2_clear_last_buffer_dequeued(cap_q(c));
		} else if (c->out_on && !c->stopped) {
			c->drain = true;
			c->drain_left = v4l2_m2m_num_src_bufs_ready(c->fh.m2m_ctx);
		}
	}
	go_on(c);
	return 0;
}

static int subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_EOS)
		return v4l2_event_subscribe(fh, sub, 2, NULL);
	if (sub->type == V4L2_EVENT_SOURCE_CHANGE)
		return v4l2_src_change_event_subscribe(fh, sub);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

static const struct v4l2_ioctl_ops ioctl_ops = {
	.vidioc_querycap = querycap,
	.vidioc_enum_fmt_vid_out = enum_out,
	.vidioc_enum_fmt_vid_cap = enum_cap,
	.vidioc_enum_framesizes = enum_framesizes,
	.vidioc_g_fmt_vid_cap_mplane = g_cap,
	.vidioc_try_fmt_vid_cap_mplane = g_cap,
	.vidioc_s_fmt_vid_cap_mplane = s_cap,
	.vidioc_g_fmt_vid_out_mplane = g_out,
	.vidioc_try_fmt_vid_out_mplane = try_out,
	.vidioc_s_fmt_vid_out_mplane = s_out,
	.vidioc_g_selection = g_selection,
	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
	.vidioc_try_decoder_cmd = v4l2_m2m_ioctl_try_decoder_cmd,
	.vidioc_decoder_cmd = decoder_cmd,
	.vidioc_subscribe_event = subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static int g_volatile(struct v4l2_ctrl *ctrl)
{
	struct ctx *c = container_of(ctrl->handler, struct ctx, ctrls);

	ctrl->val = clamp_t(u32, READ_ONCE(c->fmt.frames), 1, VB2_MAX_FRAME);
	return 0;
}

static const struct v4l2_ctrl_ops ctrl_ops = { .g_volatile_ctrl = g_volatile };

/* ---- open and close ---- */

static int node_open(struct file *file)
{
	struct pad_vdec_node *n = video_drvdata(file);
	struct v4l2_ctrl *ctrl;
	struct ctx *c;
	int ret;

	if (!try_module_get(n->owner))
		return -ENODEV;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c) {
		module_put(n->owner);
		return -ENOMEM;
	}
	c->n = n;
	mutex_init(&c->queue_lock);
	mutex_init(&c->state);
	INIT_WORK(&c->job, job);
	INIT_WORK(&c->give, give);
	c->codec = n->codec[0].fourcc;
	c->out_w = clamp(1280U, n->codec[0].size.min_width, n->codec[0].size.max_width);
	c->out_h = clamp(720U, n->codec[0].size.min_height, n->codec[0].size.max_height);
	c->out_size = SZ_1M;
	c->colorspace = V4L2_COLORSPACE_REC709;
	guess_fmt(c);
	v4l2_fh_init(&c->fh, &n->vdev);
	v4l2_ctrl_handler_init(&c->ctrls, 1);
	ctrl = v4l2_ctrl_new_std(&c->ctrls, &ctrl_ops, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, 1, VB2_MAX_FRAME, 1, 1);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE;
	ret = c->ctrls.error;
	if (ret)
		goto err;
	c->fh.ctrl_handler = &c->ctrls;
	c->fh.m2m_ctx = v4l2_m2m_ctx_init(n->m2m, c, queue_init);
	if (IS_ERR(c->fh.m2m_ctx)) {
		ret = PTR_ERR(c->fh.m2m_ctx);
		goto err;
	}
	c->fh.m2m_ctx->q_lock = &c->queue_lock;
	/* can_run() decides alone: a header needs no frame, the end of a stream needs neither */
	c->fh.m2m_ctx->ignore_cap_streaming = true;
	v4l2_m2m_set_src_buffered(c->fh.m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(c->fh.m2m_ctx, true);
	v4l2_fh_add(&c->fh, file);
	return 0;
err:
	v4l2_ctrl_handler_free(&c->ctrls);
	v4l2_fh_exit(&c->fh);
	kfree(c);
	module_put(n->owner);
	return ret;
}

static int node_release(struct file *file)
{
	struct ctx *c = to_ctx(file);
	struct pad_vdec_node *n = c->n;
	struct pad_vdec_ses *ses;

	/* Stop, then end the session, and only then free the queues: a late message from the firmware still looks at them. */
	scoped_guard(mutex, &c->queue_lock) {
		v4l2_m2m_streamoff(file, c->fh.m2m_ctx, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
		v4l2_m2m_streamoff(file, c->fh.m2m_ctx, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	}
	scoped_guard(mutex, &c->state) {
		ses = c->ses;
		c->ses = NULL;
	}
	cancel_work_sync(&c->give);
	if (ses)
		pad_vdec_close(ses);		/* after this, nobody calls ses_ready() */
	if (c->uses_fw)
		pad_vdec_put(n->d);
	if (!pad_vdec_may_free(n->d))
		leaked = true;
	cancel_work_sync(&c->give);
	v4l2_m2m_ctx_release(c->fh.m2m_ctx);
	v4l2_fh_del(&c->fh, file);
	v4l2_fh_exit(&c->fh);
	v4l2_ctrl_handler_free(&c->ctrls);
	kfree(c);
	module_put(n->owner);
	return 0;
}

static const struct v4l2_file_operations file_ops = {
	.owner = THIS_MODULE,
	.open = node_open,
	.release = node_release,
	.poll = v4l2_m2m_fop_poll,
	.mmap = v4l2_m2m_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

static int read_codecs(struct pad_vdec_node *n)
{
	struct vdec_fmt *f __free(kvfree) = kvcalloc(VDEC_CAPS, sizeof(*f), GFP_KERNEL);
	struct vdec_size *s __free(kvfree) = kvcalloc(VDEC_CAPS, sizeof(*s), GFP_KERNEL);
	int ret, i, k;

	if (!f || !s)
		return -ENOMEM;
	ret = pad_vdec_get(n->d);
	if (ret)
		return ret;
	ret = pad_vdec_query(n->d, VDEC_CAP_FORMATS, f, VDEC_CAPS * sizeof(*f));
	if (!ret)
		ret = pad_vdec_query(n->d, VDEC_CAP_SIZES, s, VDEC_CAPS * sizeof(*s));
	pad_vdec_put(n->d);
	if (ret)
		return ret;
	for (i = 0; i < VDEC_CAPS && n->codecs < ARRAY_SIZE(n->codec); i++) {
		struct codec *c = &n->codec[n->codecs];
		u32 fourcc = pad_vdec_fourcc(f[i].fourcc);

		if (!fourcc || f[i].type != VDEC_FMT_DECODER || find_codec(n, fourcc))
			continue;
		*c = (struct codec){ fourcc, { 64, 1920, 1, 64, 1088, 1 } };
		for (k = 0; k < VDEC_CAPS; k++)
			if (s[k].fourcc == f[i].fourcc && s[k].min_w && s[k].min_w <= s[k].max_w && s[k].max_w <= MAX_SIDE &&
			    s[k].min_h && s[k].min_h <= s[k].max_h && s[k].max_h <= MAX_SIDE)
				c->size = (struct v4l2_frmsize_stepwise){ s[k].min_w, s[k].max_w, s[k].step_w ?: 1,
					s[k].min_h, s[k].max_h, s[k].step_h ?: 1 };
		n->codecs++;
	}
	return n->codecs ? 0 : -ENODEV;
}

/* Asks the firmware what it can do, once. owner: the module that provides d, kept loaded while the node is open. */
struct pad_vdec_node *pad_vdec_v4l2_register(struct device *dev, struct pad_vdec *d, struct module *owner,
					    const struct vb2_mem_ops *mem)
{
	struct pad_vdec_node *n;
	struct video_device *v;
	int ret;

	if (test_and_set_bit(0, &registered))
		return ERR_PTR(-EBUSY);
	n = kzalloc(sizeof(*n), GFP_KERNEL);
	if (!n) {
		clear_bit(0, &registered);
		return ERR_PTR(-ENOMEM);
	}
	base = mem ?: &vb2_dma_contig_memops;
	mem_ops = *base;
	mem_ops.alloc = mem_alloc;
	mem_ops.put = mem_put;
	n->dev = dev;
	n->d = d;
	n->owner = owner;
	ret = read_codecs(n);
	if (ret)
		goto err_free;
	n->wq = alloc_workqueue("pad-vdec-job", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!n->wq) {
		ret = -ENOMEM;
		goto err_free;
	}
	strscpy(n->v4l2.name, "pad-vdec", sizeof(n->v4l2.name));	/* else it wants dev->driver, which may not exist */
	ret = v4l2_device_register(dev, &n->v4l2);
	if (ret)
		goto err_wq;
	n->m2m = v4l2_m2m_init(&m2m_ops);
	if (IS_ERR(n->m2m)) {
		ret = PTR_ERR(n->m2m);
		goto err_v4l2;
	}
	v = &n->vdev;
	strscpy(v->name, "pad-vdec", sizeof(v->name));
	v->fops = &file_ops;
	v->ioctl_ops = &ioctl_ops;
	v->release = video_device_release_empty;
	v->v4l2_dev = &n->v4l2;
	v->vfl_dir = VFL_DIR_M2M;
	v->device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	video_set_drvdata(v, n);
	ret = video_register_device(v, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;
	return n;
err_m2m:
	v4l2_m2m_release(n->m2m);
err_v4l2:
	v4l2_device_unregister(&n->v4l2);
err_wq:
	destroy_workqueue(n->wq);
err_free:
	kfree(n);
	clear_bit(0, &registered);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(pad_vdec_v4l2_register);

void pad_vdec_v4l2_unregister(struct pad_vdec_node *n)
{
	video_unregister_device(&n->vdev);
	v4l2_m2m_release(n->m2m);
	v4l2_device_unregister(&n->v4l2);
	destroy_workqueue(n->wq);
	kfree(n);
	clear_bit(0, &registered);
}
EXPORT_SYMBOL_GPL(pad_vdec_v4l2_unregister);

MODULE_DESCRIPTION("Moto Pad 2026: video decoder, V4L2");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
