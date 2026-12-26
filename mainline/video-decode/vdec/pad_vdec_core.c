// SPDX-License-Identifier: GPL-2.0
/*
 * Moto Pad 2026 (MT6835): talk to the video decoder firmware. No registers and no V4L2 in here: pad_vdec_ops provides the hardware.
 *
 * The firmware is not trusted: it gets small numbers where MediaTek's driver hands out kernel pointers, and everything it sends or puts in the
 * shared memory is checked. A wrong or missing answer marks it dead: every later call fails with -EIO and ops->dead() is called once.
 */
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/kfifo.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include "pad_vdec.h"

#define QUEUE		64
#define MAX_MEM		SZ_256M			/* per session, also the vendor's limit for one buffer */
#define DEV_COOKIE	0xffff			/* for questions asked without a session */
static uint idle_ms = 3000;
module_param(idle_ms, uint, 0644);
MODULE_PARM_DESC(idle_ms, "how long the firmware keeps running after the last video, ms");
#define pack(a)		((u32)((a) | (((a) >> 32) & 0xf)))

struct call {					/* one command at a time per channel */
	struct mutex lock;
	spinlock_t state;
	struct completion done;
	u32 want, cookie;			/* the answer we wait for; 0: none */
	struct vdec_obj answer;
};

struct pad_vdec {
	const struct pad_vdec_ops *ops;
	void *hw;
	struct pad_vdec_shm shm;
	unsigned long timeout;
	struct call call[2];			/* VDEC_CH_COMMON, VDEC_CH_RESOURCE */
	struct mutex send;
	struct xarray sessions;
	u32 next;
	DECLARE_KFIFO(queue, struct vdec_obj, QUEUE);
	spinlock_t queue_lock;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct mutex power_lock;
	int powered;
	unsigned long dead;
	struct completion stopped;		/* ops->dead() is done */
	bool leak;				/* and could not stop it: keep all memory */
	bool told;				/* the sessions know; only the worker */
	struct mutex run_lock;			/* the next three; taken before all other locks in here */
	int users;
	bool running, asleep;
	struct delayed_work idle;
};

struct mem { struct list_head list; struct pad_vdec_buf buf; u32 id; };

struct pad_vdec_ses {
	struct pad_vdec *d;
	u32 cookie, fourcc, codec;
	u64 fw_inst;
	struct vdec_vsi *vsi;
	struct list_head mem;			/* only the message worker, and close after it is done */
	size_t mem_total;
	u32 mem_next;
	int power;
	void (*ready)(void *priv);
	void *priv;
};

static int died(struct pad_vdec *d, const char *why, u32 what)
{
	if (!test_and_set_bit(0, &d->dead)) {
		pr_err("pad-vdec: %s (%#x), stopping the firmware\n", why, what);
		complete(&d->call[0].done);
		complete(&d->call[1].done);
		if (d->ops->dead(d->hw)) {
			pr_err("pad-vdec: it does not stop, its memory stays taken until a restart\n");
			d->leak = true;
		}
		complete_all(&d->stopped);
		queue_work(d->wq, &d->work);	/* tells every session */
	}
	return -EIO;
}

static int send(struct pad_vdec *d, int channel, const void *msg, u32 len)
{
	struct vdec_obj o = { .id = channel, .len = len };

	if (WARN_ON(len > sizeof(o.buf)))
		return -EINVAL;
	memcpy(o.buf, msg, len);
	guard(mutex)(&d->send);
	if (test_bit(0, &d->dead))
		return -EIO;
	dma_wmb();
	return d->ops->send(d->hw, &o, DIV_ROUND_UP(8 + len, 4));
}

