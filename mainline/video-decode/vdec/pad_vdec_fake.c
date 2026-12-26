// SPDX-License-Identifier: GPL-2.0
/*
 * Emulator only: a pretend decoder with a pretend firmware, to test pad_vdec_v4l2.c from a program (v4l2-test.c). It "decodes" the made-up
 * bitstream of fake_stream.h: shows frames in display order, keeps references, and breaks when the stream says so.
 */
#include <linux/clk-provider.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/videodev2.h>
#include <linux/workqueue.h>
#include <dt-bindings/clock/mediatek,mt6835-clock.h>
#include <dt-bindings/power/mediatek,mt6835-power.h>
#include "fake_stream.h"
#include "pad_vdec.h"
#include "pad_vdec_hw.h"
#include "vcp_mem.h"

static int mode;			/* VDEC_PAIRED or VDEC_FRAMES_AHEAD */
module_param(mode, int, 0444);
static bool hw;			/* through pad_vdec_hw.c and modelled registers, instead of directly */
module_param(hw, bool, 0444);
static bool noready;		/* hw: the firmware does not start */
module_param(noready, bool, 0444);
static bool nostop;
module_param(nostop, bool, 0444);
static int deaths, bad, sessions, rests, naps;	/* bad: things the driver must never do. rests: stops without a session. naps: power lost asleep */
module_param(deaths, int, 0444);
module_param(bad, int, 0444);
module_param(sessions, int, 0444);
module_param(rests, int, 0444);
module_param(naps, int, 0444);

#define SLOTS 4
#define SLOT 0x3000
#define AHEAD 3
#define oops(fmt, ...) do { bad++; pr_err("fake firmware: BUG in driver: " fmt "\n", ##__VA_ARGS__); } while (0)

struct pic { u64 fb, ts, y; u32 id; bool used, shown, ref, no_out; };
struct slot {
	u32 cookie, codec, w, h;
	struct vdec_mem mem, work;
	struct pic pic[VDEC_RING];
	struct { struct fake_au au; u64 ts, bs; u32 size; } q[AHEAD + 1];
	struct vdec_give_fb given[VDEC_RING];
	int nq, ngiven, drain;		/* drain: 1 + type */
	u64 ref[2];
	bool more;
};

static struct fake {
	struct platform_device *pdev;
	struct pad_vdec *d;
	struct pad_vdec_node *node;
	void *shm;
	u64 iova;
	struct workqueue_struct *wq;
	DECLARE_KFIFO(in, struct vdec_obj, 64);
	spinlock_t lock;
	struct work_struct work;
	struct completion answered;
	struct vdec_obj answer;
	bool stopped, booted;
	struct slot slot[SLOTS];
} fake;

static int take(void *hw, const struct vdec_obj *o, unsigned int words)
{
	if (*(const u32 *)o->buf >= 0xd000) {
		fake.answer = *o;
		complete(&fake.answered);
		return 0;
	}
	if (!kfifo_in_spinlocked(&fake.in, o, 1, &fake.lock))
		return -EBUSY;
	queue_work(fake.wq, &fake.work);
	return 0;
}

static int hw_alloc(void *hw, struct pad_vdec_buf *b)
{
	b->priv = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO, get_order(b->size));
	b->iova = b->priv ? virt_to_phys(b->priv) : 0;
	return b->priv ? 0 : -ENOMEM;
}

static void hw_free(void *hw, struct pad_vdec_buf *b) { free_pages((unsigned long)b->priv, get_order(b->size)); }
static int hw_power(void *hw, bool on) { return 0; }

static int hw_dead(void *hw)
{
	deaths++;
	WRITE_ONCE(fake.stopped, true);
	complete(&fake.answered);
	cancel_work_sync(&fake.work);
	msleep(20);
	return nostop ? -EBUSY : 0;
}

static const struct pad_vdec_ops ops = { take, hw_alloc, hw_free, hw_power, hw_dead };

static void model_message(int id, const void *data, int words);
static void model_check_decoder(void);
static void model_check_buffer(int win, u64 a);

static void tell(int ch, void *msg, u32 len)
{
	struct vdec_obj o = { .id = ch, .len = len };

	memcpy(o.buf, msg, len);
	if (hw)
		model_message(1, &o, VDEC_OBJ_WORDS);
	else if (!READ_ONCE(fake.stopped))
		pad_vdec_rx(fake.d, &o);
}

static bool ask(void *msg, u32 len)
{
	reinit_completion(&fake.answered);
	tell(VDEC_CH_COMMON, msg, len);
	if (READ_ONCE(fake.stopped) || !wait_for_completion_timeout(&fake.answered, 10 * HZ) || READ_ONCE(fake.stopped))
		return false;
	memcpy(msg, fake.answer.buf, len);
	return true;
}

