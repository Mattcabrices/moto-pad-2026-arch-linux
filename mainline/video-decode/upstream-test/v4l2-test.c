// SPDX-License-Identifier: GPL-2.0
/* Emulator only: uses the pretend decoder (pad_vdec_fake.c) through /dev/videoN the way players do. usage: v4l2-test [die] */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "fake_stream.h"

#define OUT V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define CAP V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
#define MAXB 32
#define MAXF 4000

struct map { void *p; size_t len; };
struct dec {
	int fd, nout, ncap, cap_on, out_on, change, last, eos, err, bad_out, restarts;
	struct map out[MAXB], cap[MAXB];
	int free_out[MAXB], nfree;
	int paused, resume, resumes;		/* resume: go on with the same frame buffers if they fit */
	int held[MAXB], nheld, hold;		/* frames the "player" still shows */
	unsigned w, h, vw, vh, size; int vx, vy;
	int got[MAXF], ngot, min_id;		/* min_id: ids below are from before a seek */
	char why[200];
};
static int passed, failed;

static int say(struct dec *d, const char *f, ...)
{
	va_list a;

	if (!d->why[0]) {
		va_start(a, f);
		vsnprintf(d->why, sizeof(d->why), f, a);
		va_end(a);
	}
	return -1;
}
static void result(int ok, const char *name, struct dec *d)
{
	printf("v4l2-test: %s %s%s%s\n", ok ? "PASS" : "FAIL", name, ok ? "" : ": ", ok ? "" : d->why);
	__atomic_fetch_add(ok ? &passed : &failed, 1, __ATOMIC_SEQ_CST);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static struct timeval ts(int id)		/* passes 2^32 microseconds on the way */
{
	long long us = 4294900000LL + id * 33367LL;
	return (struct timeval){ us / 1000000, us % 1000000 };
}

static void unmap(struct map *m, int n) { for (int i = 0; i < n; i++) munmap(m[i].p, m[i].len); }

static int buffers(struct dec *d, int type, int n)
{
	struct v4l2_requestbuffers r = { .count = n, .type = type, .memory = V4L2_MEMORY_MMAP };
	struct map *m = type == OUT ? d->out : d->cap;
	int *have = type == OUT ? &d->nout : &d->ncap;

	unmap(m, *have);
	*have = 0;
	if (ioctl(d->fd, VIDIOC_REQBUFS, &r))
		return say(d, "REQBUFS %d: %s", n, strerror(errno));
	for (unsigned i = 0; n && i < r.count; i++) {
		struct v4l2_plane p[2] = {};
		struct v4l2_buffer b = { .index = i, .type = type, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 2 };

		if (ioctl(d->fd, VIDIOC_QUERYBUF, &b))
			return say(d, "QUERYBUF: %s", strerror(errno));
		m[i].len = p[0].length;
		m[i].p = mmap(NULL, m[i].len, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, p[0].m.mem_offset);
		if (m[i].p == MAP_FAILED)
			return say(d, "mmap: %s", strerror(errno));
		*have = i + 1;
	}
	if (type == OUT)
		for (d->nfree = 0; d->nfree < d->nout; d->nfree++)
			d->free_out[d->nfree] = d->nfree;
	return 0;
}

static int queue(struct dec *d, int type, int i, unsigned bytes, struct timeval t)
{
	struct v4l2_plane p[1] = { { .bytesused = bytes } };
	struct v4l2_buffer b = { .index = i, .type = type, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1, .timestamp = t };

	if (!ioctl(d->fd, VIDIOC_QBUF, &b))
		return 0;
	d->err |= errno == EIO;		/* the stream may fail right between DQBUF and this */
	return say(d, "QBUF type %d: %s", type, strerror(errno));
}

static int stream(struct dec *d, int type, int on)
{
	if (ioctl(d->fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &type))
		return say(d, "STREAM%s type %d: %s", on ? "ON" : "OFF", type, strerror(errno));
	*(type == OUT ? &d->out_on : &d->cap_on) = on;
	if (!on && type == OUT)
		for (d->nfree = 0; d->nfree < d->nout; d->nfree++)
			d->free_out[d->nfree] = d->nfree;
	if (!on && type == CAP)
		d->nheld = 0;
	return 0;
}

static int cap_start(struct dec *d)		/* after a source change, as the V4L2 documentation says */
{
	struct v4l2_format f = { .type = CAP };
	struct v4l2_selection s = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
	struct v4l2_control c = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE };

	if (d->cap_on && stream(d, CAP, 0))
		return -1;
	if (buffers(d, CAP, 0))
		return -1;
	if (ioctl(d->fd, VIDIOC_G_FMT, &f) || ioctl(d->fd, VIDIOC_G_SELECTION, &s) || ioctl(d->fd, VIDIOC_G_CTRL, &c))
		return say(d, "G_FMT/G_SELECTION/G_CTRL: %s", strerror(errno));
	d->w = f.fmt.pix_mp.width; d->h = f.fmt.pix_mp.height; d->size = f.fmt.pix_mp.plane_fmt[0].sizeimage;
	d->vw = s.r.width; d->vh = s.r.height; d->vx = s.r.left; d->vy = s.r.top;
	if (f.fmt.pix_mp.pixelformat != v4l2_fourcc('M', '2', '1', 'S') || f.fmt.pix_mp.num_planes != 1 || d->size < d->w * d->h * 3 / 2)
		return say(d, "strange frame format");
	if (buffers(d, CAP, c.value + 1 + d->hold))
		return -1;
	for (int i = 0; i < d->ncap; i++)
		if (queue(d, CAP, i, 0, (struct timeval){}))
			return -1;
	d->change = d->last = 0;
	d->restarts++;
	return stream(d, CAP, 1);
}