/* Send a command and wait for its answer. */
static int call(struct pad_vdec *d, int channel, u32 cookie, const void *msg, u32 len, struct vdec_obj *answer)
{
	struct call *c = &d->call[channel - 1];
	u32 id = *(const u32 *)msg;
	int ret;
	s32 status;

	guard(mutex)(&c->lock);
	scoped_guard(spinlock_irqsave, &c->state) {
		reinit_completion(&c->done);
		c->want = id + VDEC_ANSWER;
		c->cookie = cookie;
	}
	ret = send(d, channel, msg, len);
	if (ret)
		return test_bit(0, &d->dead) ? -EIO : died(d, "cannot send", id);
	if (!wait_for_completion_timeout(&c->done, d->timeout))
		ret = died(d, "no answer to command", id);
	scoped_guard(spinlock_irqsave, &c->state)
		c->want = 0;
	if (ret || test_bit(0, &d->dead))
		return -EIO;
	status = ((struct vdec_head *)c->answer.buf)->status;
	if (answer)
		*answer = c->answer;
	if (!status)
		return 0;
	pr_warn("pad-vdec: command %#x refused: %d\n", id, status);
	return status == -2 ? -EBUSY : -EINVAL;		/* -2: too many sessions */
}

static void *shm_ptr(struct pad_vdec *d, u64 fw, size_t size)
{
	u64 off = (fw & 0x0fffffff) - (d->shm.iova & 0x0fffffff);	/* the firmware's own view keeps only the low 28 bits */

	return off <= d->shm.size && size <= d->shm.size - off && !(off & 7) ? d->shm.va + off : NULL;
}

static void core_power(struct pad_vdec_ses *s, bool on)
{
	struct pad_vdec *d = s->d;
	int ret = 0;

	scoped_guard(mutex, &d->power_lock) {
		if (on) {
			if (!d->powered)
				ret = d->ops->power(d->hw, true);
			if (!ret) {		/* count only what is really on */
				d->powered++;
				s->power++;
			}
		} else if (s->power > 0) {
			s->power--;
			if (!--d->powered)
				d->ops->power(d->hw, false);
		} else {
			pr_warn("pad-vdec: firmware released a core it does not hold\n");
		}
	}
	if (ret)
		died(d, "decoder core does not power on", -ret);
}

static int mem_alloc(struct pad_vdec_ses *s, struct vdec_mem *m)
{
	struct pad_vdec *d = s->d;
	struct mem *n;
	int ret;

	m->iova = m->pa = m->va = 0;
	if (m->type > VDEC_MEM_UBE_HW || !m->len || m->len > MAX_MEM || s->mem_total + m->len > MAX_MEM)
		return -ENOMEM;
	n = kzalloc(sizeof(*n), GFP_KERNEL);
	if (!n)
		return -ENOMEM;
	n->buf.type = m->type;
	n->buf.size = PAGE_ALIGN((size_t)m->len + (m->type == VDEC_MEM_SW ? 256 : 0));	/* room for its cache lines */
	ret = d->ops->alloc(d->hw, &n->buf);
	if (ret) {
		kfree(n);
		return ret;
	}
	if (m->type == VDEC_MEM_SW && n->buf.iova >> 28 != (n->buf.iova + n->buf.size - 1) >> 28) {
		d->ops->free(d->hw, &n->buf);		/* it can only see one 256 MB window */
		kfree(n);
		return -ENOMEM;
	}
	n->id = ++s->mem_next;
	m->va = n->id;
	m->iova = m->pa = n->buf.iova;
	s->mem_total += n->buf.size;
	list_add_tail(&n->list, &s->mem);
	return 0;
}

static void mem_drop(struct pad_vdec_ses *s, struct mem *n)
{
	list_del(&n->list);
	s->mem_total -= n->buf.size;
	if (!s->d->leak)
		s->d->ops->free(s->d->hw, &n->buf);
	kfree(n);
}

static int mem_free(struct pad_vdec_ses *s, const struct vdec_mem *m)
{
	struct mem *n;

	list_for_each_entry(n, &s->mem, list)
		if (n->id == m->va && n->buf.iova == m->iova) {
			mem_drop(s, n);
			return 0;
		}
	pr_warn("pad-vdec: firmware freed memory it does not have\n");
	return -EINVAL;
}