static struct vdec_vsi *vsi(struct slot *s) { return fake.shm + (s - fake.slot) * SLOT; }
static struct vdec_head head(u32 id, u32 cookie) { return (struct vdec_head){ .msg_id = id, .ctx_id = cookie, .ap_inst = cookie }; }

static bool put(struct slot *s, u32 id)
{
	struct vdec_ack q = { .h = head(id, s->cookie) };

	return ask(&q, sizeof(q));
}

static void push(struct vdec_fb_ring *r, u64 fb, u64 ts, u32 flag)
{
	if (r->count >= VDEC_RING)
		oops("frame list full");
	r->fb[r->wr] = (struct vdec_fb_entry){ .fb = fb, .timestamp = ts, .flag = flag };
	r->wr = (r->wr + 1) % VDEC_RING;
	r->count++;
}

static void push_bs(struct slot *s, u64 bs)
{
	struct vdec_bs_ring *r = &vsi(s)->free_bs;

	r->bs[r->wr] = bs;
	r->wr = (r->wr + 1) % VDEC_RING;
	r->count++;
}

/* Show what is due (all: everything), then let go of what nobody needs. */
static void output(struct slot *s, bool all)
{
	struct pic *p, *first;
	int i, wait;

	for (;;) {
		first = NULL;
		for (i = wait = 0; i < VDEC_RING; i++) {
			p = &s->pic[i];
			if (!p->used || p->shown)
				continue;
			wait++;
			if (!first || p->id < first->id)
				first = p;
		}
		if (!first || (!all && wait <= FAKE_REORDER))
			break;
		push(&vsi(s)->disp, first->fb, (u64)(u32)div_s64(first->ts, 1000) * 1000, first->no_out);
		first->shown = true;
	}
	for (i = 0; i < VDEC_RING; i++) {
		p = &s->pic[i];
		if (p->used && p->shown && (all || (p->fb != s->ref[0] && p->fb != s->ref[1]))) {
			if (*(u64 *)phys_to_virt(p->y) != p->id)
				oops("frame %u was overwritten while the firmware used it", p->id);
			p->used = false;
			push(&vsi(s)->free_fb, p->fb, 0, 0);
		}
	}
	if (all)
		s->ref[0] = s->ref[1] = 0;
}

/* bs: the bitstream buffer to give back, 0: the caller does that */
static bool decode(struct slot *s, const struct fake_au *au, u64 ts, u64 fb, u64 y, u64 bs, u32 size)
{
	struct pic *p;

	if (!fb || fb > VDEC_RING) {
		oops("frame number %llu", fb);
		return true;
	}
	p = &s->pic[fb - 1];
	if (p->used)
		oops("frame %llu given twice", fb);
	if (!put(s, VDEC_FW_LOCK_CORE))
		return false;
	model_check_decoder();
	model_check_buffer(WIN_FRAMES, y);
	memset(phys_to_virt(y), 0, 64);
	*(u64 *)phys_to_virt(y) = au->id;
	*(u64 *)(phys_to_virt(y) + size - 8) = au->id;
	if (!put(s, VDEC_FW_UNLOCK_CORE))
		return false;
	if (au->flags & FAKE_KEY)
		output(s, true);
	*p = (struct pic){ .fb = fb, .ts = ts, .y = y, .id = au->id, .used = true, .no_out = au->flags & FAKE_NO_OUTPUT };
	if (!(au->flags & FAKE_B)) {
		s->ref[1] = s->ref[0];
		s->ref[0] = fb;
	}
	output(s, false);
	if (bs)
		push_bs(s, bs);
	return put(s, VDEC_FW_PUT_FRAME);
}

static void let_go(struct slot *s)		/* flush: nothing is shown any more */
{
	int i;

	for (i = 0; i < VDEC_RING; i++)
		if (s->pic[i].used) {
			s->pic[i].used = false;
			push(&vsi(s)->free_fb, s->pic[i].fb, 0, 0);
		}
	for (i = 0; i < s->ngiven; i++)
		push(&vsi(s)->free_fb, s->given[i].fb, 0, 0);
	for (i = 0; i < s->nq; i++)
		push_bs(s, s->q[i].bs);
	s->ngiven = s->nq = s->drain = 0;
	s->ref[0] = s->ref[1] = 0;
}

static struct vdec_give_fb take_given(struct slot *s)
{
	struct vdec_give_fb g = s->given[0];

	memmove(s->given, s->given + 1, --s->ngiven * sizeof(g));
	return g;
}

