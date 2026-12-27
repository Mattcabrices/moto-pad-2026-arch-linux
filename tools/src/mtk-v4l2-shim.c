// SPDX-License-Identifier: MIT
// Moto Pad (archpad): LD_PRELOAD shim that makes the MediaTek V4L2 video decoder (mtk-vcodec-dec, VCP firmware)
// usable by standard stateful-decoder clients (FFmpeg *_v4l2m2m, so mpv --hwdec=v4l2m2m-copy).
//
// The vendor driver differs from what clients expect in these ways:
//  1. Bitstream (OUTPUT queue) buffers must be dma-bufs: with MMAP buffers the driver has no kernel mapping and the
//     worker drops every job ("src_addr is NULL").
//  2. Decoded frames come out only as 'M21S' (8-bit, luma in 16x32 tiles, interleaved chroma in 16x16 tiles, planes
//     back to back).
//  3. HEVC is called 'H265' instead of V4L2_PIX_FMT_HEVC.
//  4. Frames come back out of display order, and timestamps keep only their low 32 bits (microseconds).
// So the shim turns the client's MMAP queues into DMABUF queues backed by (cached) dma-heap buffers. OUTPUT buffers
// are mapped straight into the client. CAPTURE buffers are reported as NV12; the client's mmap gets a private
// linear copy that is filled (untiled) from the hardware buffer when the client dequeues it.
// Frames are handed out in timestamp order with the full timestamps restored. Everything else (events, drain, poll)
// goes straight to the driver. Other devices are untouched.
// On the mainline kernel the decoder is our own driver, pad-vdec (mainline/video-decode/vdec) or its successor
// mtk-vcp-vdec, which behaves the same: of the list above only
// 2 and the frame order in 4 apply there. Its MMAP bitstream queue is left alone, and frames stay in its own MMAP
// buffers instead of dma-heap ones.
// Build: gcc -O2 -shared -fPIC -o libmtk-v4l2-shim.so mtk-v4l2-shim.c -ldl -lpthread
// Use:   LD_PRELOAD=/usr/local/lib/libmtk-v4l2-shim.so mpv --hwdec=v4l2m2m-copy video.mp4
// Env:   MTK_V4L2_SHIM_DEBUG=1 logs to stderr; MTK_V4L2_SHIM_HEAP picks the dma-heap (default /dev/dma_heap/system).
//        MTK_V4L2_SHIM_FORMAT=i420 reports frames as planar YUV420 (I420) instead of NV12 (Firefox needs planar).
//        MTK_V4L2_SHIM_THREADS=n untiles each frame on n threads (default 2; 1 with pad-vdec, where 2 are slower).
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define FMT_M21S v4l2_fourcc('M', '2', '1', 'S')
#define FMT_H265 v4l2_fourcc('H', '2', '6', '5')
#define MAXBUF 32
#define MAXCTX 16   /* decoder instances per process (Firefox reopens one on every seek) */
/* Fake mmap offsets handed to the client (vb2's own are 0.. for OUTPUT and 1<<30.. for CAPTURE). */
#define OFF_BASE(q) ((q) ? 0x20000000UL : 0x10000000UL)
#define OFF_STEP 0x00800000UL

static int (*real_ioctl)(int, unsigned long, ...);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static int (*real_munmap)(void *, size_t);
static int (*real_close)(int);
static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static int dbg = -1;
static dev_t dec_rdev;
static int dec_rdev_known;
static int pad;   /* the decoder is pad-vdec or mtk-vcp-vdec (mainline), not mtk-vcodec-dec */

/* q = 0: OUTPUT (bitstream), q = 1: CAPTURE (frames). */
/* client: the client's view of the buffer (MMAP queues: a mapping we fill; DMABUF CAPTURE queues: its own dma-buf,
 * cfd/cnum/cmap/clen/cino, mapped on first use and kept while the client keeps queueing the same dma-buf). */
struct sbuf { int dfd; size_t size; void *map; void *client; int cfd, cnum; void *cmap; size_t clen; ino_t cino;
              void *gbo; int exported; };
struct squeue { int n; int faked; int client_dmabuf; struct sbuf b[MAXBUF]; };
/* Decoded frames the driver returned early, waiting to be handed out in timestamp order. */
struct pend { struct v4l2_buffer b; struct v4l2_plane p[VIDEO_MAX_PLANES]; };
struct ctx {
	int fd;
	struct squeue q[2];
	uint32_t cap_w, cap_h; int cap_tiled;
	int npend, last_seen;
	int cap_in_drv, cap_min;     /* CAPTURE buffers queued in the driver; driver's minimum (DPB) */
	long long out_ts; int have_out_ts;   /* timestamp of the last bitstream buffer queued (see unwrap_ts) */
	struct pend pend[MAXBUF];
};
static struct ctx ctxs[MAXCTX] = { [0 ... MAXCTX - 1] = { .fd = -1 } };

static void logf_(const char *fmt, ...)
{
	if (dbg < 0) dbg = getenv("MTK_V4L2_SHIM_DEBUG") != NULL;
	if (!dbg) return;
	va_list ap; va_start(ap, fmt);
	fputs("[mtk-v4l2-shim] ", stderr); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
	va_end(ap);
}

static void init(void)
{
	if (real_ioctl) return;
	real_ioctl = dlsym(RTLD_NEXT, "ioctl");
	real_mmap = dlsym(RTLD_NEXT, "mmap");
	real_munmap = dlsym(RTLD_NEXT, "munmap");
	real_close = dlsym(RTLD_NEXT, "close");
}