static void answer(struct pad_vdec *d, struct vdec_obj *o, struct pad_vdec_ses *s, u32 len)
{
	struct vdec_head *h = (struct vdec_head *)o->buf;
	u32 id = h->msg_id;

	h->msg_id = id == VDEC_FW_CHECK_CODEC ? VDEC_CHECK_CODEC_DONE : id + VDEC_ANSWER;
	if (s)
		h->ctx_id = s->cookie;
	if (send(d, o->id, o->buf, len) && !test_bit(0, &d->dead))
		died(d, "cannot answer request", id);
}

static void request(struct pad_vdec *d, struct vdec_obj *o)
{
	struct vdec_head *h = (struct vdec_head *)o->buf;
	struct vdec_mem_op *m = (struct vdec_mem_op *)o->buf;
	struct vdec_ack *a = (struct vdec_ack *)o->buf;
	struct pad_vdec_ses *s;
	u32 len = sizeof(*a);

	if (h->msg_id == VDEC_FW_MEM_ALLOC && m->mem.type == VDEC_MEM_SHM) {	/* its first question, before any session exists */
		h->status = 0;
		m->mem = (struct vdec_mem){ VDEC_MEM_SHM, d->shm.size, d->shm.iova, d->shm.iova, 1 };
		m->fw_addr[0] = pack(d->shm.prop_iova);
		m->fw_addr[1] = pack(d->shm.log_iova);
		answer(d, o, NULL, sizeof(*m));
		return;
	}
	s = h->ap_inst <= DEV_COOKIE ? xa_load(&d->sessions, h->ap_inst) : NULL;
	if (!s) {
		died(d, "request for a session that does not exist", h->msg_id);
		return;
	}
	switch (h->msg_id) {
	case VDEC_FW_CHECK_CODEC:	/* status carries "protected video"; the firmware asks this for every codec it knows */
		h->status = a->codec_id == s->codec && !h->status ? 0 : -1;
		break;
	case VDEC_FW_PUT_FRAME:
		s->ready(s->priv);
		break;
	case VDEC_FW_LOCK_CORE:
	case VDEC_FW_UNLOCK_CORE:
		core_power(s, h->msg_id == VDEC_FW_LOCK_CORE);
		break;
	case VDEC_FW_MEM_ALLOC:
		h->status = mem_alloc(s, &m->mem);
		len = sizeof(*m);
		break;
	case VDEC_FW_MEM_FREE:
		h->status = mem_free(s, &m->mem);
		len = sizeof(*m);
		break;
	default:			/* no second stage on this chip, and the firmware takes the decoder's interrupt itself */
		died(d, "request this driver does not know", h->msg_id);
		return;
	}
	answer(d, o, s, len);
}

static void message(struct pad_vdec *d, struct vdec_obj *o)
{
	struct vdec_head *h = (struct vdec_head *)o->buf;
	int i;

	dma_rmb();
	if (h->msg_id >= VDEC_FW_PUT_FRAME) {
		request(d, o);
		return;
	}
	for (i = 0; i < 2; i++) {
		struct call *c = &d->call[i];

		guard(spinlock_irqsave)(&c->state);
		if (c->want && c->want == h->msg_id && c->cookie == h->ap_inst) {
			c->want = 0;
			c->answer = *o;
			complete(&c->done);
			return;
		}
	}
	died(d, "answer nobody asked for", h->msg_id);
}

static void work(struct work_struct *w)
{
	struct pad_vdec *d = container_of(w, struct pad_vdec, work);
	struct vdec_obj o;

	while (kfifo_out_spinlocked(&d->queue, &o, 1, &d->queue_lock))
		if (!test_bit(0, &d->dead))
			message(d, &o);
	if (test_bit(0, &d->dead) && !d->told) {
		struct pad_vdec_ses *s;
		unsigned long i;

		d->told = true;
		xa_for_each(&d->sessions, i, s)		/* forget() waits for this worker before it frees one */
			s->ready(s->priv);
	}
}

/* ---- start on demand, stop when idle ---- */

/* With run_lock, and without users: so without sessions, and nobody waits for an answer. */
static void stop_idle(struct pad_vdec *d)
{
	if (!d->running || d->users || !d->ops->run || test_bit(0, &d->dead))
		return;
	d->running = false;
	if (d->ops->run(d->hw, false)) {
		died(d, "firmware does not stop", 0);
		return;
	}
	flush_work(&d->work);			/* nothing new arrives; what is left was for the firmware that is gone */
}