static void work_ahead(struct slot *s)
{
	while (s->nq && s->ngiven) {
		struct vdec_give_fb g = take_given(s);
		struct fake_au au = s->q[0].au;
		u64 ts = s->q[0].ts, bs = s->q[0].bs;
		u32 size = s->q[0].size;	/* the picture size may have changed since */

		memmove(s->q, s->q + 1, --s->nq * sizeof(s->q[0]));
		vsi(s)->ipi_blocked = 0;
		if (!decode(s, &au, ts, g.fb, g.y, bs, size))
			return;
	}
	if (s->nq || !s->drain)
		return;
	output(s, true);
	if (s->drain == 1 + VDEC_DRAIN) {
		struct vdec_ack a = { .h = head(VDEC_RESET + VDEC_ANSWER, s->cookie) };

		s->drain = 0;
		tell(VDEC_CH_COMMON, &a, sizeof(a));
	} else if (s->ngiven) {
		s->drain = 0;
		push(&vsi(s)->free_fb, take_given(s).fb, 0, 1);
		put(s, VDEC_FW_PUT_FRAME);
	} else {
		put(s, VDEC_FW_PUT_FRAME);
	}
}

static void start(struct slot *s, struct vdec_start *m)
{
	struct vdec_ack a = { .h = head(VDEC_START + VDEC_ANSWER, s->cookie) };
	struct vdec_vsi *v = vsi(s);
	struct fake_au au = *(struct fake_au *)phys_to_virt(v->dec.bs_dma);
	bool run = false;

	v->dec.changed = 0;
	model_check_buffer(WIN_BITSTREAM, v->dec.bs_dma);
	if (m->data[0] < sizeof(au) || au.magic != FAKE_MAGIC || (au.flags & FAKE_BROKEN)) {
		a.h.status = -1;
	} else if (au.flags & FAKE_DIE) {
		return;
	} else if (au.flags & FAKE_UNSUPPORTED) {
		v->dec.changed = VDEC_CHG_UNSUPPORTED;
	} else if (!s->w && !(au.flags & FAKE_KEY)) {
		v->dec.changed = VDEC_CHG_NEED_HEADER;
	} else if ((au.flags & FAKE_KEY) && (au.w != s->w || au.h != s->h)) {
		u32 w = ALIGN(au.w, 64), h = ALIGN(au.h, 64);

		s->w = au.w;
		s->h = au.h;
		v->pic = (struct vdec_pic){ au.w, au.h, w, h, { w * h * 3 / 2 }, 8, 0, v4l2_fourcc('M', '2', '1', 'S') };
		v->crop = (struct vdec_rect){ 0, 0, au.w, au.h };
		v->dec.dpb_sz = FAKE_FRAMES - 1;
		v->dec.changed = VDEC_CHG_RES;
	} else if (mode == VDEC_FRAMES_AHEAD) {
		if (s->nq > AHEAD) {
			oops("bitstream while blocked");
			s->nq = AHEAD;
		}
		s->q[s->nq].au = au;
		s->q[s->nq].bs = v->dec.bs;
		s->q[s->nq].size = v->pic.fb_sz[0];
		s->q[s->nq++].ts = v->dec.timestamp;
		v->ipi_blocked = s->nq >= AHEAD;
		run = true;
	} else if (!v->dec.fb) {
		oops("no frame");
		v->dec.changed = VDEC_CHG_MORE_FRAMES;
	} else if ((au.flags & FAKE_MORE) && !s->more) {	/* keeps this frame as a reference and wants another */
		s->more = true;
		s->pic[v->dec.fb - 1] = (struct pic){ .fb = v->dec.fb, .y = v->dec.fb_dma[0], .id = 7, .used = true, .shown = true };
		*(u64 *)phys_to_virt(v->dec.fb_dma[0]) = 7;
		v->dec.changed = VDEC_CHG_MORE_FRAMES;
	} else {
		s->more = false;
		if (!decode(s, &au, v->dec.timestamp, v->dec.fb, v->dec.fb_dma[0], 0, v->pic.fb_sz[0]))
			return;
	}
	if (!run)
		push_bs(s, v->dec.bs);		/* read with frames given ahead: only once it is decoded */
	tell(VDEC_CH_COMMON, &a, sizeof(a));
	if (run)
		work_ahead(s);
}

static void init(struct vdec_init *m)
{
	struct vdec_init_ack a = { .h = head(VDEC_INIT + VDEC_ANSWER, m->ap_inst) };
	struct slot *s = NULL;
	int i;

	for (i = 0; i < SLOTS && !s; i++)
		if (!fake.slot[i].cookie)
			s = &fake.slot[i];
	if (!s) {
		a.h.status = -2;
		tell(VDEC_CH_COMMON, &a, sizeof(a));
		return;
	}
	memset(s, 0, sizeof(*s));
	memset(vsi(s), 0, sizeof(struct vdec_vsi));
	s->cookie = m->ap_inst;
	for (i = 1; i <= 12; i++) {
		struct vdec_ack q = { .h = head(VDEC_FW_CHECK_CODEC, s->cookie), .codec_id = i };

		if (!ask(&q, sizeof(q)))
			return;
		if (q.h.msg_id != VDEC_CHECK_CODEC_DONE)
			oops("answer %#x", q.h.msg_id);
		if (!q.h.status)
			s->codec = i;
	}
	{
		struct vdec_mem_op q = { .h = head(VDEC_FW_MEM_ALLOC, s->cookie), .mem = { .type = VDEC_MEM_HW, .len = 100000 } };

		if (!ask(&q, sizeof(q)))
			return;
		s->mem = q.mem;
		q = (struct vdec_mem_op){ .h = head(VDEC_FW_MEM_ALLOC, s->cookie), .mem = { .type = VDEC_MEM_SW, .len = 700000 } };
		if (!ask(&q, sizeof(q)))
			return;
		s->work = q.mem;
		model_check_buffer(WIN_FRAMES, s->mem.iova);
		model_check_buffer(WIN_WORK, s->work.iova);
	}
	vsi(s)->input_driven = mode;
	sessions++;
	a.fw_inst = fake.iova + (s - fake.slot) * SLOT;
	tell(VDEC_CH_COMMON, &a, sizeof(a));
}

