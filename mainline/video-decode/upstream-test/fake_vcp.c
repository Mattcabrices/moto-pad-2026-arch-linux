// SPDX-License-Identifier: GPL-2.0
/*
 * Emulator only: the MT6835's VCP registers, mailboxes, secure calls, power domains and clocks as far as the drivers may use them, and a pretend
 * firmware behind them. It "decodes" the made-up bitstream of fake_stream.h: shows frames in display order, keeps references, and breaks when the
 * stream says so. The drivers under test are unchanged (see fake_io.h). Messages come from the old driver's vdec_msg.h, which ran on the tablet,
 * so a mistake in the new header shows. Device addresses differ from physical ones, differently for each device (test.dtsi).
 */
#include <linux/arm-smccc.h>
#include <linux/clk-provider.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/kfifo.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/videodev2.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include "fake_stream.h"
#include "vdec_msg.h"
#include "vcp_layout.h"

static int mode;			/* VDEC_PAIRED or VDEC_FRAMES_AHEAD */
module_param(mode, int, 0644);
static bool noready;		/* the firmware does not start */
module_param(noready, bool, 0644);
static bool nostop;
module_param(nostop, bool, 0644);
static bool noflush, badmsg;	/* refuses to let go of buffers; sends one message with a wrong length */
module_param(noflush, bool, 0644);
module_param(badmsg, bool, 0644);
static bool talk;		/* never stops asking while a video is open: 8 requests are always under way */
module_param(talk, bool, 0644);
static int asked;		/* how many it asked */
module_param(asked, int, 0444);
static bool noav1;		/* v4l2-compliance 1.32 does not know it, and then takes the device for no decoder at all */
module_param(noav1, bool, 0644);
static int deaths, bad, sessions, rests;	/* bad: things the driver must never do. rests: stops without a session */
module_param(deaths, int, 0444);
module_param(bad, int, 0444);
module_param(sessions, int, 0444);
module_param(rests, int, 0444);

/* As in test.dtsi */
#define BUS_VCP		0x140000000ULL
#define BUS_DEC		0x0c0000000ULL
#define BUS_CHILD	0x240000000ULL
enum { WIN_BITSTREAM, WIN_WORK, WIN_FRAMES };
static void *bus(int win, u64 a);	/* good to the end of the page */
static void fill(int win, u64 a, u32 len);
static void mm_check_vcp(void);
static void mm_check_decoder(void);
static void mm_smc(unsigned long fn, unsigned long a, unsigned long b, struct arm_smccc_res *res);
static bool mm_reg(unsigned long a, u32 *v, bool write);
u32 fake_readl(unsigned long a);
void fake_writel(u32 v, unsigned long a);
void fake_smc(unsigned long fn, unsigned long a, unsigned long b, struct arm_smccc_res *res);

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
	u64 more_bs;
};