static void idle_work(struct work_struct *w)
{
	struct pad_vdec *d = container_of(to_delayed_work(w), struct pad_vdec, idle);

	guard(mutex)(&d->run_lock);
	stop_idle(d);
}

int pad_vdec_get(struct pad_vdec *d)
{
	int ret;

	guard(mutex)(&d->run_lock);
	if (test_bit(0, &d->dead))
		return -EIO;
	if (d->asleep)
		return -EBUSY;
	if (!d->running && d->ops->run) {
		ret = d->ops->run(d->hw, true);
		if (ret)
			return died(d, "firmware does not start", -ret);
	}
	d->running = true;
	d->users++;
	return 0;
}
EXPORT_SYMBOL_GPL(pad_vdec_get);

void pad_vdec_put(struct pad_vdec *d)
{
	guard(mutex)(&d->run_lock);
	if (!WARN_ON(!d->users) && !--d->users)
		mod_delayed_work(system_dfl_wq, &d->idle, msecs_to_jiffies(idle_ms));
}
EXPORT_SYMBOL_GPL(pad_vdec_put);

int pad_vdec_sleep(struct pad_vdec *d)
{
	guard(mutex)(&d->run_lock);
	if (d->users && !test_bit(0, &d->dead))
		return -EBUSY;
	stop_idle(d);
	d->asleep = true;
	return 0;
}
EXPORT_SYMBOL_GPL(pad_vdec_sleep);

void pad_vdec_wake(struct pad_vdec *d)
{
	guard(mutex)(&d->run_lock);
	d->asleep = false;
}
EXPORT_SYMBOL_GPL(pad_vdec_wake);

void pad_vdec_rx(struct pad_vdec *d, const struct vdec_obj *obj)
{
	bool ok = obj->len >= sizeof(struct vdec_head) && obj->len <= sizeof(obj->buf);

	if (ok && !kfifo_in_spinlocked(&d->queue, obj, 1, &d->queue_lock))
		ok = false;
	if (!ok) {	/* leave ops->dead(), which may sleep, to whoever waits */
		pr_err_ratelimited("pad-vdec: broken or too many messages, dropped\n");
		return;
	}
	queue_work(d->wq, &d->work);
}
EXPORT_SYMBOL_GPL(pad_vdec_rx);

struct pad_vdec *pad_vdec_create(const struct pad_vdec_ops *ops, void *hw, const struct pad_vdec_shm *shm, unsigned int timeout_ms)
{
	struct pad_vdec *d;
	int i;

	if (shm->size < sizeof(struct vdec_vsi) || (shm->iova & 0x0fffffff) + shm->size > 0x10000000)
		return ERR_PTR(-EINVAL);
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return ERR_PTR(-ENOMEM);
	d->wq = alloc_ordered_workqueue("pad-vdec", WQ_HIGHPRI | WQ_MEM_RECLAIM);
	if (!d->wq) {
		kfree(d);
		return ERR_PTR(-ENOMEM);
	}
	d->ops = ops;
	d->hw = hw;
	d->shm = *shm;
	d->timeout = msecs_to_jiffies(timeout_ms);
	for (i = 0; i < 2; i++) {
		mutex_init(&d->call[i].lock);
		spin_lock_init(&d->call[i].state);
		init_completion(&d->call[i].done);
	}
	init_completion(&d->stopped);
	mutex_init(&d->send);
	mutex_init(&d->power_lock);
	mutex_init(&d->run_lock);
	INIT_DELAYED_WORK(&d->idle, idle_work);
	xa_init_flags(&d->sessions, XA_FLAGS_ALLOC1);
	INIT_KFIFO(d->queue);
	spin_lock_init(&d->queue_lock);
	INIT_WORK(&d->work, work);
	return d;
}
EXPORT_SYMBOL_GPL(pad_vdec_create);