static void fw_work(struct work_struct *w)
{
	struct vdec_obj o;

	if (hw && !fake.booted) {
		struct vdec_mem_op q = { .h = head(VDEC_FW_MEM_ALLOC, 0), .mem = { .type = VDEC_MEM_SHM } };
		u32 size = VCP_TCM_SIZE;

		fake.booted = true;
		msleep(20);
		model_message(2, &size, 1);		/* one the driver has no use for */
		if (noready)
			return;
		model_message(VCP_READY_0, &size, 1);
		if (!ask(&q, sizeof(q)))
			return;
		if (q.mem.iova != fake.iova || q.mem.len != VDEC_SHM_SIZE || q.fw_addr[0] != vcp_pack(fake.iova + 0x200000))
			oops("shared memory at %#llx", q.mem.iova);
	}
	while (!READ_ONCE(fake.stopped) && kfifo_out_spinlocked(&fake.in, &o, 1, &fake.lock)) {
		struct vdec_cmd *m = (void *)o.buf;
		struct vdec_ack a = { .h = head(m->msg_id + VDEC_ANSWER, m->ctx_id) };
		struct slot *s = &fake.slot[((m->fw_inst - fake.iova) / SLOT) % SLOTS];

		if (m->msg_id != VDEC_INIT && m->msg_id != VDEC_QUERY_CAP && s->cookie != m->ctx_id)
			oops("command %#x for a closed session", m->msg_id);
		switch (m->msg_id) {
		case VDEC_INIT:
			init((void *)o.buf);
			continue;
		case VDEC_QUERY_CAP: {
			struct vdec_query *q = (void *)o.buf;
			struct vdec_query_ack r = { .h = head(VDEC_QUERY_CAP + VDEC_ANSWER, q->h.ap_inst), .id = q->id };
			void *p = fake.shm + SLOTS * SLOT;

			r.fw_data = fake.iova + SLOTS * SLOT;
			memset(p, 0, 0x2000);
			if (q->id == VDEC_CAP_FORMATS) {
				struct vdec_fmt *f = p;

				f[0] = (struct vdec_fmt){ v4l2_fourcc('M', '2', '1', 'S'), 2, 1 };
				f[1] = (struct vdec_fmt){ V4L2_PIX_FMT_H264, 0, 1 };
				f[2] = (struct vdec_fmt){ v4l2_fourcc('H', '2', '6', '5'), 0, 1 };
				f[3] = (struct vdec_fmt){ v4l2_fourcc('H', 'E', 'I', 'F'), 0, 1 };
				f[4] = (struct vdec_fmt){ V4L2_PIX_FMT_VP9, 0, 1 };
				f[5] = (struct vdec_fmt){ v4l2_fourcc('A', 'V', '1', '0'), 0, 1 };
				f[6] = (struct vdec_fmt){ V4L2_PIX_FMT_H264, 1, 1 };
			} else {
				struct vdec_size *z = p;

				z[0] = (struct vdec_size){ V4L2_PIX_FMT_H264, 0, 0, 0, 64, 2560, 16, 64, 2560, 16 };
				z[1] = (struct vdec_size){ v4l2_fourcc('H', '2', '6', '5'), 0, 0, 0, 64, 2560, 8, 64, 2560, 8 };
			}
			tell(VDEC_CH_COMMON, &r, sizeof(r));
			continue;
		}
		case VDEC_START:
			start(s, (void *)o.buf);
			continue;
		case VDEC_SET_PARAM: {
			struct vdec_param *p = (void *)o.buf;

			if (p->id != VDEC_PAR_FRAME_SIZE && p->id != VDEC_PAR_FRAME_COUNT)
				a.h.status = -1;
			break;
		}
		case VDEC_FRAME_BUFFER: {
			struct vdec_give_fb *g = (void *)((struct vdec_param *)o.buf)->data;

			tell(VDEC_CH_RESOURCE, &a, sizeof(a));
			if (mode != VDEC_FRAMES_AHEAD)
				oops("frame not asked for");
			if (g->fb) {
				if (g->fb > VDEC_RING || s->pic[g->fb - 1].used)
					oops("frame %llu given twice", g->fb);
				s->given[s->ngiven++] = *g;
				work_ahead(s);
			}
			continue;
		}
		case VDEC_RESET:
			if (m->drain_type == VDEC_FLUSH) {
				let_go(s);
			} else if (mode == VDEC_FRAMES_AHEAD) {
				s->drain = 1 + m->drain_type;
				if (m->drain_type == VDEC_DRAIN_EOS)
					tell(VDEC_CH_COMMON, &a, sizeof(a));
				work_ahead(s);
				continue;
			} else {
				output(s, true);
			}
			break;
		case VDEC_DEINIT: {
			struct vdec_mem_op q = { .h = head(VDEC_FW_MEM_FREE, s->cookie), .mem = s->mem };

			if (!ask(&q, sizeof(q)))
				return;
			q = (struct vdec_mem_op){ .h = head(VDEC_FW_MEM_FREE, s->cookie), .mem = s->work };
			if (!ask(&q, sizeof(q)))
				return;
			s->cookie = 0;
			break;
		}
		}
		tell(VDEC_CH_COMMON, &a, sizeof(a));
	}
}

