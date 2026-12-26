// SPDX-License-Identifier: GPL-2.0
/* Tests pad_vdec_core with a pretend firmware, well behaved and not. Emulator only: loading it runs the tests, then fails with ECANCELED. */
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <linux/vmalloc.h>
#include "pad_vdec.h"

enum fault { GOOD, SILENT, BAD_SESSION, BAD_VSI, BAD_RING, BAD_FRAME, BAD_BS, UNKNOWN_REQ, WRONG_ANSWER, BIG_ALLOC, BAD_FREE, NO_POWER,
	WINDOW, NO_STOP, BAD_CAPS, SEND_FAILS, FAULTS };
static const char * const names[] = { "good", "silent", "bad session", "bad session data", "broken list", "bad frame", "bad bitstream",
	"unknown request", "wrong answer", "huge allocation", "bad free", "no power", "256 MB window", "does not stop", "bad capabilities",
	"mailbox fails" };
#define SLOTS 4
#define SLOT 0x3000

struct fw {
	enum fault fault;
	struct pad_vdec *d;
	void *shm;
	u64 iova;
	struct workqueue_struct *wq;
	DECLARE_KFIFO(in, struct vdec_obj, 16);
	spinlock_t lock;
	struct work_struct work;
	struct completion answered;
	struct vdec_obj answer;
	bool stopped;
	atomic_t mem, power, deaths, leaked, waste;
	struct slot { u32 cookie, codec; struct vdec_mem mem[3]; u64 held; int starts; } slot[SLOTS];
};

static int hw_send(void *hw, const struct vdec_obj *o, unsigned int words)
{
	struct fw *f = hw;
	u32 id = *(const u32 *)o->buf;

	if (WARN_ON(words != DIV_ROUND_UP(8 + o->len, 4) || words > VDEC_OBJ_WORDS) || f->fault == SEND_FAILS)
		return -EIO;
	if (id >= 0xd000) {
		f->answer = *o;
		complete(&f->answered);
		return 0;
	}
	if (!kfifo_in_spinlocked(&f->in, o, 1, &f->lock))
		return -EBUSY;
	queue_work(f->wq, &f->work);
	return 0;
}

static int hw_alloc(void *hw, struct pad_vdec_buf *b)
{
	struct fw *f = hw;

	b->priv = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO, get_order(b->size));
	if (!b->priv)
		return -ENOMEM;
	b->iova = f->fault == WINDOW ? 0x16ffff000ULL : virt_to_phys(b->priv);
	atomic_inc(&f->mem);
	return 0;
}

static void hw_free(void *hw, struct pad_vdec_buf *b)
{
	struct fw *f = hw;

	free_pages((unsigned long)b->priv, get_order(b->size));
	atomic_dec(&f->mem);
}

static int hw_power(void *hw, bool on)
{
	struct fw *f = hw;

	if (on && f->fault == NO_POWER)
		return -EIO;
	atomic_add(on ? 1 : -1, &f->power);
	return 0;
}

static int hw_dead(void *hw)
{
	struct fw *f = hw;

	atomic_inc(&f->deaths);
	WRITE_ONCE(f->stopped, true);
	complete(&f->answered);
	cancel_work_sync(&f->work);
	msleep(20);		/* wide open for whoever frees too early */
	return f->fault == NO_STOP ? -EBUSY : 0;
}

static const struct pad_vdec_ops ops = { hw_send, hw_alloc, hw_free, hw_power, hw_dead };

static void tell(struct fw *f, int ch, void *msg, u32 len)
{
	struct vdec_obj o = { .id = ch, .len = len };

	memcpy(o.buf, msg, len);
	if (!READ_ONCE(f->stopped))
		pad_vdec_rx(f->d, &o);
}

/* The firmware asks Linux for something and waits. */
static bool ask(struct fw *f, void *msg, u32 len)
{
	u32 id = *(u32 *)msg;

	reinit_completion(&f->answered);
	tell(f, VDEC_CH_COMMON, msg, len);
	if (READ_ONCE(f->stopped) || !wait_for_completion_timeout(&f->answered, HZ) || READ_ONCE(f->stopped))
		return false;
	memcpy(msg, f->answer.buf, len);
	if (WARN_ON(*(u32 *)msg != (id == VDEC_FW_CHECK_CODEC ? 0xd008 : id + VDEC_ANSWER)))
		return false;
	return true;
}