void pad_vdec_destroy(struct pad_vdec *d)
{
	cancel_delayed_work_sync(&d->idle);
	destroy_workqueue(d->wq);
	WARN_ON(!xa_empty(&d->sessions));
	xa_destroy(&d->sessions);
	kfree(d);
}
EXPORT_SYMBOL_GPL(pad_vdec_destroy);

int pad_vdec_query(struct pad_vdec *d, u32 id, void *out, size_t size)
{
	struct vdec_query q = { .h = { .msg_id = VDEC_QUERY_CAP, .ap_inst = DEV_COOKIE }, .ap_data = 1, .id = id };
	struct vdec_query_ack *a;
	struct vdec_obj o;
	void *p;
	int ret;

	if (size != VDEC_CAPS * (id == VDEC_CAP_FORMATS ? sizeof(struct vdec_fmt) : sizeof(struct vdec_size)))
		return -EINVAL;
	ret = call(d, VDEC_CH_COMMON, DEV_COOKIE, &q, sizeof(q), &o);
	if (ret)
		return ret;
	a = (struct vdec_query_ack *)o.buf;
	p = shm_ptr(d, a->fw_data, size);
	if (!p || a->id != id)
		return died(d, "capabilities in a wrong place", id);
	memcpy(out, p, size);
	return 0;
}
EXPORT_SYMBOL_GPL(pad_vdec_query);

static u32 codec_of(u32 fourcc)
{
	switch (fourcc) {
	case V4L2_PIX_FMT_H264: return 1;
	case V4L2_PIX_FMT_HEVC: return 2;
	case V4L2_PIX_FMT_VP8: return 4;
	case V4L2_PIX_FMT_VP9: return 5;
	case V4L2_PIX_FMT_MPEG4: return 6;
	case V4L2_PIX_FMT_H263: return 7;
	case V4L2_PIX_FMT_AV1: return 12;
	}
	return 0;
}

static void forget(struct pad_vdec_ses *s)
{
	struct mem *n, *t;

	xa_erase(&s->d->sessions, s->cookie);
	flush_work(&s->d->work);		/* from here on the worker cannot know this session */
	if (test_bit(0, &s->d->dead))
		wait_for_completion(&s->d->stopped);	/* nothing may be freed under a running firmware */
	while (s->power > 0)
		core_power(s, false);
	list_for_each_entry_safe(n, t, &s->mem, list)
		mem_drop(s, n);
	kfree(s);
}

struct pad_vdec_ses *pad_vdec_open(struct pad_vdec *d, u32 fourcc, void (*ready)(void *priv), void *priv)
{
	struct vdec_init m = { .msg_id = VDEC_INIT };
	struct pad_vdec_ses *s;
	struct vdec_obj o;
	int ret;

	if (!codec_of(fourcc))
		return ERR_PTR(-EINVAL);
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_PTR(-ENOMEM);
	s->d = d;
	s->fourcc = fourcc;
	s->codec = codec_of(fourcc);
	s->ready = ready;
	s->priv = priv;
	INIT_LIST_HEAD(&s->mem);
	ret = xa_alloc_cyclic(&d->sessions, &s->cookie, s, XA_LIMIT(1, DEV_COOKIE - 1), &d->next, GFP_KERNEL);
	if (ret < 0) {
		kfree(s);
		return ERR_PTR(ret);
	}
	m.ctx_id = s->cookie;
	m.ap_inst = s->cookie;
	ret = call(d, VDEC_CH_COMMON, s->cookie, &m, sizeof(m), &o);
	if (!ret) {
		s->fw_inst = ((struct vdec_init_ack *)o.buf)->fw_inst;
		s->vsi = shm_ptr(d, s->fw_inst, sizeof(*s->vsi));
		if (!s->vsi)
			ret = died(d, "session data in a wrong place", (u32)s->fw_inst);
	}
	if (ret) {
		forget(s);
		return ERR_PTR(ret);
	}
	WRITE_ONCE(s->vsi->ipi_blocked, 0);
	WRITE_ONCE(s->vsi->wait_align, 0);
	return s;
}
EXPORT_SYMBOL_GPL(pad_vdec_open);