static void find_decoder(void)
{
	if (dec_rdev_known) return;
	dec_rdev_known = 1;
	DIR *d = opendir("/sys/class/video4linux");
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		char p[300], name[64] = "", dev[32] = "";
		snprintf(p, sizeof p, "/sys/class/video4linux/%s/name", e->d_name);
		FILE *f = fopen(p, "re");
		if (!f) continue;
		if (!fgets(name, sizeof name, f)) name[0] = 0;
		fclose(f);
		int is_pad = !strncmp(name, "pad-vdec", 8) || !strncmp(name, "mtk-vcp-vdec", 12);
		if (!is_pad && strncmp(name, "mtk-vcodec-dec", 14)) continue;
		pad = is_pad;
		snprintf(p, sizeof p, "/sys/class/video4linux/%s/dev", e->d_name);
		f = fopen(p, "re");
		if (!f) continue;
		unsigned ma, mi;
		if (fgets(dev, sizeof dev, f) && sscanf(dev, "%u:%u", &ma, &mi) == 2) dec_rdev = makedev(ma, mi);
		fclose(f);
		logf_("decoder is /dev/%s (%u:%u)", e->d_name, major(dec_rdev), minor(dec_rdev));
		break;
	}
	closedir(d);
}

static struct ctx *get_ctx(int fd, int create)
{
	if (fd < 0) return NULL;
	for (int i = 0; i < MAXCTX; i++) if (ctxs[i].fd == fd) return &ctxs[i];
	if (!create) return NULL;
	find_decoder();
	struct stat st;
	if (!dec_rdev || fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != dec_rdev) return NULL;
	for (int i = 0; i < MAXCTX; i++)
		if (ctxs[i].fd < 0) {
			memset(&ctxs[i], 0, sizeof ctxs[i]);
			ctxs[i].fd = fd;
			logf_("tracking fd %d", fd);
			return &ctxs[i];
		}
	fprintf(stderr, "mtk-v4l2-shim: more than %d decoder instances open; fd %d not handled\n", MAXCTX, fd);
	return NULL;
}

static int qidx(uint32_t t)
{
	if (t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || t == V4L2_BUF_TYPE_VIDEO_OUTPUT) return 0;
	if (t == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE || t == V4L2_BUF_TYPE_VIDEO_CAPTURE) return 1;
	return -1;
}
static int mplane(uint32_t t) { return t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE || t == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; }

static void free_queue(struct squeue *q)
{
	for (int i = 0; i < q->n; i++) {
		struct sbuf *b = &q->b[i];
		if (b->client && b->client != b->map && b->client != b->cmap) real_munmap(b->client, b->size);
		if (b->cmap) real_munmap(b->cmap, b->clen);
		if (b->cfd > 0) real_close(b->cfd);
		if (b->gbo) {
			static void (*bo_destroy)(void *);
			if (!bo_destroy) bo_destroy = dlsym(RTLD_DEFAULT, "gbm_bo_destroy");
			if (bo_destroy) bo_destroy(b->gbo);
		}
		if (b->map) real_munmap(b->map, b->size);
		if (b->dfd >= 0) real_close(b->dfd);
	}
	memset(q, 0, sizeof *q);
}

/* ---- formats ---- */
/* Untiled frames go to the client as NV12, or as I420 (planar) with MTK_V4L2_SHIM_FORMAT=i420. */
static uint32_t client_yuv(void)
{
	static uint32_t pf;
	if (!pf) { const char *s = getenv("MTK_V4L2_SHIM_FORMAT"); pf = s && !strcasecmp(s, "i420") ? V4L2_PIX_FMT_YUV420 : V4L2_PIX_FMT_NV12; }
	return pf;
}
static uint32_t pf_to_client(uint32_t pf) { return pf == FMT_M21S ? client_yuv() : pf == FMT_H265 ? V4L2_PIX_FMT_HEVC : pf; }
static uint32_t pf_to_driver(int q, uint32_t pf)
{
	if (q == 1 && pf == client_yuv()) return FMT_M21S;
	if (q == 0 && pf == V4L2_PIX_FMT_HEVC && !pad) return FMT_H265;
	return pf;
}

static void fmt_from_driver(struct ctx *c, struct v4l2_format *f)
{
	if (!mplane(f->type)) return;
	uint32_t pf = f->fmt.pix_mp.pixelformat;
	if (qidx(f->type) == 1) {
		c->cap_tiled = pf == FMT_M21S;
		c->cap_w = f->fmt.pix_mp.plane_fmt[0].bytesperline ? f->fmt.pix_mp.plane_fmt[0].bytesperline : f->fmt.pix_mp.width;
		c->cap_h = f->fmt.pix_mp.height;
	}
	f->fmt.pix_mp.pixelformat = pf_to_client(pf);
}

static void fmt_to_driver(struct v4l2_format *f)
{
	if (mplane(f->type)) f->fmt.pix_mp.pixelformat = pf_to_driver(qidx(f->type), f->fmt.pix_mp.pixelformat);
}

/* ---- untiling ---- */
/* Tile rows [ty0, ty1) of a plane in 16-byte-wide tiles of th rows. */
/* ds: destination row stride (w for packed output). */
static void detile_rows(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t th, uint32_t ty0, uint32_t ty1, uint32_t ds)
{
	uint32_t tiles_x = w / 16;
	size_t tile = 16 * th;
	for (uint32_t ty = ty0; ty < ty1; ty++) {
		const uint8_t *trow = src + (size_t)ty * tiles_x * tile;
		uint8_t *drow = dst + (size_t)ty * th * ds;
		for (uint32_t tx = 0; tx < tiles_x; tx++) {
			const uint8_t *t = trow + tx * tile;          /* read each tile sequentially */
			uint8_t *d = drow + tx * 16;
#ifdef __aarch64__
			/* 64 bytes at a time: pad-vdec's buffers are not in the CPU's caches, small reads there are slow */
			for (uint32_t r = 0; r < th; r += 4) {
				uint8x16x4_t v = vld1q_u8_x4(t + r * 16);
				vst1q_u8(d + (size_t)r * ds, v.val[0]);
				vst1q_u8(d + (size_t)(r + 1) * ds, v.val[1]);
				vst1q_u8(d + (size_t)(r + 2) * ds, v.val[2]);
				vst1q_u8(d + (size_t)(r + 3) * ds, v.val[3]);
			}
#else
			for (uint32_t r = 0; r < th; r++) memcpy(d + (size_t)r * ds, t + r * 16, 16);
#endif
		}
	}
}