/* ---- hw=1: the co-processor's and decoder's registers, power domain and clocks, as far as the driver may use them ---- */

static struct model {
	spinlock_t lock;
	u32 core0[64], mbox[VCP_MBOXES][64], pend[VCP_MBOXES], set, gipc, gates[2], larb[256], mux[2];
	bool dapc, power;
	int virq[VCP_MBOXES], slow;
	struct delayed_work read;
	struct pad_hw_io io;
	struct pad_hw *h;
	struct generic_pm_domain pd, *pds[MT6835_POWER_DOMAIN_MM_PROC_DORMANT + 1];
	struct genpd_onecell_data pdd;
	struct clk_hw *clk[4];
	struct device_node *np_pd, *np_clk;
	bool have_pd, have_clk, bus;
} *model;	/* on the heap: the power domain in it stays registered when the firmware cannot be stopped */
#define m (*model)

static void model_read(struct work_struct *w)		/* the firmware has read its mailbox */
{
	guard(spinlock_irqsave)(&m.lock);
	m.set = 0;
}

static u32 m_rd(void *p, int block, u32 off)
{
	int k = block - HW_MBOX0;

	guard(spinlock_irqsave)(&m.lock);
	if (!m.dapc && block != HW_VDECSYS && block != HW_LARB4)
		oops("co-processor register read while closed: fatal on the tablet");
	if ((block == HW_VDECSYS || block == HW_LARB4) && !m.power)
		oops("decoder register read without power");
	switch (block) {
	case HW_CORE0:
		return m.core0[off / 4];
	case HW_CFG:
		return off == VCP_GIPC_SET || off == VCP_GIPC_CLR ? m.gipc : 0;
	case HW_VDECSYS:
		return off == 0 ? m.gates[0] : off == 8 ? m.gates[1] : 0;
	case HW_LARB4:
		if (!(m.gates[1] & 1))
			oops("larb read without clock");
		return m.larb[off / 4];
	}
	if (block >= HW_MBOX0 && k < VCP_MBOXES)
		return off == VCP_MBOX_CLR ? m.pend[k] : off == VCP_MBOX_SET ? (k ? 0 : m.set) : off < 256 ? m.mbox[k][off / 4] : 0;
	oops("read of block %d", block);
	return 0;
}

static void m_wr(void *p, int block, u32 off, u32 v)
{
	int k = block - HW_MBOX0;
	struct vdec_obj o;

	scoped_guard(spinlock_irqsave, &m.lock) {
		if ((block == HW_VDECSYS || block == HW_LARB4) && !m.power)
			oops("decoder register written without power");
		if (block == HW_CORE0) {
			if (off != VCP_GPR1 && off != VCP_GPR2 && off != VCP_GPR5)
				oops("write to core register %#x", off);
			m.core0[off / 4] = v;
		} else if (block == HW_CFG && off == VCP_GIPC_CLR) {
			m.gipc &= ~v;
		} else if (block == HW_CFG) {
			if (off != VCP_GIPC_SET || v != VCP_GIPC_HALT)
				oops("write to general register %#x", off);
			m.gipc |= v;			/* stays, also through a reset */
			if (!nostop) {
				m.core0[VCP_GPR5 / 4] = VCP_READY_TO_STOP;
				m.core0[VCP_STATUS / 4] = VCP_HALTED;
			}
			WRITE_ONCE(fake.stopped, true);
			complete(&fake.answered);
		} else if (block == HW_VDECSYS) {
			if (off == 0 || off == 8)
				m.gates[off / 8] |= v;
			else
				m.gates[off / 8] &= ~v;
		} else if (block == HW_LARB4) {
			if (!(m.gates[1] & 1))
				oops("larb written without clock");
			m.larb[off / 4] = v;
		} else if (off == VCP_MBOX_CLR) {
			m.pend[k] &= ~v;
		} else if (off < 256) {
			if (!k && m.set)
				oops("mailbox written before it was read");
			m.mbox[k][off / 4] = v;
		} else if (off == VCP_MBOX_SET && !k && v == 1) {
			memcpy(&o, m.mbox[0], sizeof(o));
			m.set = 1;
		} else {
			oops("mailbox %d register %#x", k, off);
		}
	}
	if (block == HW_MBOX0 && off == VCP_MBOX_SET) {
		if (take(NULL, &o, VDEC_OBJ_WORDS))
			oops("too many commands");
		if (++m.slow % 7)
			model_read(NULL);
		else
			schedule_delayed_work(&m.read, 1);
	}
}