static int simple(struct pad_vdec_ses *s, u32 id, u32 arg)
{
	struct vdec_cmd m = { .msg_id = id, .ctx_id = s->cookie, .fw_inst = s->fw_inst, .drain_type = arg };

	return call(s->d, VDEC_CH_COMMON, s->cookie, &m, sizeof(m), NULL);
}

void pad_vdec_close(struct pad_vdec_ses *s)
{
	/* If the firmware does not confirm, it may still write to this session's memory: ops->dead() has stopped it by then. */
	if (simple(s, VDEC_DEINIT, 0) && !test_bit(0, &s->d->dead))
		died(s->d, "session does not close", s->cookie);
	forget(s);
}
EXPORT_SYMBOL_GPL(pad_vdec_close);

int pad_vdec_reset(struct pad_vdec_ses *s, u32 how)
{
	return simple(s, VDEC_RESET, how);
}
EXPORT_SYMBOL_GPL(pad_vdec_reset);

int pad_vdec_set_param(struct pad_vdec_ses *s, u32 id, u32 a, u32 b)
{
	struct vdec_param m = { .msg_id = VDEC_SET_PARAM, .ctx_id = s->cookie, .fw_inst = s->fw_inst, .id = id, .data = { a, b } };

	if (id == VDEC_PAR_PLANES) {		/* planes per frame: not a message, just a field */
		WRITE_ONCE(s->vsi->dec.fb_planes, a);
		return 0;
	}
	return call(s->d, VDEC_CH_COMMON, s->cookie, &m, sizeof(m), NULL);
}
EXPORT_SYMBOL_GPL(pad_vdec_set_param);

int pad_vdec_give_frame(struct pad_vdec_ses *s, const struct pad_vdec_frame *fb)
{
	struct vdec_param m = { .msg_id = VDEC_FRAME_BUFFER, .ctx_id = s->cookie, .fw_inst = s->fw_inst };
	struct vdec_give_fb g = {};

	BUILD_BUG_ON(sizeof(g) != sizeof(m.data));
	if (fb) {
		if (fb->index >= VDEC_RING)
			return -EINVAL;
		g = (struct vdec_give_fb){ .fb = fb->index + 1, .y = fb->y, .c = fb->c, .general = -1ULL, .index = fb->index };
	}
	memcpy(m.data, &g, sizeof(g));
	return call(s->d, VDEC_CH_RESOURCE, s->cookie, &m, sizeof(m), NULL);
}
EXPORT_SYMBOL_GPL(pad_vdec_give_frame);

int pad_vdec_decode(struct pad_vdec_ses *s, u32 bs_index, u64 bs_iova, u32 bytes, u32 length, u64 timestamp,
		    const struct pad_vdec_frame *fb, u32 *changed)
{
	struct vdec_start m = { .msg_id = VDEC_START, .ctx_id = s->cookie, .fw_inst = s->fw_inst, .data = { bytes, length } };
	struct vdec_dec *v = &s->vsi->dec;
	int ret;

	if (bs_index >= VDEC_RING || (fb && fb->index >= VDEC_RING) || bytes > length)
		return -EINVAL;
	v->bs = bs_index + 1;
	v->bs_dma = bs_iova;
	v->fb = fb ? fb->index + 1 : 0;
	v->index = fb ? fb->index : 0xff;
	v->fb_dma[0] = fb ? fb->y : 0;
	v->fb_dma[1] = fb ? fb->c : 0;
	v->timestamp = timestamp;
	s->vsi->general_fd = -1;
	s->vsi->general_size = 0;
	ret = call(s->d, VDEC_CH_COMMON, s->cookie, &m, sizeof(m), NULL);
	*changed = ret ? 0 : READ_ONCE(v->changed);
	return ret;
}
EXPORT_SYMBOL_GPL(pad_vdec_decode);

/* Take the next slot of a ring the firmware fills. */
static int ring_next(struct pad_vdec_ses *s, u32 *rd, u32 *count)
{
	u32 n = READ_ONCE(*count), i = READ_ONCE(*rd);

	if (test_bit(0, &s->d->dead))
		return -EIO;
	if (!n)
		return -ENOENT;
	if (n > VDEC_RING || i >= VDEC_RING)
		return died(s->d, "broken list in shared memory", n);
	dma_rmb();
	return i;
}