static struct vdec_vsi *vsi(struct fw *f, struct slot *s) { return f->shm + (s - f->slot) * SLOT; }
static struct vdec_head head(u32 id, u32 cookie) { return (struct vdec_head){ .msg_id = id, .ctx_id = cookie, .ap_inst = cookie }; }

static void show(struct vdec_fb_ring *r, u64 fb, u64 ts)
{
	r->fb[r->wr] = (struct vdec_fb_entry){ .fb = fb, .timestamp = ts };
	r->wr = (r->wr + 1) % VDEC_RING;
	r->count++;
}

static void do_init(struct fw *f, struct vdec_init *m)
{
	struct vdec_init_ack a = { .h = head(VDEC_INIT + VDEC_ANSWER, m->ap_inst) };
	struct slot *s = NULL;
	int i, c;

	for (i = 0; i < SLOTS && !s; i++)
		if (!f->slot[i].cookie)
			s = &f->slot[i];
	if (!s) {
		a.h.status = -2;
		goto out;
	}
	memset(s, 0, sizeof(*s));
	memset(vsi(f, s), 0xa5, SLOT);
	memset(vsi(f, s), 0, sizeof(struct vdec_vsi));
	s->cookie = m->ap_inst;
	for (c = 1; c <= 12; c++) {
		struct vdec_ack q = { .h = head(VDEC_FW_CHECK_CODEC, s->cookie), .codec_id = c };

		if (!ask(f, &q, sizeof(q)))
			return;
		if (!q.h.status)
			s->codec = s->codec ? 99 : c;
	}
	for (i = 0; i < 3; i++) {
		struct vdec_mem_op q = { .h = head(VDEC_FW_MEM_ALLOC, s->cookie), .mem = { .type = i % 2, .len = 5000 << i } };

		if (f->fault == BIG_ALLOC)
			q.mem.len = i == 1 ? 0 : 0xfffffff0 >> i;
		if (!ask(f, &q, sizeof(q)))
			return;
		if (f->fault == BIG_ALLOC || (f->fault == WINDOW && !(i % 2)))
			WARN_ON(!q.h.status || q.mem.iova);
		if (q.h.status)
			a.h.status = -5;
		else
			s->mem[i] = q.mem;
	}
	a.fw_inst = f->iova + (s - f->slot) * SLOT;
	if (f->fault == BAD_VSI)
		a.fw_inst += VDEC_SHM_SIZE - SLOT / 2;
	if (a.h.status)
		s->cookie = 0;
out:
	tell(f, VDEC_CH_COMMON, &a, sizeof(a));
}

static bool pad_put(struct fw *f, struct slot *s)
{
	struct vdec_ack q = { .h = head(VDEC_FW_PUT_FRAME, s->cookie) };

	return ask(f, &q, sizeof(q));
}

static void do_start(struct fw *f, struct slot *s, struct vdec_start *m)
{
	struct vdec_vsi *v = vsi(f, s);
	struct vdec_ack a = { .h = head(VDEC_START + VDEC_ANSWER, s->cookie) };
	u32 bad = f->fault == BAD_SESSION ? 0x4242 : s->cookie;

	v->dec.changed = 0;
	if (!s->starts++) {		/* the first one is only a header */
		v->pic = (struct vdec_pic){ 1920, 1080, 1920, 1088, { 1920 * 1088, 1920 * 544 }, 8 };
		v->crop = (struct vdec_rect){ 0, 0, 1920, 1080 };
		v->dec.dpb_sz = 4;
		v->dec.changed = VDEC_CHG_RES;
	} else if (!v->dec.fb) {
		v->dec.changed = VDEC_CHG_MORE_FRAMES;
	} else {
		struct vdec_ack l = { .h = head(VDEC_FW_LOCK_CORE, bad) }, u = { .h = head(VDEC_FW_UNLOCK_CORE, s->cookie) };

		if (f->fault == UNKNOWN_REQ)
			l.h.msg_id = VDEC_FW_WAITISR;
		if (!ask(f, &l, sizeof(l)))
			return;
		if (atomic_read(&f->power) != 1)
			atomic_inc(&f->waste);
		/* "decode": the frame gets the bitstream's first bytes */
		*(u64 *)phys_to_virt(v->dec.fb_dma[0]) = *(u64 *)phys_to_virt(v->dec.bs_dma);
		if (!ask(f, &u, sizeof(u)))
			return;
		show(&v->disp, f->fault == BAD_FRAME ? 65 : v->dec.fb, v->dec.timestamp);
		if (s->held)
			show(&v->free_fb, s->held, 0);	/* the one before is no longer a reference */
		s->held = v->dec.fb;
		if (f->fault == BAD_RING)
			v->disp.count = 1000;
		if (!pad_put(f, s))
			return;
	}
	v->free_bs.bs[v->free_bs.wr] = f->fault == BAD_BS ? ~0ULL : v->dec.bs;
	v->free_bs.wr = (v->free_bs.wr + 1) % VDEC_RING;
	v->free_bs.count++;
	if (f->fault == WRONG_ANSWER)
		a.h.msg_id = VDEC_RESET + VDEC_ANSWER;
	tell(f, VDEC_CH_COMMON, &a, sizeof(a));
}