static struct fake {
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

static atomic_t open_talk;
module_param_named(open_talk, open_talk.counter, int, 0444);
static void talk_work(struct work_struct *w);
static DECLARE_WORK(talker, talk_work);

static int take(void *hw, const struct vdec_obj *o, unsigned int words)
{
	if (*(const u32 *)o->buf >= 0xd000) {
		if (((const struct vdec_head *)o->buf)->ctx_id == 0 && atomic_dec_if_positive(&open_talk) >= 0)
			return 0;
		fake.answer = *o;
		complete(&fake.answered);
		return 0;
	}
	if (!kfifo_in_spinlocked(&fake.in, o, 1, &fake.lock))
		return -EBUSY;
	queue_work(fake.wq, &fake.work);
	return 0;
}

static void model_message(int id, const void *data, int words);
static void model_check_decoder(void);

static void tell(int ch, void *msg, u32 len)
{
	struct vdec_obj o = { .id = ch, .len = len };
	static DEFINE_MUTEX(one);

	guard(mutex)(&one);
	mm_check_vcp();
	memcpy(o.buf, msg, len);
	model_message(1, &o, VDEC_OBJ_WORDS);
}

static void talk_work(struct work_struct *w)
{
	while (READ_ONCE(talk) && !READ_ONCE(fake.stopped)) {
		struct vdec_mem_op q = { .h = { .msg_id = VDEC_FW_MEM_ALLOC }, .mem = { .type = VDEC_MEM_SHM } };

		if (atomic_read(&open_talk) >= 8) {
			usleep_range(50, 100);
			continue;
		}
		atomic_inc(&open_talk);
		asked++;
		tell(VDEC_CH_COMMON, &q, sizeof(q));
	}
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
			if (*(u64 *)bus(WIN_FRAMES, p->y) != p->id)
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
	memset(bus(WIN_FRAMES, y), 0, 64);
	*(u64 *)bus(WIN_FRAMES, y) = au->id;
	*(u64 *)bus(WIN_FRAMES, y + size - 8) = au->id;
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
	struct fake_au au = *(struct fake_au *)bus(WIN_BITSTREAM, v->dec.bs_dma);
	bool run = false, crop = false;

	v->dec.changed = 0;
	/* As the real one: only a hint, afterwards, if the frame buffers keep their size. It does not wait. */
	if (au.magic == FAKE_MAGIC && (au.flags & FAKE_KEY) && s->w && (au.w != s->w || au.h != s->h) &&
	    ALIGN(au.w, 64) == ALIGN(s->w, 64) && ALIGN(au.h, 64) == ALIGN(s->h, 64)) {
		v->pic.pic_w = s->w = au.w;
		v->pic.pic_h = s->h = au.h;
		v->crop = (struct vdec_rect){ 0, 0, au.w, au.h };
		crop = true;
	}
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
	} else if (au.flags & FAKE_KEEP) {
		;	/* the driver never hears of this frame again */
	} else if ((au.flags & FAKE_MORE) && !s->more) {	/* keeps this frame as a reference and wants another */
		s->more = true;
		s->more_bs = v->dec.bs;
		s->pic[v->dec.fb - 1] = (struct pic){ .fb = v->dec.fb, .y = v->dec.fb_dma[0], .id = 7, .used = true, .shown = true };
		*(u64 *)bus(WIN_FRAMES, v->dec.fb_dma[0]) = 7;
		v->dec.changed = VDEC_CHG_MORE_FRAMES;
	} else {
		if (s->more)
			v->dec.bs = s->more_bs;		/* like the real one: returned once, as it came first */
		s->more = false;
		if (!decode(s, &au, v->dec.timestamp, v->dec.fb, v->dec.fb_dma[0], 0, v->pic.fb_sz[0]))
			return;
	}
	if (crop && !v->dec.changed)
		v->dec.changed = VDEC_CHG_CROP;
	if (!run && v->dec.changed != VDEC_CHG_MORE_FRAMES)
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
		fill(WIN_WORK, ALIGN(s->work.iova, 256), 700000);	/* the firmware aligns it itself */
		fill(WIN_FRAMES, s->mem.iova, 100000);
	}
	vsi(s)->input_driven = mode;
	sessions++;
	a.fw_inst = fake.iova + (s - fake.slot) * SLOT;
	tell(VDEC_CH_COMMON, &a, sizeof(a));
}