static void ring_done(u32 *rd, u32 *count, u32 i)
{
	WRITE_ONCE(*rd, (i + 1) % VDEC_RING);
	WRITE_ONCE(*count, READ_ONCE(*count) - 1);
}

int pad_vdec_next_frame(struct pad_vdec_ses *s, struct pad_vdec_done *f)
{
	int show, i;

	for (show = 1; show >= 0; show--) {		/* show first, then the ones that may be used again */
		struct vdec_fb_ring *r = show ? &s->vsi->disp : &s->vsi->free_fb;
		struct vdec_fb_entry e;

		i = ring_next(s, &r->rd, &r->count);
		if (i == -ENOENT)
			continue;
		if (i < 0)
			return i;
		e = r->fb[i];
		if (!e.fb || e.fb > VDEC_RING)
			return died(s->d, "frame that does not exist", (u32)e.fb);
		ring_done(&r->rd, &r->count, i);
		*f = (struct pad_vdec_done){ .index = e.fb - 1, .timestamp = e.timestamp, .show = show,
			.no_output = show && e.flag, .eos = !show && e.flag };
		return 1;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(pad_vdec_next_frame);

int pad_vdec_next_bs(struct pad_vdec_ses *s, u32 *bs_index)
{
	struct vdec_bs_ring *r = &s->vsi->free_bs;
	int i = ring_next(s, &r->rd, &r->count);
	u64 v;

	if (i < 0)
		return i == -ENOENT ? 0 : i;
	v = r->bs[i];
	if (!v || v > VDEC_RING)
		return died(s->d, "bitstream buffer that does not exist", (u32)v);
	ring_done(&r->rd, &r->count, i);
	*bs_index = v - 1;
	return 1;
}
EXPORT_SYMBOL_GPL(pad_vdec_next_bs);

void pad_vdec_info(struct pad_vdec_ses *s, struct vdec_pic *pic, struct vdec_rect *crop, u32 *frames)
{
	*pic = s->vsi->pic;
	*crop = s->vsi->crop;
	*frames = min_t(u32, READ_ONCE(s->vsi->dec.dpb_sz), VDEC_RING - 1) + 1;
}
EXPORT_SYMBOL_GPL(pad_vdec_info);

u32 pad_vdec_mode(struct pad_vdec_ses *s)
{
	return READ_ONCE(s->vsi->input_driven);
}
EXPORT_SYMBOL_GPL(pad_vdec_mode);

bool pad_vdec_blocked(struct pad_vdec_ses *s)
{
	return READ_ONCE(s->vsi->ipi_blocked);
}
EXPORT_SYMBOL_GPL(pad_vdec_blocked);

void pad_vdec_block(struct pad_vdec_ses *s, bool block)
{
	WRITE_ONCE(s->vsi->ipi_blocked, block);
}
EXPORT_SYMBOL_GPL(pad_vdec_block);

bool pad_vdec_dead(struct pad_vdec *d)
{
	return test_bit(0, &d->dead);
}
EXPORT_SYMBOL_GPL(pad_vdec_dead);

bool pad_vdec_may_free(struct pad_vdec *d)
{
	if (!test_bit(0, &d->dead))
		return true;
	wait_for_completion(&d->stopped);
	return !d->leak;
}
EXPORT_SYMBOL_GPL(pad_vdec_may_free);

u32 pad_vdec_fourcc(u32 fw)
{
	if (fw == v4l2_fourcc('H', '2', '6', '5'))
		fw = V4L2_PIX_FMT_HEVC;
	if (fw == v4l2_fourcc('A', 'V', '1', '0'))
		fw = V4L2_PIX_FMT_AV1;
	return codec_of(fw) ? fw : 0;
}
EXPORT_SYMBOL_GPL(pad_vdec_fourcc);

MODULE_DESCRIPTION("Moto Pad 2026: video decoder firmware protocol");
MODULE_LICENSE("GPL");