/* Interleaved chroma tile rows written as VU (NV21): Android's allocator has no NV12 buffers, only NV21. */
static void detile_vu_rows(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t ty0, uint32_t ty1, uint32_t ds)
{
	uint32_t tiles_x = w / 16;
	for (uint32_t ty = ty0; ty < ty1; ty++) {
		const uint8_t *trow = src + (size_t)ty * tiles_x * 256;
		for (uint32_t tx = 0; tx < tiles_x; tx++) {
			const uint8_t *t = trow + tx * 256;
			for (uint32_t r = 0; r < 16; r++) {
				const uint8_t *sp = t + r * 16;
				uint8_t *d = dst + (size_t)(ty * 16 + r) * ds + tx * 16;
#ifdef __aarch64__
				uint8x8x2_t v = vld2_u8(sp);
				uint8x8x2_t sw = { { v.val[1], v.val[0] } };
				vst2_u8(d, sw);
#else
				for (int i = 0; i < 8; i++) { d[2 * i] = sp[2 * i + 1]; d[2 * i + 1] = sp[2 * i]; }
#endif
			}
		}
	}
}

/* Tile rows [ty0, ty1) of interleaved UV in 16x16 tiles, split into separate U and V planes (w/2 wide each). */
static void detile_uv_split_rows(const uint8_t *src, uint8_t *du, uint8_t *dv, uint32_t w, uint32_t ty0, uint32_t ty1)
{
	uint32_t tiles_x = w / 16, cw = w / 2;
	for (uint32_t ty = ty0; ty < ty1; ty++) {
		const uint8_t *trow = src + (size_t)ty * tiles_x * 256;
		for (uint32_t tx = 0; tx < tiles_x; tx++) {
			const uint8_t *t = trow + tx * 256;
			for (uint32_t r = 0; r < 16; r++) {
				size_t o = (size_t)(ty * 16 + r) * cw + tx * 8;
				const uint8_t *s = t + r * 16;
#ifdef __aarch64__
				uint8x8x2_t v = vld2_u8(s);
				vst1_u8(du + o, v.val[0]);
				vst1_u8(dv + o, v.val[1]);
#else
				for (int i = 0; i < 8; i++) { du[o + i] = s[2 * i]; dv[o + i] = s[2 * i + 1]; }
#endif
			}
		}
	}
}

/* One frame's untiling, split by tile rows across threads (luma tiles are 32 rows, chroma 16 rows of half
 * height, so both planes have h/32 tile rows). */
/* Destination layout: luma rows `ds` bytes apart, chroma at `uvoff` (packed: ds = w, uvoff = w * h). */
struct dlayout { uint32_t ds, uvoff; int nv21; };
struct untile_job { const uint8_t *src; uint8_t *dst; uint32_t w, h; int i420; struct dlayout l; uint32_t r0, r1; };

static void *untile_part(void *arg)
{
	const struct untile_job *j = arg;
	size_t ys = (size_t)j->w * j->h;
	detile_rows(j->src, j->dst, j->w, 32, j->r0, j->r1, j->l.ds);
	if (j->i420)
		detile_uv_split_rows(j->src + ys, j->dst + ys, j->dst + ys + ys / 4, j->w, j->r0, j->r1);
	else if (j->l.nv21)
		detile_vu_rows(j->src + ys, j->dst + j->l.uvoff, j->w, j->r0, j->r1, j->l.ds);
	else
		detile_rows(j->src + ys, j->dst + j->l.uvoff, j->w, 16, j->r0, j->r1, j->l.ds);
	return NULL;
}

static int untile_threads(void)
{
	static int n;
	if (!n) { const char *s = getenv("MTK_V4L2_SHIM_THREADS"); n = s ? atoi(s) : pad ? 1 : 2; if (n < 1) n = 1; if (n > 8) n = 8; }
	return n;
}

static void untile_frame(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, int i420, const struct dlayout *l)
{
	uint32_t rows = h / 32;
	int n = untile_threads();
	if ((uint32_t)n > rows) n = rows ? rows : 1;
	struct untile_job jobs[8];
	pthread_t th[8];
	int started[8] = {0};
	for (int i = 0; i < n; i++)
		jobs[i] = (struct untile_job){ src, dst, w, h, i420, *l, rows * i / n, rows * (i + 1) / n };
	for (int i = 1; i < n; i++) started[i] = !pthread_create(&th[i], NULL, untile_part, &jobs[i]);
	untile_part(&jobs[0]);
	for (int i = 1; i < n; i++) {
		if (started[i]) pthread_join(th[i], NULL);
		else untile_part(&jobs[i]);
	}
}

/* Layout of a GBM buffer from the archpad GBM library (Android allocator: may be padded, and NV21). */
static void dmabuf_layout(int fd, uint32_t w, uint32_t h, struct dlayout *l)
{
	static int (*q)(int, uint32_t *, uint32_t *, int *);
	static int looked;
	if (!looked) { q = dlsym(RTLD_DEFAULT, "archpad_gbm_dmabuf_layout"); looked = 1; }
	*l = (struct dlayout){ w, w * h, 0 };
	if (q && q(fd, &l->ds, &l->uvoff, &l->nv21) != 0) *l = (struct dlayout){ w, w * h, 0 };
}

static void deliver_frame(struct ctx *c, struct sbuf *b, size_t used)
{
	int dma = c->q[1].client_dmabuf || b->exported;
	if (dma) {   /* a dma-buf the client sees (its own, or one we exported): map it once, write the frame into it */
		if (!b->cmap && b->cfd > 0) {
			off_t len = lseek(b->cfd, 0, SEEK_END);
			void *p = len > 0 ? real_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, b->cfd, 0) : MAP_FAILED;
			if (p == MAP_FAILED) { logf_("cannot map the client's dma-buf: %s", strerror(errno)); return; }
			b->cmap = p; b->clen = len;
		}
		if (!b->cmap || b->clen < b->size / 2) return;
		b->client = b->cmap;
		struct dma_buf_sync cs = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
		real_ioctl(b->cfd, DMA_BUF_IOCTL_SYNC, &cs);
	}
	if (!b->client || b->client == b->map) return;
	size_t cap = dma ? b->clen : b->size;
	struct dma_buf_sync sy = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
	real_ioctl(b->dfd, DMA_BUF_IOCTL_SYNC, &sy);
	uint32_t w = c->cap_w, h = c->cap_h;
	size_t ys = (size_t)w * h;
	struct dlayout l = { w, w * h, 0 };
	if (dma) dmabuf_layout(b->cfd, w, h, &l);
	if (c->cap_tiled && !(w % 16) && !(h % 32) && ys + ys / 2 <= b->size &&
	    (size_t)l.uvoff + (size_t)l.ds * h / 2 <= cap && l.ds >= w) {
		untile_frame(b->map, b->client, w, h, client_yuv() == V4L2_PIX_FMT_YUV420, &l);
	} else {
		size_t n = used && used <= b->size ? used : b->size;
		memcpy(b->client, b->map, n < cap ? n : cap);
	}
	sy.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	real_ioctl(b->dfd, DMA_BUF_IOCTL_SYNC, &sy);
	if (dma) {
		struct dma_buf_sync cs = { DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
		real_ioctl(b->cfd, DMA_BUF_IOCTL_SYNC, &cs);
	}
}