static void fw_work(struct work_struct *w)
{
	struct vdec_obj o;

	if (!fake.booted) {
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
		if (vcp_unpack(q.fw_addr[1]) != fake.iova + 0x200800)
			oops("log at %#x", q.fw_addr[1]);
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
			if (talk)
				queue_work(system_unbound_wq, &talker);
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
				if (!noav1)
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
			if (badmsg) {
				struct vdec_obj o2 = { .id = VDEC_CH_COMMON, .len = 1000 };

				badmsg = false;
				model_message(1, &o2, VDEC_OBJ_WORDS);
				continue;
			}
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
			if (m->drain_type == VDEC_FLUSH && noflush) {
				a.h.status = -1;
			} else if (m->drain_type == VDEC_FLUSH) {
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

/* ---- registers ---- */

static struct model {
	spinlock_t lock;
	u32 core0[64], mbox[VCP_MBOXES][64], pend[VCP_MBOXES], set, gipc, mux[2], gate;
	bool open, power;
	int virq[VCP_MBOXES], slow;
	struct delayed_work read;
	struct generic_pm_domain pd, vcp, *pds[4];
	struct genpd_onecell_data pdd;
	struct clk_hw *clk[8];
} m;

#ifdef REAL_IOMMU
#include "fake_mm.h"
#else
static void mm_check_vcp(void) { }
static void mm_check_decoder(void) { }
static bool mm_reg(unsigned long a, u32 *v, bool write) { return false; }
static void mm_smc(unsigned long fn, unsigned long a, unsigned long b, struct arm_smccc_res *res) { oops("secure call %#lx %lu", fn, a); }
static bool mm_share(u64 iova)
{
	if (iova < BUS_VCP + 0x40000000 || iova >= BUS_VCP + 0xc0000000ULL || (iova & (SZ_1M - 1)))
		return false;
	fake.shm = phys_to_virt(iova - BUS_VCP);
	return true;
}
static void mm_off(void) { }
static int mm_init(void) { return 0; }

static void *bus(int win, u64 a)
{
	u64 off = win == WIN_FRAMES ? BUS_DEC : BUS_CHILD;

	if (a < off + 0x40000000 || a >= off + 0xc0000000ULL || !pfn_valid(PHYS_PFN(a - off))) {
		oops("buffer %#llx is not from the device for kind %d", a, win);
		return fake.shm + 0x300000;		/* unused */
	}
	return phys_to_virt(a - off);
}
#endif

static void fill(int win, u64 a, u32 len)
{
	u32 n;

	for (; len; a += n, len -= n) {
		n = min_t(u32, len, PAGE_SIZE - offset_in_page(a));
		memset(bus(win, a), 0x5a, n);
	}
}

static void model_read(struct work_struct *w)		/* the firmware has read its mailbox */
{
	guard(spinlock_irqsave)(&m.lock);
	m.set = 0;
}

static int block_of(unsigned long a, u32 *off)		/* 0 to 4: mailbox */
{
	int k;

	*off = a & 0xfff;
	for (k = 0; k < VCP_MBOXES; k++)
		if ((a & ~0xfffUL) == vcp_mbox_base[k])
			return k;
	return (a & ~0xfffUL) == VCP_CORE0 ? 10 : (a & ~0xfffUL) == VCP_CFG ? 11 : (a & ~0xfffUL) == VCP_SRAM ? 12 : 99;
}

u32 fake_readl(unsigned long a)
{
	u32 off, v;
	int k = block_of(a, &off);

	guard(spinlock_irqsave)(&m.lock);
	if (mm_reg(a, &v, false))
		return v;
	if (!m.open)
		oops("register %#lx read while closed: fatal on the tablet", a);
	switch (k) {
	case 10:
		return m.core0[off / 4];
	case 11:
		return off == 0x98 || off == 0x9c ? m.gipc : 0;
	case 12:
		return 0x1234;
	case 0 ... 4:
		return off == VCP_MBOX_CLR ? m.pend[k] : off == 0x100 ? (k ? 0 : m.set) : off < 256 ? m.mbox[k][off / 4] : 0;
	}
	oops("read of %#lx", a);
	return 0;
}
EXPORT_SYMBOL_GPL(fake_readl);

void fake_writel(u32 v, unsigned long a)
{
	struct vdec_obj o;
	bool sent = false;
	u32 off;
	int k = block_of(a, &off);

	scoped_guard(spinlock_irqsave, &m.lock) {
		if (mm_reg(a, &v, true))
			return;
		if (!m.open)
			oops("register %#lx written while closed", a);
		if (k == 10) {
			if (off != 0x44 && off != 0x48 && off != 0x54)
				oops("write to core register %#x", off);
			m.core0[off / 4] = v;
		} else if (k == 11 && off == 0x9c) {
			m.gipc &= ~v;
		} else if (k == 11 && off == 0x98 && v == BIT(17)) {
			m.gipc |= v;			/* stays, also through a reset */
			if (!nostop) {
				m.core0[0x54 / 4] = 0x34;
				m.core0[0x70 / 4] = 3;
			}
			WRITE_ONCE(fake.stopped, true);
			complete(&fake.answered);
		} else if (k < 5 && off == VCP_MBOX_CLR) {
			m.pend[k] &= ~v;
		} else if (k < 5 && off < 256) {
			if (!k && m.set)
				oops("mailbox written before it was read");
			m.mbox[k][off / 4] = v;
		} else if (!k && off == 0x100 && v == 1) {
			memcpy(&o, m.mbox[0], sizeof(o));
			m.set = 1;
			sent = true;
		} else {
			oops("write of %#x to %#lx", v, a);
		}
	}
	if (!sent)
		return;
	if (take(NULL, &o, VDEC_OBJ_WORDS))
		oops("too many commands");
	if (!talk && ++m.slow % 7)
		model_read(NULL);
	else
		schedule_delayed_work(&m.read, talk ? 2 : 1);	/* talk: the driver never catches up */
}
EXPORT_SYMBOL_GPL(fake_writel);

static void release(void)
{
	fake.iova = vcp_unpack(m.core0[0x44 / 4]);
	if (!m.open || m.core0[0x48 / 4] != VCP_SHARE_SIZE || !(m.mux[0] & 1))
		oops("started before everything is set up");
	if (m.vcp.status != GENPD_STATE_ON)
		oops("started without power");
	mm_check_vcp();
	if (!mm_share(fake.iova)) {
		oops("shared memory at %#llx", fake.iova);
		return;
	}
	if (memchr_inv(fake.shm, 0, VDEC_SHM_SIZE))
		oops("started with old data in the shared memory");
	if (m.gipc)
		oops("started with an old stop request pending: the firmware halts at once");
	m.core0[0] |= 1;
	m.core0[0x70 / 4] = 0;
	kfifo_reset(&fake.in);
	memset(fake.slot, 0, sizeof(fake.slot));
	fake.booted = false;
	atomic_set(&open_talk, 0);
	m.set = 0;
	WRITE_ONCE(fake.stopped, false);
	queue_work(fake.wq, &fake.work);
}

void fake_smc(unsigned long fn, unsigned long a, unsigned long b, struct arm_smccc_res *res)
{
	int i;

	memset(res, 0, sizeof(*res));
	if (fn == MTK_SIP_SMC_CMD(0x52e)) {
		m.open = a;
	} else if (fn == MTK_SIP_SMC_CMD(0x52c) && a == 3) {
		release();
	} else if (fn == MTK_SIP_SMC_CMD(0x52c) && a == 2) {
		cancel_work_sync(&fake.work);
		cancel_work_sync(&talker);
		for (i = 0; i < SLOTS && !fake.slot[i].cookie; i++)
			;
		if (i < SLOTS)
			deaths++;
		else
			rests++;
		if (!nostop)
			m.core0[0] &= ~1;
	} else {
		mm_smc(fn, a, b, res);
	}
}
EXPORT_SYMBOL_GPL(fake_smc);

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

static void model_check_decoder(void)
{
	if (!m.power || !(m.gate & 1) || (m.mux[1] & 1) != 1)
		oops("decoding without power or clock");
	mm_check_decoder();
}

static int naps;		/* power cycles of the decoder */
module_param(naps, int, 0444);
static int pd_on(struct generic_pm_domain *d) { m.power = true; naps++; return 0; }

static int vcp_off(struct generic_pm_domain *d)
{
	if (sessions)
		oops("co-processor power switched off: its firmware never starts again");
	return 0;
}

static int pd_off(struct generic_pm_domain *d)
{
	if (m.gate & 1)
		oops("decoder power off with its clock on");
	m.power = false;
	mm_off();
	return 0;
}

static struct clk_hw *clk_get_hw(struct of_phandle_args *a, void *data)
{
	return a->args[0] < ARRAY_SIZE(m.clk) && m.clk[a->args[0]] ? m.clk[a->args[0]] : ERR_PTR(-EINVAL);
}

static int __init fake_init(void)		/* it stays, like the VCP driver */
{
	static const char *const parents[] = { "fake-26m", "fake-pll" };
	struct device_node *np = NULL;
	int i, ret;

	fake.wq = alloc_ordered_workqueue("fake-fw", 0);
	INIT_KFIFO(fake.in);
	spin_lock_init(&fake.lock);
	INIT_WORK(&fake.work, fw_work);
	init_completion(&fake.answered);
	spin_lock_init(&m.lock);
	INIT_DELAYED_WORK(&m.read, model_read);
	fake.stopped = true;
	m.gipc = BIT(17);				/* left over from an earlier stop, as on the tablet */
	m.core0[0] = 0xff00;
	m.pend[3] = 0x10;				/* something old in a mailbox */
	for (i = 0; i < VCP_MBOXES; i++) {
		np = of_find_compatible_node(np, NULL, "mediatek,mt6835-vcp-mbox");
		m.virq[i] = irq_of_parse_and_map(np, 0);
	}
	m.clk[0] = clk_hw_register_fixed_rate(NULL, "fake-26m", NULL, 0, 26000000);
	m.clk[1] = clk_hw_register_fixed_rate(NULL, "fake-pll", NULL, 0, 218400000);
	for (i = 0; i < 2; i++)
		m.clk[2 + i] = clk_hw_register_mux(NULL, i ? "fake-vdec" : "fake-mmup", parents, 2, 0, (void __iomem *)&m.mux[i], 0, 1, 0, NULL);
	m.clk[4] = clk_hw_register_gate(NULL, "fake-core", "fake-vdec", 0, (void __iomem *)&m.gate, 0, 0, NULL);
	m.pd.name = "fake-vde0";
	m.pd.power_on = pd_on;
	m.pd.power_off = pd_off;
	m.vcp.name = "fake-vcp";
	m.vcp.power_off = vcp_off;
	m.pds[0] = &m.pd;
	m.pds[1] = &m.vcp;
	m.pdd = (struct genpd_onecell_data){ .domains = m.pds, .num_domains = 2 };
	ret = mm_init();
	if (ret)
		return ret;
	ret = pm_genpd_init(&m.pd, NULL, true) ?: pm_genpd_init(&m.vcp, NULL, false);
	np = of_find_compatible_node(NULL, NULL, "fake,clocks");
	ret = ret ?: of_clk_add_hw_provider(np, clk_get_hw, NULL);
	np = of_find_compatible_node(NULL, NULL, "fake,power");
	return ret ?: of_genpd_add_provider_onecell(np, &m.pdd);
}
module_init(fake_init);
MODULE_DESCRIPTION("Pretend MT6835 VCP for tests");
MODULE_LICENSE("GPL");