static int dec_open(struct dec *d, unsigned fourcc, unsigned w, unsigned h)
{
	struct v4l2_format f = { .type = OUT };
	struct v4l2_event_subscription s = { .type = V4L2_EVENT_SOURCE_CHANGE }, e = { .type = V4L2_EVENT_EOS };

	memset(d, 0, sizeof(*d));
	d->fd = open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (d->fd < 0)
		return say(d, "open: %s", strerror(errno));
	f.fmt.pix_mp.pixelformat = fourcc; f.fmt.pix_mp.width = w; f.fmt.pix_mp.height = h; f.fmt.pix_mp.num_planes = 1;
	if (ioctl(d->fd, VIDIOC_S_FMT, &f) || f.fmt.pix_mp.pixelformat != fourcc)
		return say(d, "S_FMT: %s", strerror(errno));
	if (ioctl(d->fd, VIDIOC_SUBSCRIBE_EVENT, &s) || ioctl(d->fd, VIDIOC_SUBSCRIBE_EVENT, &e))
		return say(d, "SUBSCRIBE_EVENT: %s", strerror(errno));
	return buffers(d, OUT, 4);
}

static void dec_close(struct dec *d)
{
	unmap(d->out, d->nout);
	unmap(d->cap, d->ncap);
	if (d->fd >= 0)
		close(d->fd);
}

static int cmd(struct dec *d, int c) { struct v4l2_decoder_cmd x = { .cmd = c }; return ioctl(d->fd, VIDIOC_DECODER_CMD, &x) ? -errno : 0; }

static uint8_t header[64], header2[64];	/* real headers behind each fake access unit; the second from frame crop_from on */
static int crop_from;
static struct v4l2_rect crops[2];

static int feed(struct dec *d, const struct fake_au *au)	/* 1: no room now */
{
	int i;

	if (!d->nfree)
		return 1;
	i = d->free_out[--d->nfree];
	*(struct fake_au *)d->out[i].p = *au;
	memcpy(d->out[i].p + sizeof(*au), crop_from && (int)au->id >= crop_from ? header2 : header, sizeof(header));
	return queue(d, OUT, i, 200, ts(au->id));
}

static int cap_resume(struct dec *d)		/* 0: did not fit */
{
	struct v4l2_format f = { .type = CAP };
	struct v4l2_selection s = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
	struct v4l2_control c = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE };
	int r;

	if (ioctl(d->fd, VIDIOC_G_FMT, &f) || ioctl(d->fd, VIDIOC_G_SELECTION, &s) || ioctl(d->fd, VIDIOC_G_CTRL, &c))
		return say(d, "G_FMT/G_SELECTION/G_CTRL: %s", strerror(errno));
	if (!d->ncap || c.value > d->ncap || f.fmt.pix_mp.plane_fmt[0].sizeimage > d->cap[0].len)
		return 0;
	d->w = f.fmt.pix_mp.width; d->h = f.fmt.pix_mp.height; d->size = f.fmt.pix_mp.plane_fmt[0].sizeimage;
	d->vw = s.r.width; d->vh = s.r.height; d->vx = s.r.left; d->vy = s.r.top;
	d->change = d->last = 0;
	d->restarts++;
	d->resumes++;
	r = cmd(d, V4L2_DEC_CMD_START);
	return r ? say(d, "START after a new format: %s", strerror(-r)) : 1;
}

static int events(struct dec *d)
{
	struct v4l2_event e;

	while (!ioctl(d->fd, VIDIOC_DQEVENT, &e)) {
		d->change |= e.type == V4L2_EVENT_SOURCE_CHANGE;
		d->eos += e.type == V4L2_EVENT_EOS;
	}
	return 0;
}

static int frame(struct dec *d, struct v4l2_buffer *b, unsigned bytes)
{
	uint64_t *p = d->cap[b->index].p, id = p[0], end = *(uint64_t *)(d->cap[b->index].p + bytes - 8);
	struct timeval t = ts(id);

	if (bytes != d->size || id != end)
		return say(d, "frame of %u bytes, starts as %llu, ends as %llu", bytes, (unsigned long long)id, (unsigned long long)end);
	if (t.tv_sec != b->timestamp.tv_sec || t.tv_usec != b->timestamp.tv_usec)
		return say(d, "frame %llu has time %lld.%06lld", (unsigned long long)id, (long long)b->timestamp.tv_sec, (long long)b->timestamp.tv_usec);
	if (crop_from) {
		struct v4l2_rect *c = &crops[(int)id >= crop_from];

		if (d->vx != c->left || d->vy != c->top || d->vw != c->width || d->vh != c->height)
			return say(d, "frame %d comes with visible part %ux%u at %d,%d", (int)id, d->vw, d->vh, d->vx, d->vy);
	}
	if ((int)id >= d->min_id && d->ngot < MAXF)
		d->got[d->ngot++] = id;
	return 0;
}