static int m_bus(void *p, bool on)
{
	if (m.bus == on || (m.core0[VCP_RSTN / 4] & 1))
		oops("way to memory switched %s at the wrong time", on ? "on" : "off");
	m.bus = on;
	return 0;
}

static long m_smc(void *p, u32 fn, u32 a, u32 b)
{
	int i;

	if (fn == VCP_SMC_DAPC) {
		m.dapc = a;
	} else if (fn == VCP_SMC_CONTROL && a == VCP_RESET_RELEASE) {
		if (!m.dapc || m.core0[VCP_GPR1 / 4] != vcp_pack(fake.iova) || m.core0[VCP_GPR2 / 4] != VCP_SHARE_SIZE || (m.mux[0] & 1) != 1)
			oops("started before everything is set up");
		if (!m.bus)
			oops("started without a way to memory");
		if (memchr_inv(fake.shm, 0, VDEC_SHM_SIZE))
			oops("started with old data in the shared memory");
		if (m.gipc)
			oops("started with an old stop request pending: the firmware halts at once");
		m.core0[VCP_RSTN / 4] |= 1;
		m.core0[VCP_STATUS / 4] = 0;
		kfifo_reset(&fake.in);
		memset(fake.slot, 0, sizeof(fake.slot));
		fake.booted = false;
		m.set = 0;
		WRITE_ONCE(fake.stopped, false);
		queue_work(fake.wq, &fake.work);
	} else if (fn == VCP_SMC_CONTROL && a == VCP_RESET_SET) {
		if (!m.dapc)
			oops("reset with the protection off");
		cancel_work_sync(&fake.work);
		for (i = 0; i < SLOTS && !fake.slot[i].cookie; i++)
			;
		if (i < SLOTS)
			deaths++;
		else
			rests++;
		if (!nostop)
			m.core0[VCP_RSTN / 4] &= ~1;
	} else {
		oops("secure call %#x %u", fn, a);
	}
	return 0;
}

static void m_irqs(void *p, const int *virq) { memcpy(m.virq, virq, sizeof(m.virq)); }

static void model_message(int id, const void *data, int words)
{
	int k, bit = vcp_pin_bit(id, 0, &k), i;

	for (i = 0; i < 20000 && (READ_ONCE(m.pend[k]) & BIT(bit)); i++) {	/* the driver has not read the last one yet */
		if (READ_ONCE(fake.stopped))
			return;
		usleep_range(20, 50);
	}
	if (i == 20000)
		oops("message %d never read", id);
	scoped_guard(spinlock_irqsave, &m.lock) {
		if (fake.stopped)
			return;
		memcpy(&m.mbox[k][2 * bit], data, 4 * words);
		m.pend[k] |= BIT(bit);
	}
	irq_set_irqchip_state(m.virq[k], IRQCHIP_STATE_PENDING, true);
}

static void model_check_buffer(int win, u64 a)
{
	if (hw && (a < m.io.win[win].lo || a >= m.io.win[win].hi))
		oops("buffer %#llx is outside window %d", a, win);
}

static void model_check_decoder(void)
{
	u32 want;
	int i;

	if (!hw)
		return;
	want = ((m.io.win[WIN_FRAMES].lo >> 32) & 3) * 0x5500;
	if (!m.power || !(m.gates[0] & 1) || !(m.gates[1] & 1) || (m.mux[1] & 1) != 1)
		oops("decoding without power or clock");
	for (i = 0; i < 10; i++)
		if (i != 1 && m.larb[(0x380 + 4 * i) / 4] != want)
			oops("larb port %d is %#x", i, m.larb[(0x380 + 4 * i) / 4]);
}

static int pd_on(struct generic_pm_domain *d) { m.power = true; return 0; }

static int vcp_off(struct generic_pm_domain *d)
{
	if (pm_suspend_target_state == PM_SUSPEND_ON || (m.core0[VCP_RSTN / 4] & 1))
		oops("co-processor power switched off");
	m.dapc = false;
	naps++;
	return 0;
}