/* DMABUF CAPTURE queue: remember which client dma-buf goes with buffer `i` (re-mapped only if it changed). */
static void set_client_dmabuf(struct sbuf *b, int fd)
{
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) return;
	if (b->cfd > 0 && b->cino == st.st_ino) { b->cnum = fd; return; }
	if (b->cmap) real_munmap(b->cmap, b->clen);
	if (b->cfd > 0) real_close(b->cfd);
	b->cmap = NULL; b->clen = 0; b->client = NULL;
	b->cfd = fcntl(fd, F_DUPFD_CLOEXEC, 1);
	b->cnum = fd;
	b->cino = st.st_ino;
}

/* ---- buffers ---- */
/* The decoder node is looked up and the dma-heap opened once, when the library loads: in Firefox that is before
 * the media (RDD) process locks itself into its sandbox, which refuses /sys/class/video4linux and /dev/dma_heap. */
static int heap_fd = -1;
static void __attribute__((constructor)) preload_setup(void)
{
	init();
	pthread_mutex_lock(&lock);
	find_decoder();
	pthread_mutex_unlock(&lock);
	if (!dec_rdev || pad) return;   /* no MediaTek decoder here, or one with its own buffers: no heap needed */
	const char *h = getenv("MTK_V4L2_SHIM_HEAP");
	heap_fd = open(h ? h : "/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
}
static int heap_open(void)
{
	if (heap_fd >= 0) return heap_fd;
	const char *h = getenv("MTK_V4L2_SHIM_HEAP");
	return open(h ? h : "/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
}
static void heap_done(int h) { if (h != heap_fd) real_close(h); }

static size_t plane_size(int fd, uint32_t type)
{
	struct v4l2_format f = { .type = type };
	size_t sz = 0;
	if (real_ioctl(fd, VIDIOC_G_FMT, &f) == 0) {
		if (mplane(type)) for (unsigned i = 0; i < f.fmt.pix_mp.num_planes && i < VIDEO_MAX_PLANES; i++) sz += f.fmt.pix_mp.plane_fmt[i].sizeimage;
		else sz = f.fmt.pix.sizeimage;
	}
	return sz;
}

/* MTK_V4L2_SHIM_CPUS=6-7: keep the program on these cores while frames are decoded in hardware. Its threads then do
 * short bursts only, for which the kernel picks too low a clock on the small cores (1080p60 dropped half its frames). */
static int self_pin;
static void pin_self(void)
{
	static __thread int done;
	unsigned a, z;
	const char *s;
	cpu_set_t set;
	if (done == self_pin) return;
	done = self_pin;
	if (!(s = getenv("MTK_V4L2_SHIM_CPUS")) || sscanf(s, "%u-%u", &a, &z) != 2 || a > z || z >= CPU_SETSIZE) return;
	if (!self_pin) { a = 0; z = sysconf(_SC_NPROCESSORS_CONF) - 1; }
	CPU_ZERO(&set);
	for (unsigned i = a; i <= z; i++) CPU_SET(i, &set);
	int e = errno;
	if (sched_setaffinity(0, sizeof set, &set)) logf_("cannot choose cores: %s", strerror(errno));
	else logf_("thread on cores %u-%u", a, z);
	errno = e;
}

static void pin_threads(int on)
{
	static int pinned;
	unsigned a, z;
	const char *s = getenv("MTK_V4L2_SHIM_CPUS");
	cpu_set_t set;
	DIR *d;
	struct dirent *e;
	if (!s || sscanf(s, "%u-%u", &a, &z) != 2 || a > z || z >= CPU_SETSIZE || pinned == on) return;
	CPU_ZERO(&set);
	if (!on) { a = 0; z = sysconf(_SC_NPROCESSORS_CONF) - 1; }
	for (unsigned i = a; i <= z; i++) CPU_SET(i, &set);
	if (!(d = opendir("/proc/self/task"))) {
		/* Firefox's sandbox: no list of threads, but the one that decodes comes by here for every frame (dqbuf) */
		self_pin = on;
		pinned = on;
		return;
	}
	while ((e = readdir(d))) if (e->d_name[0] != '.') sched_setaffinity(atoi(e->d_name), sizeof set, &set);
	closedir(d);
	pinned = on;
}

/* pad-vdec: the frames stay in the driver's MMAP buffers; map them here, the client gets untiled copies. */
static int pad_reqbufs(struct ctx *c, int fd, struct v4l2_requestbuffers *rb)
{
	struct squeue *q = &c->q[1];
	if (rb->memory != V4L2_MEMORY_MMAP || !mplane(rb->type)) { errno = EINVAL; return -1; }
	free_queue(q);   /* first: the driver's frame memory is only free again once it is unmapped */
	if (rb->count > MAXBUF) rb->count = MAXBUF;
	int ret = real_ioctl(fd, VIDIOC_REQBUFS, rb);
	if (ret || !rb->count) return ret;
	for (unsigned i = 0; i < rb->count; i++) {
		struct v4l2_plane p[VIDEO_MAX_PLANES] = { 0 };
		struct v4l2_buffer b = { .type = rb->type, .memory = V4L2_MEMORY_MMAP, .index = i, .m.planes = p, .length = VIDEO_MAX_PLANES };
		void *m = real_ioctl(fd, VIDIOC_QUERYBUF, &b) ? MAP_FAILED
			: real_mmap(NULL, p[0].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, p[0].m.mem_offset);
		if (m == MAP_FAILED) {
			struct v4l2_requestbuffers none = { .type = rb->type, .memory = V4L2_MEMORY_MMAP };
			logf_("cannot map frame buffer %u: %s", i, strerror(errno));
			free_queue(q);
			real_ioctl(fd, VIDIOC_REQBUFS, &none);
			errno = ENOMEM;
			return -1;
		}
		q->b[i].dfd = -1; q->b[i].size = p[0].length; q->b[i].map = m;
		q->n = i + 1;
	}
	q->faked = 1;
	struct v4l2_control ctl = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE };
	c->cap_min = real_ioctl(fd, VIDIOC_G_CTRL, &ctl) == 0 ? ctl.value : 0;
	pin_threads(1);
	logf_("CAPTURE: %u buffers of %zu bytes, driver keeps %d", rb->count, q->b[0].size, c->cap_min);
	return 0;
}

static int do_reqbufs(struct ctx *c, int fd, struct v4l2_requestbuffers *rb)
{
	if (pad) return qidx(rb->type) == 1 ? pad_reqbufs(c, fd, rb) : real_ioctl(fd, VIDIOC_REQBUFS, rb);
	int qi = qidx(rb->type);
	struct squeue *q = &c->q[qi];
	/* MMAP queues, and DMABUF CAPTURE queues (the client's dma-bufs get untiled frames written into them). */
	int cdma = qi == 1 && rb->memory == V4L2_MEMORY_DMABUF;
	if ((rb->memory != V4L2_MEMORY_MMAP && !cdma) || !mplane(rb->type)) { free_queue(q); return real_ioctl(fd, VIDIOC_REQBUFS, rb); }
	struct v4l2_requestbuffers r = *rb;
	r.memory = V4L2_MEMORY_DMABUF;
	if (r.count > MAXBUF) r.count = MAXBUF;
	int ret = real_ioctl(fd, VIDIOC_REQBUFS, &r);
	if (ret) return ret;
	free_queue(q);
	q->client_dmabuf = cdma;
	rb->count = r.count;
	rb->capabilities = r.capabilities | V4L2_BUF_CAP_SUPPORTS_MMAP;
	if (!r.count) return 0;
	size_t sz = plane_size(fd, rb->type);
	if (qi == 0 && sz < (1 << 20)) sz = 1 << 20;
	sz = (sz + 4095) & ~4095UL;
	int h = heap_open();
	if (h < 0) { logf_("cannot open dma-heap: %s", strerror(errno)); errno = ENOMEM; return -1; }
	for (unsigned i = 0; i < r.count; i++) {
		struct dma_heap_allocation_data a = { .len = sz, .fd_flags = O_RDWR | O_CLOEXEC };
		if (real_ioctl(h, DMA_HEAP_IOCTL_ALLOC, &a)) { logf_("heap alloc: %s", strerror(errno)); heap_done(h); errno = ENOMEM; return -1; }
		q->b[i].dfd = a.fd; q->b[i].size = sz;
		q->b[i].map = real_mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, a.fd, 0);
		q->n = i + 1;
		if (q->b[i].map == MAP_FAILED) { q->b[i].map = NULL; heap_done(h); errno = ENOMEM; return -1; }
	}
	heap_done(h);
	q->faked = 1;
	if (qi == 1) {
		struct v4l2_control ctl = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE };
		c->cap_min = real_ioctl(fd, VIDIOC_G_CTRL, &ctl) == 0 ? ctl.value : 0;
	}
	logf_("%s: %u dma-heap buffers of %zu bytes%s", qi ? "CAPTURE" : "OUTPUT", r.count, sz,
	      cdma ? " (client dma-bufs)" : "");
	return 0;
}