/* One round of a player's loop. 0: went on, -1: error (d->why, or d->err for EIO) */
static int step(struct dec *d, int wait_ms)
{
	struct pollfd pf = { .fd = d->fd, .events = POLLIN | POLLPRI | (d->nfree < d->nout ? POLLOUT : 0) };

	poll(&pf, 1, wait_ms);
	events(d);
	for (;;) {
		struct v4l2_plane p[1] = {};
		struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1 };

		if (!d->out_on || ioctl(d->fd, VIDIOC_DQBUF, &b)) {
			if (d->out_on && errno == EIO)
				return d->err = 1, say(d, "input: EIO");
			break;
		}
		d->bad_out += !!(b.flags & V4L2_BUF_FLAG_ERROR);
		d->free_out[d->nfree++] = b.index;
	}
	while (d->cap_on && !d->paused) {
		struct v4l2_plane p[1] = {};
		struct v4l2_buffer b = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1 };

		if (ioctl(d->fd, VIDIOC_DQBUF, &b)) {
			if (errno == EIO)
				return d->err = 1, say(d, "frames: EIO");
			if (errno != EAGAIN && errno != EPIPE)
				return say(d, "DQBUF: %s", strerror(errno));
			break;
		}
		if (p[0].bytesused && frame(d, &b, p[0].bytesused))
			return -1;
		if (!p[0].bytesused && !(b.flags & V4L2_BUF_FLAG_LAST))
			return say(d, "empty frame that is not the last");
		if (b.flags & V4L2_BUF_FLAG_LAST)
			d->last = 1;
		d->held[d->nheld++] = b.index;
		while (d->nheld > d->hold) {
			if (queue(d, CAP, d->held[0], 0, (struct timeval){}))
				return -1;
			memmove(d->held, d->held + 1, --d->nheld * sizeof(int));
		}
	}
	events(d);
	if (d->change && !d->paused && d->last && d->cap_on && d->resume) {
		int r = cap_resume(d);

		if (r)
			return r < 0 ? r : 0;
	}
	if (d->change && !d->paused && (d->last || !d->cap_on))
		return cap_start(d);
	return 0;
}

/* Frames in decode order I P B B P B B .., a new start every 12. Returns the number of access units. */
static int make(struct fake_au *a, int first, int n, unsigned w, unsigned h)
{
	int k = 0;

	for (int g = 0; g < n; g += 12)
		for (int i = 0; i < 12 && g + i < n;) {
			int m = i ? (n - g - i < 3 ? n - g - i : 12 - i < 3 ? 12 - i : 3) : 1;

			a[k++] = (struct fake_au){ FAKE_MAGIC, w, h, first + g + i + m - 1, i ? 0 : FAKE_KEY };
			for (int b = 0; b < m - 1; b++)
				a[k++] = (struct fake_au){ FAKE_MAGIC, w, h, first + g + i + b, FAKE_B };
			i += m;
		}
	return k;
}

static int play(struct dec *d, const struct fake_au *a, int n, int stop)
{
	double end = now() + 10;
	int i = 0, r;

	while (now() < end) {
		while (i < n && !(r = feed(d, &a[i])))
			i++;
		if (d->why[0])
			return -1;
		if (i == n && stop) {
			r = cmd(d, V4L2_DEC_CMD_STOP);
			if (r)
				return say(d, "STOP: %s", strerror(-r));
			stop = 0;
			n = -1;
		}
		if (step(d, 100))
			return -1;
		if (n == -1 && d->last && !d->change)
			return 0;
		if (i == n && d->nfree == d->nout)
			return 0;
	}
	return say(d, "stuck: fed %d of %d, %d frames, last %d, change %d", i, n, d->ngot, d->last, d->change);
}

static int expect(struct dec *d, int first, int n, const struct fake_au *a, int na)	/* a: some may be left out on purpose */
{
	int k = 0;

	for (int id = first; id < first + n; id++) {
		int skip = 0;

		for (int i = 0; i < na; i++)
			skip |= a[i].id == (unsigned)id && (a[i].flags & (FAKE_NO_OUTPUT | FAKE_BROKEN));
		if (skip)
			continue;
		if (k >= d->ngot || d->got[k] != id)
			return say(d, "frame %d of %d is %d, should be %d", k, d->ngot, k < d->ngot ? d->got[k] : -1, id);
		k++;
	}
	return k == d->ngot ? 0 : say(d, "%d frames too many", d->ngot - k);
}

static struct fake_au A[MAXF];