static int pd_off(struct generic_pm_domain *d)
{
	guard(spinlock_irqsave)(&m.lock);
	if ((m.gates[0] & 1) || !(m.gates[1] & 1))
		oops("power off with gates %#x %#x", m.gates[0], m.gates[1]);
	m.power = false;
	memset(m.gates, 0, sizeof(m.gates));
	memset(m.larb, 0, sizeof(m.larb));
	return 0;
}

static struct clk_hw *clk_get_hw(struct of_phandle_args *a, void *data)
{
	switch (a->args[0]) {
	case CLK_TOP_TCK_26M_MX9: return m.clk[0];
	case CLK_TOP_MAINPLL_D5_D2: return m.clk[1];
	case CLK_TOP_MMUP_SEL: return m.clk[2];
	case CLK_TOP_VDEC_SEL: return m.clk[3];
	}
	return ERR_PTR(-EINVAL);
}

/* The driver holds the co-processor's domain for good, so the first one outlives this module: it may not call into it when it is gone. */
static void vcp_domain(int (*off)(struct generic_pm_domain *d))
{
	struct device *dev = bus_find_device_by_name(&platform_bus_type, NULL, "pad-vcp-power");

	if (dev && dev->pm_domain)
		pd_to_genpd(dev->pm_domain)->power_off = off;
	put_device(dev);
}

static void model_stop(void)
{
	vcp_domain(NULL);
	if (m.have_clk)
		of_clk_del_provider(m.np_clk);
	if (m.have_pd) {
		of_genpd_del_provider(m.np_pd);
		m.pds[MT6835_POWER_DOMAIN_MM_PROC_DORMANT]->provider = NULL;	/* it stays: not to be found under this node again */
		if (pm_genpd_remove(&m.pd))
			oops("power domain is still used");
	}
	if (!IS_ERR_OR_NULL(m.clk[3]))
		clk_hw_unregister_mux(m.clk[3]);
	if (!IS_ERR_OR_NULL(m.clk[2]))
		clk_hw_unregister_mux(m.clk[2]);
	if (!IS_ERR_OR_NULL(m.clk[1]))
		clk_hw_unregister_fixed_rate(m.clk[1]);
	if (!IS_ERR_OR_NULL(m.clk[0]))
		clk_hw_unregister_fixed_rate(m.clk[0]);
	cancel_delayed_work_sync(&m.read);
	if (fake.iova)
		free_contig_range(PHYS_PFN(fake.iova), VCP_SHARE_SIZE >> PAGE_SHIFT);
	destroy_workqueue(fake.wq);
	kfree(model);
}

static int model_start(void)
{
	static const char *const parents[] = { "fake-26m", "fake-pll" };
	bool big = pfn_valid(PHYS_PFN(0x1f0000000ULL));		/* the tablet's memory map, or a small emulator */
	struct generic_pm_domain *vcp;
	struct pad_win *w;
	int i, ret;
	u64 a;

	w = m.io.win;
	w[WIN_BITSTREAM] = (struct pad_win){ big ? 0x1a0000000ULL : 0x50000000, big ? 0x1c0000000ULL : 0xc0000000, SZ_32M + SZ_16M, SZ_16M };
	w[WIN_WORK] = (struct pad_win){ big ? 0x1f0000000ULL : 0x50000000, big ? 0x200000000ULL : 0xc0000000, big ? SZ_32M : SZ_16M, big ? SZ_32M : SZ_16M };
	w[WIN_FRAMES] = (struct pad_win){ big ? 0x110000000ULL : 0x50000000, big ? 0x1a0000000ULL : 0xc0000000, 6 * SZ_32M, SZ_32M };
	spin_lock_init(&m.lock);
	INIT_DELAYED_WORK(&m.read, model_read);
	m.core0[VCP_RSTN / 4] = 0xff00;
	m.pend[3] = 0x10;					/* something old in a mailbox */
	for (a = big ? VCP_SHARE_LO : 0x50000000; a < (big ? VCP_SHARE_HI : 0xc0000000) && !fake.iova; a += VCP_SHARE_SIZE)
		if (!vcp_take_range(a, VCP_SHARE_SIZE))
			fake.iova = a;
	if (!fake.iova)
		return -ENOMEM;
	fake.shm = phys_to_virt(fake.iova);
	m.np_pd = of_find_compatible_node(NULL, NULL, "mediatek,mt6835-power-controller");
	m.np_clk = of_find_compatible_node(NULL, NULL, "mediatek,mt6835-topckgen");
	if (!m.np_pd || !m.np_clk)
		return -ENODEV;
	m.pd.name = "fake-vde0";
	m.pd.power_on = pd_on;
	m.pd.power_off = pd_off;
	m.pds[MT6835_POWER_DOMAIN_VDE0] = &m.pd;
	vcp = kzalloc(sizeof(*vcp), GFP_KERNEL);		/* never freed: the driver holds the first one for good */
	if (!vcp)
		return -ENOMEM;
	vcp->name = kasprintf(GFP_KERNEL, "fake-vcp-%u", get_random_u32());
	vcp->power_off = vcp_off;
	ret = pm_genpd_init(vcp, NULL, false);
	if (ret)
		return ret;
	m.pds[MT6835_POWER_DOMAIN_MM_PROC_DORMANT] = vcp;
	m.pdd = (struct genpd_onecell_data){ .domains = m.pds, .num_domains = ARRAY_SIZE(m.pds) };
	ret = pm_genpd_init(&m.pd, NULL, true);
	if (!ret)
		ret = of_genpd_add_provider_onecell(m.np_pd, &m.pdd);
	if (ret) {
		pm_genpd_remove(&m.pd);
		return ret;
	}
	m.have_pd = true;
	m.clk[0] = clk_hw_register_fixed_rate(NULL, "fake-26m", NULL, 0, 26000000);
	m.clk[1] = clk_hw_register_fixed_rate(NULL, "fake-pll", NULL, 0, 218400000);
	for (i = 0; i < 2; i++)
		m.clk[2 + i] = clk_hw_register_mux(NULL, i ? "fake-vdec" : "fake-mmup", parents, 2, 0, (void __iomem *)&m.mux[i], 0, 1, 0, NULL);
	for (i = 0; i < 4; i++)
		if (IS_ERR(m.clk[i]))
			return PTR_ERR(m.clk[i]);
	ret = of_clk_add_hw_provider(m.np_clk, clk_get_hw, NULL);
	if (ret)
		return ret;
	m.have_clk = true;
	m.io.rd = m_rd;
	m.io.wr = m_wr;
	m.io.smc = m_smc;
	m.io.irqs = m_irqs;
	m.io.bus = m_bus;
	m.io.share = fake.iova;
	m.io.timeout_ms = 3000;
	vcp_domain(vcp_off);
	m.h = pad_hw_start(&m.io, THIS_MODULE);
	return PTR_ERR_OR_ZERO(m.h);
}