/* Rewrite a DMABUF v4l2_buffer (as the driver sees it) back to the client's MMAP view. */
static void to_client(struct ctx *c, struct v4l2_buffer *b)
{
	struct squeue *q = &c->q[qidx(b->type)];
	if (q->client_dmabuf) {
		b->memory = V4L2_MEMORY_DMABUF;
		if (b->index >= (unsigned)q->n || !b->m.planes || b->length < 1) return;
		struct sbuf *s = &q->b[b->index];
		b->m.planes[0].m.fd = s->cnum;
		b->m.planes[0].length = s->clen ? s->clen : s->size;
		return;
	}
	b->memory = V4L2_MEMORY_MMAP;
	if (b->index >= (unsigned)q->n || !b->m.planes || b->length < 1) return;
	b->m.planes[0].length = q->b[b->index].size;
	b->m.planes[0].m.mem_offset = OFF_BASE(qidx(b->type)) + b->index * OFF_STEP;
}

static int to_driver(struct ctx *c, struct v4l2_buffer *b)
{
	struct squeue *q = &c->q[qidx(b->type)];
	if (b->index >= (unsigned)q->n || !b->m.planes || b->length < 1) { errno = EINVAL; return -1; }
	if (pad) { b->memory = V4L2_MEMORY_MMAP; return 0; }
	if (q->client_dmabuf) set_client_dmabuf(&q->b[b->index], b->m.planes[0].m.fd);
	b->memory = V4L2_MEMORY_DMABUF;
	for (uint32_t i = 1; i < b->length; i++) b->m.planes[i].m.fd = q->b[b->index].dfd;   /* driver: one plane */
	b->m.planes[0].m.fd = q->b[b->index].dfd;
	b->m.planes[0].length = q->b[b->index].size;
	return 0;
}

/* The driver finishes frames out of display order (seen with plain H.264: 0.20 s before 0.17 s and 0.13 s), but each
 * frame keeps its own timestamp. Collect what the driver has, and hand out the earliest once more than `depth` are
 * waiting (or the stream is draining). Empty, non-final buffers pass straight through. */