static void t_formats(void)
{
	struct dec d;
	int ok = !dec_open(&d, V4L2_PIX_FMT_HEVC, 1920, 1080), n = 0;
	struct v4l2_fmtdesc f = { .type = OUT };
	struct v4l2_frmsizeenum s = { .pixel_format = V4L2_PIX_FMT_HEVC };
	struct v4l2_capability c = {};
	struct v4l2_format big = { .type = OUT };
	unsigned want[4] = { V4L2_PIX_FMT_H264, V4L2_PIX_FMT_HEVC, V4L2_PIX_FMT_VP9, V4L2_PIX_FMT_AV1 };

	for (; !ioctl(d.fd, VIDIOC_ENUM_FMT, &f); f.index = ++n)
		if (n > 3 || f.pixelformat != want[n] || !(f.flags & V4L2_FMT_FLAG_COMPRESSED))
			ok = 0;
	f = (struct v4l2_fmtdesc){ .type = CAP };
	ok &= n == 4 && !ioctl(d.fd, VIDIOC_ENUM_FMT, &f) && f.pixelformat == v4l2_fourcc('M', '2', '1', 'S') && f.description[0];
	ok &= !ioctl(d.fd, VIDIOC_ENUM_FRAMESIZES, &s) && s.stepwise.max_width == 2560 && s.stepwise.step_width == 8;
	ok &= !ioctl(d.fd, VIDIOC_QUERYCAP, &c) && c.device_caps == (V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX_FORMAT);
	big.fmt.pix_mp.pixelformat = 1; big.fmt.pix_mp.width = 99999; big.fmt.pix_mp.num_planes = 1; big.fmt.pix_mp.plane_fmt[0].sizeimage = ~0u;
	ok &= !ioctl(d.fd, VIDIOC_TRY_FMT, &big) && big.fmt.pix_mp.pixelformat == V4L2_PIX_FMT_H264 && big.fmt.pix_mp.width == 2560 &&
		big.fmt.pix_mp.plane_fmt[0].sizeimage == 16 << 20;
	big.fmt.pix_mp.plane_fmt[0].sizeimage = 0;
	ok &= ioctl(d.fd, VIDIOC_S_FMT, &big) && errno == EBUSY;		/* it has buffers */
	say(&d, "wrong answer");
	result(ok, "codecs, sizes, formats", &d);
	dec_close(&d);
}

static void t_plain(const char *name, unsigned fourcc, int frames, int hold)
{
	struct dec d;
	int n = make(A, 0, frames, 1920, 1080);
	int ok = !dec_open(&d, fourcc, 1920, 1080);

	d.hold = hold;
	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && !expect(&d, 0, frames, NULL, 0);
	if (ok && (d.eos != 1 || d.vw != 1920 || d.vh != 1080 || d.h != 1088 || d.restarts != 1))
		ok = say(&d, "eos %d, %ux%u in %ux%u, %d starts", d.eos, d.vw, d.vh, d.w, d.h, d.restarts) + 1;
	result(ok, name, &d);
	dec_close(&d);
}

static void t_early(void)	/* as FFmpeg: frame buffers before the header was read; right, then wrong guess */
{
	for (int wrong = 0; wrong < 2; wrong++) {
		struct dec d;
		int n = make(A, 0, 60, 1920, 1080), ok = !dec_open(&d, V4L2_PIX_FMT_H264, wrong ? 640 : 1920, wrong ? 480 : 1080);

		d.hold = 4;
		ok = ok && !stream(&d, OUT, 1) && !cap_start(&d);
		if (ok && d.w != (wrong ? 640u : 1920u))
			ok = say(&d, "guessed %u", d.w) + 1;
		ok = ok && !play(&d, A, n, 1) && !expect(&d, 0, 60, NULL, 0);
		if (ok && d.restarts != 1 + wrong)
			ok = say(&d, "%d starts", d.restarts) + 1;
		result(ok, wrong ? "frame buffers first, wrong size" : "frame buffers first, right size", &d);
		dec_close(&d);
	}
}

static void t_sizes(void)
{
	static const unsigned s[5][2] = { { 1280, 720 }, { 1920, 1080 }, { 640, 360 }, { 1920, 1080 }, { 176, 144 } };
	struct dec d;
	int n = 0, ok = !dec_open(&d, V4L2_PIX_FMT_VP9, 1280, 720);

	for (int i = 0; i < 5; i++)
		n += make(A + n, i * 7, 7, s[i][0], s[i][1]);
	d.hold = 1;
	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && !expect(&d, 0, 35, NULL, 0);
	if (ok && (d.restarts != 5 || d.vw != 176 || d.vh != 144))
		ok = say(&d, "%d starts, %ux%u", d.restarts, d.vw, d.vh) + 1;
	result(ok, "four size changes, nothing lost", &d);
	dec_close(&d);
}

static void t_paused(void)	/* longer than the firmware may take for an answer (3 s), with a new size waiting */
{
	struct dec d;
	int n = make(A, 0, 24, 1280, 720), i, r = 0, ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720);
	double end;

	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, 1, 0) && d.cap_on;
	for (int size = 2; ok && size < 12; size++) {	/* the new size comes after 1..10 more frames */
		int first = 1000 * size;

		d.min_id = first;
		d.ngot = 0;
		n = make(A, first, size, 1280, 720);
		n += make(A + n, first + size, 12, size % 2 ? 640 : 1920, 1080);
		d.paused = 1;
		for (i = 0, end = now() + (size == 9 ? 4.5 : 0.1); ok && now() < end;) {
			while (i < n && !(r = feed(&d, &A[i])))
				i++;
			ok = r >= 0 && !step(&d, 20);
		}
		d.paused = 0;
		ok = ok && !play(&d, A + i, n - i, 1) && !expect(&d, first, size + 12, NULL, 0) && !cmd(&d, V4L2_DEC_CMD_START);
		d.last = 0;
	}
	result(ok, "paused while a new size arrives", &d);
	dec_close(&d);
}