static void fw_work(struct work_struct *w)
{
	struct fw *f = container_of(w, struct fw, work);
	struct vdec_obj o;

	while (!READ_ONCE(f->stopped) && kfifo_out_spinlocked(&f->in, &o, 1, &f->lock)) {
		struct vdec_cmd *m = (void *)o.buf;
		struct vdec_ack a = { .h = head(m->msg_id + VDEC_ANSWER, m->ctx_id) };
		struct slot *s = &f->slot[((m->fw_inst - f->iova) / SLOT) % SLOTS];
		int i;

		switch (m->msg_id) {
		case VDEC_INIT:
			do_init(f, (void *)o.buf);
			continue;
		case VDEC_QUERY_CAP: {
			struct vdec_query *q = (void *)o.buf;
			struct vdec_query_ack r = { .h = head(VDEC_QUERY_CAP + VDEC_ANSWER, q->h.ap_inst), .id = q->id };

			r.fw_data = f->iova + (f->fault == BAD_CAPS ? -4096 : SLOTS * SLOT);
			memset(f->shm + SLOTS * SLOT, 0, 0x2000);
			*(u32 *)(f->shm + SLOTS * SLOT) = V4L2_PIX_FMT_H264;
			tell(f, VDEC_CH_COMMON, &r, sizeof(r));
			continue;
		}
		case VDEC_START:
			if (f->fault != SILENT && f->fault != NO_STOP)
				do_start(f, s, (void *)o.buf);
			continue;
		case VDEC_DEINIT:
			for (i = 0; i < 3; i++) {
				struct vdec_mem_op q = { .h = head(VDEC_FW_MEM_FREE, s->cookie), .mem = s->mem[i] };

				if (f->fault == BAD_FREE)
					q.mem.va += 7;
				if (i < 2 && !ask(f, &q, sizeof(q)))	/* forgets the third */
					return;
				if (i < 2)
					WARN_ON(!q.h.status != (f->fault != BAD_FREE));
			}
			a.h.ap_inst = s->cookie;
			s->cookie = 0;
			break;
		case VDEC_FRAME_BUFFER:
			tell(f, VDEC_CH_RESOURCE, &a, sizeof(a));
			continue;
		}
		tell(f, VDEC_CH_COMMON, &a, sizeof(a));
	}
}

static struct fw *fw_new(enum fault fault)
{
	struct fw *f = kzalloc(sizeof(*f), GFP_KERNEL);
	struct pad_vdec_shm shm = { .size = VDEC_SHM_SIZE };

	f->fault = fault;
	f->shm = alloc_pages_exact(VDEC_SHM_SIZE, GFP_KERNEL | __GFP_ZERO);
	f->iova = 0x150000000ULL;	/* unlike its real address, as on the tablet */
	f->wq = alloc_ordered_workqueue("fw", 0);
	INIT_KFIFO(f->in);
	spin_lock_init(&f->lock);
	INIT_WORK(&f->work, fw_work);
	init_completion(&f->answered);
	shm.va = f->shm;
	shm.iova = f->iova;
	f->d = pad_vdec_create(&ops, f, &shm, 250);
	return f;
}

static void fw_end(struct fw *f)
{
	WRITE_ONCE(f->stopped, true);
	destroy_workqueue(f->wq);
	pad_vdec_destroy(f->d);
	free_pages_exact(f->shm, VDEC_SHM_SIZE);
	kfree(f);
}

struct player { struct fw *f; struct pad_vdec_ses *s; struct mutex lock; u32 fourcc, frames, shown, bad, freed, ready, seed; int ret;
	u64 want[8]; void *fb[8], *bs; bool idle[8]; struct completion done; };