static int reorder_depth(void)
{
	static int d = -1;
	if (d < 0) { const char *s = getenv("MTK_V4L2_SHIM_REORDER"); d = s ? atoi(s) : 6; if (d < 0) d = 0; }
	return d;
}

/* A frame can go out now: enough are waiting, the stream is draining, or the decoder would run out of buffers. */
static int releasable(const struct ctx *c)
{
	if (!c->npend) return 0;
	if (c->last_seen || c->npend > reorder_depth()) return 1;
	if (c->q[1].n && c->npend >= c->q[1].n - 2) return 1;
	/* The client holds the rest (e.g. mpv's decode-ahead queue): with no spare buffer the driver cannot finish another
	 * frame, so waiting for one would deadlock. */
	return c->cap_min && c->cap_in_drv <= c->cap_min + 1;
}

static long long ts_us(const struct v4l2_buffer *b) { return (long long)b->timestamp.tv_sec * 1000000 + b->timestamp.tv_usec; }

/* The driver keeps only the low 32 bits of the microsecond timestamp (-0.1 s comes back as 4294.87 s, and anything
 * past 71.6 minutes wraps too). Put the high bits back: the value with the same low 32 bits that is closest to the
 * last timestamp queued on the bitstream side. */
static void unwrap_ts(const struct ctx *c, struct v4l2_buffer *b)
{
	if (!c->have_out_ts) return;
	const long long W = 1LL << 32;
	long long t = ts_us(b), lo = (long long)(uint32_t)t;
	long long base = c->out_ts - (long long)(uint32_t)c->out_ts;   /* out_ts with its low 32 bits cleared */
	long long best = base + lo;
	if (llabs(best - W - c->out_ts) < llabs(best - c->out_ts)) best -= W;
	else if (llabs(best + W - c->out_ts) < llabs(best - c->out_ts)) best += W;
	if (best == t) return;
	long long s = best / 1000000, u = best % 1000000;
	if (u < 0) { u += 1000000; s--; }
	b->timestamp.tv_sec = s;
	b->timestamp.tv_usec = u;
}

static int cap_dqbuf(struct ctx *c, int fd, struct v4l2_buffer *ub)
{
	struct squeue *q = &c->q[1];
	int err = EAGAIN;
	while (!c->last_seen && c->npend < MAXBUF) {
		struct pend *p = &c->pend[c->npend];
		memset(p, 0, sizeof *p);
		p->b.type = ub->type; p->b.memory = pad ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF;
		p->b.m.planes = p->p; p->b.length = ub->length > VIDEO_MAX_PLANES ? VIDEO_MAX_PLANES : ub->length;
		if (real_ioctl(fd, VIDIOC_DQBUF, &p->b)) { err = errno; break; }
		if (c->cap_in_drv > 0) c->cap_in_drv--;
		if (p->b.flags & V4L2_BUF_FLAG_LAST) c->last_seen = 1;
		c->npend++;
	}
	if (!c->npend) { errno = err; return -1; }
	int pick = -1;
	for (int i = 0; i < c->npend; i++)          /* empty, non-final buffers (errors, no picture) go out at once */
		if (!c->pend[i].p[0].bytesused && !(c->pend[i].b.flags & V4L2_BUF_FLAG_LAST)) { pick = i; break; }
	if (pick < 0) {
		if (!releasable(c)) { errno = EAGAIN; return -1; }
		for (int i = 0; i < c->npend; i++) {
			const struct pend *p = &c->pend[i];
			int empty_last = !p->p[0].bytesused && (p->b.flags & V4L2_BUF_FLAG_LAST);
			if (empty_last && c->npend > 1) continue;  /* the empty end-of-stream buffer goes last */
			/* modulo 2^32 us: the driver wraps negative timestamps (e.g. -0.1 s comes back as 4294.87 s) */
			if (pick < 0 || (int32_t)((uint32_t)ts_us(&p->b) - (uint32_t)ts_us(&c->pend[pick].b)) < 0) pick = i;
		}
	}
	struct pend sel = c->pend[pick];
	memmove(&c->pend[pick], &c->pend[pick + 1], (c->npend - pick - 1) * sizeof sel);
	c->npend--;
	/* LAST belongs on whatever goes out last. */
	int had_last = sel.b.flags & V4L2_BUF_FLAG_LAST;
	sel.b.flags &= ~V4L2_BUF_FLAG_LAST;
	if (c->last_seen && !c->npend) { sel.b.flags |= V4L2_BUF_FLAG_LAST; c->last_seen = 0; }
	else if (had_last) { /* moved to a later buffer */ }
	if (sel.p[0].bytesused && sel.b.index < (unsigned)q->n) {
		/* Not under the lock: syncing a dma-buf the GPU still reads waits for the GPU, and Mali's own threads call our
		 * close()/munmap() wrappers (which take the lock) to finish that work. Holding it here deadlocked Chromium. */
		pthread_mutex_unlock(&lock);
		deliver_frame(c, &q->b[sel.b.index], sel.p[0].bytesused);
		pthread_mutex_lock(&lock);
	}
	struct v4l2_plane *up = ub->m.planes;
	uint32_t ulen = ub->length;
	*ub = sel.b;
	ub->m.planes = up;
	ub->length = ulen;
	if (up) memcpy(up, sel.p, (ulen < sel.b.length ? ulen : sel.b.length) * sizeof *up);
	unwrap_ts(c, ub);
	logf_("DQ cap idx %u ts %lld flags %#x (%d waiting)", ub->index, ts_us(ub), ub->flags, c->npend);
	to_client(c, ub);
	return 0;
}

/* VIDIOC_EXPBUF on an MMAP CAPTURE buffer (Chromium wraps decoded frames as dma-bufs): hand out a linear NV12 buffer
 * from GBM (in Chromium that is the archpad GBM library, i.e. an Android buffer the GPU can sample) that every
 * dequeue of this index fills. Without a usable GBM it fails as before. */