static void t_seek(int both)
{
	struct dec d;
	int ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720);

	d.hold = 2;
	ok = ok && !stream(&d, OUT, 1);
	for (int k = 0; ok && k < 25; k++) {
		int n = make(A, k * 100, 40, k % 5 == 4 ? 640 : 1280, 720), cut = k == 24 ? n : 1 + rand() % n;

		d.min_id = k * 100;
		d.ngot = 0;
		ok = !play(&d, A, cut, k == 24);
		if (ok && k < 24) {
			ok = !stream(&d, OUT, 0);
			events(&d);
			if (ok && both && d.change) {
				ok = !cap_start(&d);
			} else if (ok && both && d.cap_on) {
				ok = !stream(&d, CAP, 0);
				for (int i = 0; ok && i < d.ncap; i++)
					ok = !queue(&d, CAP, i, 0, (struct timeval){});
				ok = ok && !stream(&d, CAP, 1);
				d.last = 0;
			}
			ok = ok && !stream(&d, OUT, 1);
		}
	}
	ok = ok && !expect(&d, 2400, 40, NULL, 0);
	result(ok, both ? "25 seeks, both queues restarted" : "25 seeks, only the input restarted", &d);
	dec_close(&d);
}

static void t_stop(void)
{
	struct dec d;
	int n, ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720);

	d.hold = 1;
	ok = ok && !cmd(&d, V4L2_DEC_CMD_STOP) && !stream(&d, OUT, 1);		/* nothing streams: no effect */
	for (int k = 0; ok && k < 4; k++) {	/* the end, then on from there */
		n = k == 2 ? 0 : make(A, 0, 10 + k, 1280, 720);
		d.ngot = d.last = d.eos = 0;
		ok = !play(&d, A, n, 1) && !expect(&d, 0, k == 2 ? 0 : 10 + k, NULL, 0);
		if (ok && d.eos != 1)
			ok = say(&d, "%d end events", d.eos) + 1;
		if (ok && (cmd(&d, V4L2_DEC_CMD_STOP) || cmd(&d, V4L2_DEC_CMD_START)))
			ok = say(&d, "STOP or START refused") + 1;
	}
	result(ok, "stop and go on, four times", &d);
	dec_close(&d);

	ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720) && !stream(&d, OUT, 1) && !cap_start(&d) && !play(&d, A, 0, 1);
	if (ok && (d.ngot || d.eos != 1))
		ok = say(&d, "%d frames, %d end events", d.ngot, d.eos) + 1;
	result(ok, "stop before any video", &d);
	dec_close(&d);
}

static void t_damaged(int ahead)
{
	struct dec d;
	int n = make(A + 3, 3, 60, 1280, 720) + 3, ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720);

	for (int i = 0; i < 3; i++)	/* starts in the middle: no header yet */
		A[i] = (struct fake_au){ FAKE_MAGIC, 1280, 720, i, 0 };
	A[10].flags |= FAKE_BROKEN;
	A[15].flags |= FAKE_NO_OUTPUT;
	A[16].flags |= FAKE_NO_OUTPUT;
	A[30].flags |= FAKE_BROKEN;
	for (int i = 21; !ahead && i < 60; i += 5)	/* more than there are bitstream buffers: none may get lost */
		A[i].flags |= FAKE_MORE;
	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && !expect(&d, 3, 60, A, n);
	if (ok && d.bad_out != 2)
		ok = say(&d, "%d buffers marked as damaged", d.bad_out) + 1;
	result(ok, "no header, damaged and hidden frames", &d);
	dec_close(&d);
}

static void t_unsupported(int keep)
{
	struct dec d;
	int n = make(A, 0, keep ? 60 : 20, 1280, 720), ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720);

	for (int i = 12; i < (keep ? n : 13); i++)
		A[i].flags |= keep ? FAKE_KEEP : FAKE_UNSUPPORTED;
	ok = ok && !stream(&d, OUT, 1);
	if (ok) {
		ok = play(&d, A, n, 1) && d.err;
		if (ok) {		/* and the same file handle works again */
			d.why[0] = d.err = 0;
			d.ngot = 0;
			d.min_id = 100;
			ok = !stream(&d, OUT, 0) && !cap_start(&d) && !stream(&d, OUT, 1);
			n = make(A, 100, 20, 1280, 720);
			ok = ok && !play(&d, A, n, 1) && !expect(&d, 100, 20, NULL, 0);
		} else {
			say(&d, "no error");
		}
	}
	result(ok, keep ? "firmware keeps all frames: an error, then works again" : "unsupported stream reports an error, then works again", &d);
	dec_close(&d);
}