static void take(struct player *p)
{
	struct pad_vdec_done d;

	guard(mutex)(&p->lock);
	while (!p->ret && pad_vdec_next_frame(p->s, &d) == 1) {
		if (d.index >= 8) {
			p->bad++;
		} else if (d.show) {
			p->shown++;
			if (*(u64 *)p->fb[d.index] != p->want[d.index] || d.timestamp != p->want[d.index])
				p->bad++;
		} else {
			p->freed++;
			p->idle[d.index] = true;
		}
	}
}

static void ready(void *priv)
{
	struct player *p = priv;

	p->ready++;
	take(p);
}

static int play(void *data)
{
	struct player *p = data;
	struct vdec_pic pic;
	struct vdec_rect crop;
	u32 i, k, chg, bs, n;
	int ret = 0;

	mutex_init(&p->lock);
	p->bs = (void *)get_zeroed_page(GFP_KERNEL);
	for (i = 0; i < 8; i++) {
		p->fb[i] = (void *)get_zeroed_page(GFP_KERNEL);
		p->idle[i] = true;
	}
	p->s = pad_vdec_open(p->f->d, p->fourcc, ready, p);
	if (IS_ERR(p->s)) {
		ret = PTR_ERR(p->s);
		goto out;
	}
	ret = pad_vdec_decode(p->s, 0, virt_to_phys(p->bs), 100, 4096, 0, NULL, &chg);
	if (!ret && chg != VDEC_CHG_RES)
		p->bad++;
	pad_vdec_info(p->s, &pic, &crop, &n);
	if (!ret && (pic.pic_w != 1920 || pic.buf_h != 1088 || crop.height != 1080 || n != 5))
		p->bad++;
	if (!ret && pad_vdec_next_bs(p->s, &bs) != 1)
		p->bad++;
	if (!ret)
		ret = pad_vdec_set_param(p->s, 6, 2, 0) ?: pad_vdec_set_param(p->s, 9, 60, 0);
	for (i = 0; i < p->frames && !ret; i++) {
		struct pad_vdec_frame fb;

		for (k = 0; k < 8 && !p->idle[k]; k++)
			;
		if (k == 8) {
			p->bad++;
			break;
		}
		p->idle[k] = false;
		p->want[k] = *(u64 *)p->bs = ((u64)p->seed << 32) | (i + 1);
		fb = (struct pad_vdec_frame){ k, virt_to_phys(p->fb[k]), virt_to_phys(p->fb[k]) + 2048 };
		if (i % 7 == 3)
			ret = pad_vdec_give_frame(p->s, &fb);
		if (!ret)
			ret = pad_vdec_decode(p->s, i % 64, virt_to_phys(p->bs), 100, 4096, p->want[k], &fb, &chg);
		scoped_guard(mutex, &p->lock)
			if (!ret) {
				int got = pad_vdec_next_bs(p->s, &bs);

				if (got < 0)
					ret = got;
				else if (got != 1 || bs != i % 64)
					p->bad++;
			}
	}
	if (!ret)
		ret = pad_vdec_reset(p->s, VDEC_FLUSH);
	pad_vdec_close(p->s);
out:
	for (i = 0; i < 8; i++)
		free_page((unsigned long)p->fb[i]);
	free_page((unsigned long)p->bs);
	p->ret = ret;
	complete(&p->done);
	return 0;
}

static int passed, failed;
static void check(bool ok, const char *what, const char *more)
{
	pr_info("pad-vdec-test: %s %s%s\n", ok ? "PASS" : "FAIL", what, more);
	ok ? passed++ : failed++;
}

static void nothing(void *priv) { }

static int flood(void *data)
{
	struct fw *f = data;
	int i;

	for (i = 0; i < 20000; i++) {
		struct vdec_obj o = { .id = i, .len = i % 80 };

		o.len = i % 3 ? 4 : 0xffffffff;		/* broken lengths only: must be ignored */
		pad_vdec_rx(f->d, &o);
	}
	return 0;
}