static int export_capture(struct ctx *c, struct v4l2_exportbuffer *e)
{
	struct sbuf *b = &c->q[1].b[e->index];
	if (!b->exported) {
		static void *dev;
		static void *(*create_dev)(int);
		static void *(*bo_create)(void *, uint32_t, uint32_t, uint32_t, uint32_t);
		static int (*bo_fd)(void *);
		if (!create_dev) {
			create_dev = dlsym(RTLD_DEFAULT, "gbm_create_device");
			bo_create = dlsym(RTLD_DEFAULT, "gbm_bo_create");
			bo_fd = dlsym(RTLD_DEFAULT, "gbm_bo_get_fd");
		}
		/* The allocator may need Mali's threads, which may be waiting for our lock (see cap_dqbuf). */
		uint32_t w = c->cap_w, h = c->cap_h;
		pthread_mutex_unlock(&lock);
		if (!dev && create_dev && bo_create && bo_fd) dev = create_dev(-1);
		void *bo = dev ? bo_create(dev, w, h, V4L2_PIX_FMT_NV12 /* = DRM_FORMAT_NV12 */, 0) : NULL;
		int fd = bo ? bo_fd(bo) : -1;
		pthread_mutex_lock(&lock);
		if (fd < 0) { logf_("EXPBUF: no GBM NV12 buffer"); errno = ENOTTY; return -1; }
		b->gbo = bo; b->cfd = fd; b->cnum = fd; b->exported = 1;
		logf_("EXPBUF cap %u: GBM NV12 %ux%u fd %d", e->index, c->cap_w, c->cap_h, fd);
	}
	e->fd = fcntl(b->cfd, F_DUPFD_CLOEXEC, 0);
	return e->fd < 0 ? -1 : 0;
}