static int hbits;

static void put(unsigned val, int num) { while (num--) { header[hbits / 8] |= ((val >> num) & 1) << (7 - hbits % 8); hbits++; } }
static void ue(unsigned val) { int n = 31 - __builtin_clz(val + 1); put(0, n); put(val + 1, n + 1); }
static void nal(int type) { hbits = (hbits + 7) / 8 * 8; put(0, 8); put(1, 24); put(0x60 | type, 8); }

/* the parts of the headers that the driver reads itself: 1280x720, of it 1270x700 from (4, 4) */
static void headers(int chroma, int groups, int slice)
{
	memset(header, 0, sizeof(header));
	hbits = 0;
	nal(7); put(100, 8); put(31, 24 - 8); ue(0); ue(chroma); ue(0); ue(0); put(0, 2);
	ue(0); ue(2); ue(1); put(0, 1); ue(79); ue(44); put(1, 1); put(1, 1); put(1, 1); ue(2); ue(3); ue(2); ue(8); put(1, 2);
	nal(8); ue(0); ue(0); put(0, 2); ue(groups); put(1, 1);
	nal(5); ue(0); ue(slice); put(1, 1);
}

static void t_headers(void)
{
	static const struct { int chroma, groups, slice; const char *what; } bad[] = {
		{ 0, 0, 7, "monochrome" }, { 2, 0, 7, "4:2:2" }, { 1, 1, 7, "slice groups" }, { 1, 0, 3, "SP slices" } };
	struct dec d;
	int n = make(A, 0, 20, 1280, 720), ok;	/* the coded size, as the firmware sees it */

	headers(1, 0, 7);
	ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1270, 700) && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && !expect(&d, 0, 20, NULL, 0);
	if (ok && (d.vx != 4 || d.vy != 4 || d.vw != 1270 || d.vh != 700)) {
		say(&d, "visible part %ux%u at %d,%d", d.vw, d.vh, d.vx, d.vy);
		ok = 0;
	}
	for (int i = 0; ok && i < 2; i++) {
		struct v4l2_selection s = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = i ? V4L2_SEL_TGT_CROP_BOUNDS : V4L2_SEL_TGT_COMPOSE_BOUNDS };

		ok = !ioctl(d.fd, VIDIOC_G_SELECTION, &s) && s.r.width == d.w && s.r.height == d.h;
		if (!ok)
			say(&d, "bounds %d: %ux%u", i, s.r.width, s.r.height);
	}
	for (unsigned i = 0; ok && i < 4; i++) {
		dec_close(&d);
		headers(bad[i].chroma, bad[i].groups, bad[i].slice);
		ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1270, 700) && !stream(&d, OUT, 1);
		if (ok && !(play(&d, A, n, 1) && d.err)) {
			d.why[0] = 0;
			say(&d, "%s: no error", bad[i].what);
			ok = 0;
		}
	}
	memset(header, 0, sizeof(header));
	result(ok, "H.264 headers: cropping offset, and errors for what the chip does not have", &d);
	dec_close(&d);
}

/* 1280x768, and of it only @c */
static void crop_headers(int hevc, const struct v4l2_rect *c)
{
	int l = c->left / 2, r = (1280 - c->left - c->width) / 2, t = c->top / 2, b = (768 - c->top - c->height) / 2;

	memset(header, 0, sizeof(header));
	hbits = 0;
	if (!hevc) {
		nal(7); put(100, 8); put(31, 24 - 8); ue(3); ue(1); ue(0); ue(0); put(0, 2);
		ue(0); ue(2); ue(1); put(0, 1); ue(79); ue(47); put(1, 1); put(1, 1); put(1, 1); ue(l); ue(r); ue(t); ue(b); put(1, 2);
		nal(8); ue(5); ue(3); put(0, 2); ue(0); put(1, 1);
		nal(5); ue(0); ue(7); ue(5); put(1, 1);
		return;
	}
	put(0, 8); put(1, 24); put(33 << 1, 8); put(1, 8);
	put(0, 4); put(1, 3); put(1, 1);
	for (int i = 0; i < 12; i++) put(0x11, 8);			/* profile, level */
	put(3, 2); put(0, 14); for (int i = 0; i < 12; i++) put(0x11, 8);	/* of the first temporal layer */
	ue(3); ue(1); ue(1280); ue(768); put(1, 1); ue(l); ue(r); ue(t); ue(b); put(1, 1);
	hbits = (hbits + 7) / 8 * 8; put(0, 8); put(1, 24); put(34 << 1, 8); put(1, 8); ue(5); ue(3); put(1, 1);
	hbits = (hbits + 7) / 8 * 8; put(0, 8); put(1, 24); put(19 << 1, 8); put(1, 8); put(2, 2); ue(5); put(1, 1);
}