static int __init sim_init(void)
{
	static const u32 fcc[4] = { V4L2_PIX_FMT_H264, V4L2_PIX_FMT_HEVC, V4L2_PIX_FMT_VP9, V4L2_PIX_FMT_AV1 };
	struct vdec_fmt *caps = kvcalloc(VDEC_CAPS, sizeof(struct vdec_fmt), GFP_KERNEL);
	struct player *p = kcalloc(4, sizeof(*p), GFP_KERNEL);
	struct pad_vdec_ses *s[SLOTS + 1];
	struct fw *f = fw_new(GOOD);
	bool ok;
	int i, k;

	ok = !pad_vdec_query(f->d, VDEC_CAP_FORMATS, caps, VDEC_CAPS * sizeof(*caps)) && caps[0].fourcc == V4L2_PIX_FMT_H264;
	check(ok, "capabilities", "");
	for (k = 1; k <= 4; k += 3) {
		memset(p, 0, 4 * sizeof(*p));
		for (i = 0; i < k; i++) {
			p[i] = (struct player){ .f = f, .fourcc = fcc[i], .frames = 500, .seed = i + 1 };
			init_completion(&p[i].done);
		}
		for (i = 0; i < k; i++)
			kthread_run(play, &p[i], "play%d", i);
		if (k == 4)
			kthread_run(flood, f, "flood");
		ok = true;
		for (i = 0; i < k; i++) {
			wait_for_completion(&p[i].done);
			ok &= !p[i].ret && !p[i].bad && p[i].shown == 500 && p[i].freed == 499 && p[i].ready == 500;
			if (!ok)
				pr_info("pad-vdec-test: player %d ret %d bad %u shown %u freed %u\n", i, p[i].ret, p[i].bad, p[i].shown, p[i].freed);
		}
		ok &= !atomic_read(&f->mem) && !atomic_read(&f->power) && !atomic_read(&f->deaths) && !atomic_read(&f->waste);
		check(ok, k == 1 ? "one session, 500 frames" : "four sessions at once, 500 frames each, with junk messages", "");
	}
	msleep(200);
	for (i = 0; i <= SLOTS; i++)
		s[i] = pad_vdec_open(f->d, fcc[i % 4], nothing, NULL);
	ok = PTR_ERR_OR_ZERO(s[SLOTS]) == -EBUSY && !atomic_read(&f->deaths);
	ok &= PTR_ERR_OR_ZERO(pad_vdec_open(f->d, V4L2_PIX_FMT_MJPEG, nothing, NULL)) == -EINVAL;
	for (i = 0; i < SLOTS; i++)
		pad_vdec_close(s[i]);
	check(ok && !atomic_read(&f->mem), "one session too many is refused", "");
	fw_end(f);

	for (k = 1; k < FAULTS; k++) {
		bool harmless = k == BIG_ALLOC || k == WINDOW, freed_wrong = k == BAD_FREE;
		int want = harmless ? 0 : 1, leaks = k == NO_STOP ? 3 : 0, r = 0;

		f = fw_new(k);
		if (k == BAD_CAPS)
			r = pad_vdec_query(f->d, VDEC_CAP_FORMATS, caps, VDEC_CAPS * sizeof(*caps));
		p[0] = (struct player){ .f = f, .fourcc = fcc[0], .frames = 20, .seed = 9 };
		init_completion(&p[0].done);
		kthread_run(play, &p[0], "play");
		wait_for_completion(&p[0].done);
		if (freed_wrong) {	/* odd, but harmless: warned about, and everything is freed at close */
			ok = !p[0].ret && !atomic_read(&f->deaths);
		} else {
			ok = p[0].ret == (harmless ? -EINVAL : -EIO) && atomic_read(&f->deaths) == want;
			ok &= k != BAD_CAPS || r == -EIO;
			ok &= harmless || PTR_ERR_OR_ZERO(pad_vdec_open(f->d, fcc[0], nothing, NULL)) == -EIO;
		}
		ok &= atomic_read(&f->mem) == leaks && !atomic_read(&f->power);
		if (!ok)
			pr_info("pad-vdec-test: ret %d deaths %d mem %d power %d\n", p[0].ret, atomic_read(&f->deaths), atomic_read(&f->mem),
				atomic_read(&f->power));
		check(ok, "firmware misbehaves: ", names[k]);
		fw_end(f);
	}
	kfree(p);
	kvfree(caps);
	pr_info("pad-vdec-test: finished, %d passed, %d failed\n", passed, failed);
	return -ECANCELED;
}
module_init(sim_init);
MODULE_DESCRIPTION("Moto Pad 2026: test of pad_vdec_core with a pretend firmware");
MODULE_LICENSE("GPL");