static void fake_stop(void)
{
	WRITE_ONCE(fake.stopped, true);
	complete(&fake.answered);
	destroy_workqueue(fake.wq);
	pad_vdec_destroy(fake.d);
	free_pages_exact(fake.shm, VDEC_SHM_SIZE);
	platform_device_unregister(fake.pdev);
}

static int __init fake_init(void)
{
	struct pad_vdec_shm shm = { .size = VDEC_SHM_SIZE, .iova = 0x150000000ULL };
	int ret;

	fake.wq = alloc_ordered_workqueue("fake-fw", 0);
	INIT_KFIFO(fake.in);
	spin_lock_init(&fake.lock);
	INIT_WORK(&fake.work, fw_work);
	init_completion(&fake.answered);
	if (hw) {
		struct device *old = bus_find_device_by_name(&platform_bus_type, NULL, "pad-vdec");

		if (old) {		/* the last firmware could not be stopped. Let the driver refuse, with nothing to work with */
			static const struct pad_hw_io none;

			put_device(old);
			destroy_workqueue(fake.wq);
			return PTR_ERR_OR_ZERO(pad_hw_start(&none, THIS_MODULE));
		}
		model = kzalloc(sizeof(*model), GFP_KERNEL);
		if (model)
			model->gipc = VCP_GIPC_HALT;		/* left over from an earlier stop, as on the tablet */
		ret = model ? model_start() : -ENOMEM;
		if (ret && ret != -EUCLEAN && model)	/* that one: it still runs, everything must stay */
			model_stop();
		return ret;
	}
	fake.pdev = platform_device_register_simple("pad-vdec-fake", -1, NULL, 0);
	if (IS_ERR(fake.pdev))
		return PTR_ERR(fake.pdev);
	dev_set_dma_coherent(&fake.pdev->dev);
	dma_coerce_mask_and_coherent(&fake.pdev->dev, DMA_BIT_MASK(64));
	fake.shm = shm.va = alloc_pages_exact(VDEC_SHM_SIZE, GFP_KERNEL | __GFP_ZERO);
	fake.iova = shm.iova;
	fake.d = pad_vdec_create(&ops, &fake, &shm, 3000);
	fake.node = pad_vdec_v4l2_register(&fake.pdev->dev, fake.d, THIS_MODULE, NULL);
	if (IS_ERR(fake.node)) {
		fake_stop();
		return PTR_ERR(fake.node);
	}
	return 0;
}
module_init(fake_init);

static void __exit fake_exit(void)
{
	if (hw) {
		if (pad_hw_stop(m.h)) {
			msleep(300);
			pr_info("fake firmware: does not stop, everything stays\n");
			return;
		}
		model_stop();
		return;
	}
	pad_vdec_v4l2_unregister(fake.node);
	fake_stop();
}
module_exit(fake_exit);
MODULE_DESCRIPTION("Pretend video decoder for tests");
MODULE_LICENSE("GPL");