static int handle(struct ctx *c, int fd, unsigned long req, void *arg)
{
	switch (req) {
	case VIDIOC_ENUM_FMT: {
		struct v4l2_fmtdesc *d = arg;
		int r;
		static int no_hevc = -1;
		if (no_hevc < 0) no_hevc = getenv("MTK_V4L2_SHIM_NO_HEVC") != NULL;
		if (no_hevc && qidx(d->type) == 0) {
			/* Hide HEVC (Chromium: its V4L2 path fails on this driver's HEVC, so sites should not be offered it). */
			uint32_t want = d->index, ci = 0;
			for (uint32_t di = 0;; di++) {
				d->index = di;
				if ((r = real_ioctl(fd, req, arg))) break;
				if (d->pixelformat == FMT_H265) continue;
				if (ci++ == want) break;
			}
			int e = errno;
			d->index = want;
			errno = e;
		} else {
			r = real_ioctl(fd, req, arg);
		}
		if (!r && d->pixelformat == FMT_M21S) {
			d->flags &= ~V4L2_FMT_FLAG_COMPRESSED;
			snprintf((char *)d->description, sizeof d->description, "Y/UV 4:2:0 (archpad untiled)");
		}
		if (!r) d->pixelformat = pf_to_client(d->pixelformat);
		return r;
	}
	case VIDIOC_ENUM_FRAMESIZES: {
		struct v4l2_frmsizeenum *s = arg;
		uint32_t pf = s->pixel_format;
		s->pixel_format = pf == client_yuv() ? FMT_M21S : pf == V4L2_PIX_FMT_HEVC && !pad ? FMT_H265 : pf;
		int r = real_ioctl(fd, req, arg);
		s->pixel_format = pf;
		return r;
	}
	case VIDIOC_G_FMT: {
		int r = real_ioctl(fd, req, arg);
		if (!r) fmt_from_driver(c, arg);
		return r;
	}
	case VIDIOC_S_FMT:
	case VIDIOC_TRY_FMT: {
		fmt_to_driver(arg);
		int r = real_ioctl(fd, req, arg);
		int e = errno;
		fmt_from_driver(c, arg);
		errno = e;
		return r;
	}
	case VIDIOC_STREAMOFF: {
		if (qidx(*(uint32_t *)arg) == 1) { c->npend = 0; c->last_seen = 0; c->cap_in_drv = 0; }   /* the driver takes all buffers back */
		return real_ioctl(fd, req, arg);
	}
	case VIDIOC_REQBUFS: {
		struct v4l2_requestbuffers *rb = arg;
		if (qidx(rb->type) == 1) { c->npend = 0; c->last_seen = 0; c->cap_in_drv = 0; }
		if (qidx(rb->type) < 0) return real_ioctl(fd, req, arg);
		return do_reqbufs(c, fd, rb);
	}
	case VIDIOC_QUERYBUF:
	case VIDIOC_QBUF:
	case VIDIOC_DQBUF:
	case VIDIOC_PREPARE_BUF: {
		struct v4l2_buffer *b = arg;
		int qi = qidx(b->type);
		if (pad && qi == 0 && req == VIDIOC_QBUF) { c->out_ts = ts_us(b); c->have_out_ts = 1; }   /* negative times wrap there too */
		if (qi < 0 || !c->q[qi].faked) return real_ioctl(fd, req, arg);
		if (b->memory != (c->q[qi].client_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP)) return real_ioctl(fd, req, arg);
		struct squeue *q = &c->q[qi];
		if (req == VIDIOC_DQBUF && qi == 1 && mplane(b->type)) return cap_dqbuf(c, fd, b);
		if (req == VIDIOC_DQBUF) {
			b->memory = V4L2_MEMORY_DMABUF;
		} else if (to_driver(c, b)) {
			return -1;
		}
		if (req == VIDIOC_QBUF && qi == 0) {
			c->out_ts = ts_us(b);
			c->have_out_ts = 1;
			struct dma_buf_sync sy = { DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
			real_ioctl(q->b[b->index].dfd, DMA_BUF_IOCTL_SYNC, &sy);
		}
		int r = real_ioctl(fd, req, arg);
		int e = errno;
		if (!r && req == VIDIOC_QBUF && qi == 1) c->cap_in_drv++;
		if (!r && req == VIDIOC_DQBUF && qi == 0 && b->index < (unsigned)q->n) {
			struct dma_buf_sync sy = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
			real_ioctl(q->b[b->index].dfd, DMA_BUF_IOCTL_SYNC, &sy);
		}
		to_client(c, b);
		errno = e;
		return r;
	}
	case VIDIOC_CREATE_BUFS: {
		struct v4l2_create_buffers *cb = arg;
		int qi = qidx(cb->format.type);
		if (qi >= 0 && cb->memory == V4L2_MEMORY_MMAP) { errno = ENOTTY; return -1; }
		fmt_to_driver(&cb->format);
		int r = real_ioctl(fd, req, arg);
		fmt_from_driver(c, &cb->format);
		return r;
	}
	case VIDIOC_EXPBUF: {
		struct v4l2_exportbuffer *e = arg;
		int qi = qidx(e->type);
		if (qi == 0 && c->q[0].faked && e->index < (unsigned)c->q[0].n) {
			e->fd = fcntl(c->q[0].b[e->index].dfd, F_DUPFD_CLOEXEC, 0);
			return e->fd < 0 ? -1 : 0;
		}
		if (qi == 1 && c->q[1].faked && !c->q[1].client_dmabuf && e->index < (unsigned)c->q[1].n)
			return export_capture(c, e);   /* a linear copy (Chromium); the hardware buffers are tiled */
		return real_ioctl(fd, req, arg);
	}
	}
	return real_ioctl(fd, req, arg);
}

int ioctl(int fd, unsigned long req, ...)
{
	va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
	init();
	if (_IOC_TYPE(req) != 'V') return real_ioctl(fd, req, arg);
	/* Chromium passes the request as a signed int: _IOR/_IOWR numbers arrive sign-extended (0xffffffffc0405602). The
	 * kernel only looks at the low 32 bits; do the same so the cases below match. */
	req = (unsigned int)req;
	pthread_mutex_lock(&lock);
	struct ctx *c = get_ctx(fd, 1);
	if (!c) { pthread_mutex_unlock(&lock); return real_ioctl(fd, req, arg); }
	int r = handle(c, fd, req, arg);
	int e = errno;
	pthread_mutex_unlock(&lock);
	errno = e;
	return r;
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	init();
	if (fd < 0) return real_mmap(addr, len, prot, flags, fd, off);
	pthread_mutex_lock(&lock);
	struct ctx *c = get_ctx(fd, 0);
	unsigned long o = (unsigned long)off;
	for (int qi = 0; c && qi < 2; qi++) {
		if (!c->q[qi].faked) continue;   /* real offsets */
		if (o < OFF_BASE(qi) || o >= OFF_BASE(qi) + MAXBUF * OFF_STEP || (o - OFF_BASE(qi)) % OFF_STEP) continue;
		struct squeue *q = &c->q[qi];
		int i = (o - OFF_BASE(qi)) / OFF_STEP;
		void *p = MAP_FAILED;
		if (i >= q->n || len > q->b[i].size) { errno = EINVAL; }
		else if (qi == 0) {
			p = real_mmap(addr, len, prot, flags, q->b[i].dfd, 0);   /* bitstream: the dma-buf itself */
			if (p != MAP_FAILED) {
				q->b[i].client = p;
				struct dma_buf_sync sy = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
				real_ioctl(q->b[i].dfd, DMA_BUF_IOCTL_SYNC, &sy);
			}
		} else {
			p = real_mmap(addr, q->b[i].size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (p != MAP_FAILED) q->b[i].client = p;
		}
		pthread_mutex_unlock(&lock);
		return p;
	}
	pthread_mutex_unlock(&lock);
	return real_mmap(addr, len, prot, flags, fd, off);
}
void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off) __attribute__((alias("mmap")));

int munmap(void *addr, size_t len)
{
	init();
	pthread_mutex_lock(&lock);
	for (int k = 0; k < MAXCTX; k++) {
		if (ctxs[k].fd < 0) continue;
		for (int qi = 0; qi < 2; qi++)
			for (int i = 0; i < ctxs[k].q[qi].n; i++) {
				struct sbuf *b = &ctxs[k].q[qi].b[i];
				if (b->client == addr) {
					b->client = NULL;
					int r = real_munmap(addr, qi ? b->size : len);
					pthread_mutex_unlock(&lock);
					return r;
				}
			}
	}
	pthread_mutex_unlock(&lock);
	return real_munmap(addr, len);
}

/* Frames held for reordering are invisible to the driver's poll, so report them here. */
int poll(struct pollfd *fds, nfds_t n, int timeout)
{
	static int (*real_poll)(struct pollfd *, nfds_t, int);
	if (!real_poll) real_poll = dlsym(RTLD_NEXT, "poll");
	init();
	unsigned char ready[64] = { 0 };
	int any = 0;
	pthread_mutex_lock(&lock);
	for (nfds_t i = 0; i < n && i < 64; i++) {
		struct ctx *c = fds[i].fd >= 0 ? get_ctx(fds[i].fd, 0) : NULL;
		if (c) pin_self();
		if (c && (fds[i].events & (POLLIN | POLLRDNORM)) && releasable(c)) ready[i] = any = 1;
	}
	pthread_mutex_unlock(&lock);
	if (!any) {
		int r = real_poll(fds, n, timeout);
		/* FFmpeg's v4l2_m2m looks at errno even after a plain timeout: an old EINTR (say, SIGTERM while playing) makes
		 * it ask again for ever, and the program hangs with the decoder open. */
		if (!r) errno = 0;
		return r;
	}
	int r = real_poll(fds, n, 0);
	if (r < 0) return r;
	for (nfds_t i = 0; i < n && i < 64; i++)
		if (ready[i]) {
			if (!fds[i].revents) r++;
			fds[i].revents |= fds[i].events & (POLLIN | POLLRDNORM);
		}
	return r;
}

int close(int fd)
{
	init();
	pthread_mutex_lock(&lock);
	if (fd >= 0 && fd == heap_fd) heap_fd = -1;   /* someone closing all descriptors: reopen when needed */
	struct ctx *c = get_ctx(fd, 0);
	if (c) {
		logf_("closing fd %d", fd);
		free_queue(&c->q[0]);
		free_queue(&c->q[1]);
		c->fd = -1;
		int used = 0;
		for (int i = 0; i < MAXCTX; i++) used |= ctxs[i].fd >= 0;
		if (!used) pin_threads(0);
	}
	pthread_mutex_unlock(&lock);
	return real_close(fd);
}