/* Another visible part in buffers of the same size: the old frames, then an event, then the new ones. Also with a seek at that place. */
static void t_crop(int hevc)
{
	static const struct v4l2_rect r[4] = { { 0, 0, 1280, 720 }, { 0, 0, 1278, 718 }, { 0, 0, 1280, 768 }, { 6, 4, 1270, 764 } };
	struct dec d;
	int ok = 1;

	for (int i = 0; ok && i < 8; i++) {
		int seek = i / 4, n;

		crops[0] = r[i % 4]; crops[1] = r[(i + 1) % 4]; crop_from = 24;
		crop_headers(hevc, &crops[1]); memcpy(header2, header, sizeof(header));
		crop_headers(hevc, &crops[0]);
		n = make(A, 0, 48, crops[0].width, crops[0].height);
		for (int k = 0; k < n; k++)
			if (A[k].id >= 24) { A[k].w = crops[1].width; A[k].h = crops[1].height; }
		ok = !dec_open(&d, hevc ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264, 1280, 720) && !stream(&d, OUT, 1);
		if (seek) {
			d.min_id = 24;
			ok = ok && !play(&d, A, 15, 0) && !stream(&d, OUT, 0) && !stream(&d, OUT, 1) && !play(&d, A + 24, 24, 1) && !expect(&d, 24, 24, NULL, 0);
		} else {
			ok = ok && !play(&d, A, n, 1) && !expect(&d, 0, 48, NULL, 0);
		}
		if (ok && d.restarts != 2) { ok = 0; say(&d, "%d frame formats, not 2", d.restarts); }
		if (ok && i < 7)
			dec_close(&d);
	}
	crop_from = 0;
	memset(header, 0, sizeof(header));
	result(ok, hevc ? "HEVC: only the visible part changes" : "H.264: only the visible part changes", &d);
	dec_close(&d);
}

static void t_resume(void)	/* a new format in the old frame buffers: V4L2_DEC_CMD_START alone goes on */
{
	static const unsigned s[5][2] = { { 1920, 1080 }, { 1280, 720 }, { 640, 360 }, { 1920, 1080 }, { 176, 144 } };
	struct dec d;
	int n = 0, ok = !dec_open(&d, V4L2_PIX_FMT_VP9, 1920, 1080);

	for (int i = 0; i < 5; i++)
		n += make(A + n, i * 7, 7, s[i][0], s[i][1]);
	d.hold = d.resume = 1;
	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && !expect(&d, 0, 35, NULL, 0);
	if (ok && (d.restarts != 5 || d.resumes != 4))
		ok = say(&d, "%d formats, %d in the old buffers", d.restarts, d.resumes) + 1;
	result(ok, "new sizes in the old frame buffers", &d);
	dec_close(&d);
}

static void t_abort(void)	/* STREAMOFF of the frames ends a drain that waits for them */
{
	struct dec d;
	int n = make(A, 0, 40, 1280, 720), i = 0, r, ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720);

	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, 4, 0) && d.cap_on;
	d.paused = 1;
	for (double end = now() + 0.7; ok && now() < end;) {
		while (4 + i < n && !(r = feed(&d, &A[4 + i])))
			i++;
		ok = !step(&d, 20);
	}
	r = ok ? cmd(&d, V4L2_DEC_CMD_STOP) : 0;
	ok = ok && !r && cmd(&d, V4L2_DEC_CMD_STOP) == -EBUSY && !stream(&d, CAP, 0);
	if (ok && ((r = cmd(&d, V4L2_DEC_CMD_START)) || (r = cmd(&d, V4L2_DEC_CMD_STOP))))
		ok = say(&d, "command after the drain was stopped: %s", strerror(-r)) + 1;
	say(&d, "not as planned");
	if (ok) {
		d.why[0] = 0;
		d.paused = d.last = d.ngot = 0;
		d.min_id = 1000;
		n = make(A, 1000, 20, 1280, 720);
		ok = !stream(&d, OUT, 0) && !cap_start(&d) && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && !expect(&d, 1000, 20, NULL, 0);
	}
	result(ok, "a drain that is given up", &d);
	dec_close(&d);
}

static void t_five(void)
{
	struct dec d[5];
	int ok = 1;

	for (int i = 0; i < 5; i++) {
		ok &= !dec_open(&d[i], V4L2_PIX_FMT_H264, 640, 480);
		ok &= !stream(&d[i], OUT, 1) == (i < 4);
	}
	for (int i = 0; i < 5; i++)
		dec_close(&d[i]);
	say(&d[4], "not refused");
	result(ok, "a fifth video is refused, not mixed up", &d[4]);
}

static void t_export(void)	/* a frame handed to someone else outlives the video, and nobody writes to it */
{
	struct v4l2_exportbuffer e = { .type = CAP };
	struct dec d, d2;
	int n = make(A, 0, 12, 1280, 720), ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720), want;
	uint64_t *p = MAP_FAILED;
	size_t len = 0;

	d.hold = 2;
	ok = ok && !stream(&d, OUT, 1) && !play(&d, A, n, 1) && d.nheld;
	if (ok) {
		e.index = d.held[0];
		want = *(uint64_t *)d.cap[e.index].p;
		len = d.cap[e.index].len;
		ok = !ioctl(d.fd, VIDIOC_EXPBUF, &e) || say(&d, "EXPBUF: %s", strerror(errno)) == 0;
	}
	if (ok) {
		p = mmap(NULL, len, PROT_READ, MAP_SHARED, e.fd, 0);
		ok = p != MAP_FAILED && *p == (uint64_t)want;
		say(&d, "exported frame is not the frame");
	}
	dec_close(&d);
	if (ok) {
		n = make(A, 100, 30, 1280, 720);
		ok = !dec_open(&d2, V4L2_PIX_FMT_H264, 1280, 720) && !stream(&d2, OUT, 1) && !play(&d2, A, n, 1);
		dec_close(&d2);
		ok = ok && *p == (uint64_t)want;
		munmap(p, len);
		close(e.fd);
	}
	result(ok, "exported frame stays after the video is closed", &d);
}

static void *random_player(void *p)
{
	unsigned r = (unsigned)(uintptr_t)p * 7919 + 1;
	struct fake_au *a = malloc(sizeof(*a) * 200);
	double end = now() + 10;
	struct dec d;
	int rounds = 0, id = 0;
	char name[80];

	d.why[0] = 0;
	while (now() < end && !d.why[0]) {
		int ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720) && !stream(&d, OUT, 1);

		d.hold = rand_r(&r) % 4;
		for (int k = rand_r(&r) % 6; ok && k >= 0; k--) {
			int len = 1 + rand_r(&r) % 60, n = make(a, id, len, 320 << rand_r(&r) % 3, 240), all = rand_r(&r) % 2, first = id;

			id += len;
			d.min_id = first;
			d.ngot = 0;
			events(&d);
			if (!d.change)
				d.last = 0;
			ok = !play(&d, a, all ? n : 1 + rand_r(&r) % n, all);
			if (ok && all)
				ok = !expect(&d, first, len, NULL, 0) && !cmd(&d, V4L2_DEC_CMD_START);
			else if (ok)
				ok = !stream(&d, OUT, 0) && !stream(&d, OUT, 1);
			rounds++;
		}
		if (ok && rand_r(&r) % 2)	/* walk away in the middle */
			for (int i = 0, n = make(a, id, 30, 640, 480); ok && i < n && !feed(&d, &a[i]); i++)
				;
		dec_close(&d);
	}
	snprintf(name, sizeof(name), "random use, player %d, %d videos", (int)(uintptr_t)p, rounds);
	result(!d.why[0] && rounds > 3, name, &d);
	free(a);
	return NULL;
}

static void t_die(void)		/* the firmware hangs while two videos play */
{
	struct dec d, e;
	int n = make(A, 0, 30, 1280, 720), ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720) && !stream(&d, OUT, 1);
	int ok2 = !dec_open(&e, V4L2_PIX_FMT_H264, 1280, 720) && !stream(&e, OUT, 1) && !play(&e, A, 10, 0);
	double end;

	A[14].flags |= FAKE_DIE;
	ok = ok && play(&d, A, n, 1) && d.err;
	result(ok, "firmware hangs: error, not a stuck program", &d);
	for (end = now() + 5; ok2 && !e.err && now() < end;)
		step(&e, 100);
	say(&e, "no error");
	result(ok2 && e.err, "the other video hears of it too", &e);
	dec_close(&d);
	ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720) && stream(&d, OUT, 1);
	result(ok, "new videos are refused while an old one is open", &d);
	dec_close(&d);
	dec_close(&e);
}

int main(int c, char **v)
{
	int ahead = c > 1 && !strcmp(v[1], "ahead");
	pthread_t t[4];

	setvbuf(stdout, NULL, _IOLBF, 0);
	alarm(140);	/* a stuck system call */
	if (c > 1 && !strcmp(v[1], "die")) {
		t_die();
	} else if (c > 1 && !strcmp(v[1], "hold")) {	/* a paused video, while the tablet is asked to sleep */
		struct dec d;
		int n = make(A, 0, 30, 1280, 720);
		int ok = !dec_open(&d, V4L2_PIX_FMT_H264, 1280, 720) && !stream(&d, OUT, 1) && !play(&d, A, n / 2, 0);

		sleep(5);
		dec_close(&d);
		return !ok;
	} else if (c > 1 && !strcmp(v[1], "one")) {
		t_plain(c > 2 ? v[2] : "a video", V4L2_PIX_FMT_H264, 60, 0);
		return failed;
	} else if (c < 3 || strcmp(v[2], "random")) {
		t_formats();
		t_plain("300 frames", V4L2_PIX_FMT_H264, 300, 2);
		t_plain("one frame", V4L2_PIX_FMT_HEVC, 1, 0);
		t_early();
		t_sizes();
		t_paused();
		t_seek(0);
		t_seek(1);
		t_stop();
		t_damaged(ahead);
		t_unsupported(0);
		if (!ahead)
			t_unsupported(1);
		t_headers();
		t_crop(0);
		t_crop(1);
		t_resume();
		t_abort();
		t_export();
		t_five();
	} else {
		for (int i = 0; i < 4; i++)
			pthread_create(&t[i], NULL, random_player, (void *)(uintptr_t)(i + 1));
		for (int i = 0; i < 4; i++)
			pthread_join(t[i], NULL);
	}
	printf("v4l2-test: finished, %d passed, %d failed\n", passed, failed);
	return failed;
}
