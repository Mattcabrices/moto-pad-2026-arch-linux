// SPDX-License-Identifier: GPL-2.0
/*
 * On the tablet: streams several files through one open decoder, with seeks and size changes, and prints a hash of each frame.
 *   hw-test DEVICE h264|hevc|vp9|mpeg4|h263 SEGMENT...     hw-test ref WIDTH HEIGHT FILE.nv12    the same hashes of plain frames
 * SEGMENT is FILE[@N][!|=]: the first N pieces of FILE (all of them without @N). Then "!" seeks by restarting the bitstream queue only, "=" both
 * queues, and nothing goes straight on. FILE.idx, if there, has the size of each piece. Lines: "f SEGMENT PIECE HASH". H.264 and HEVC need access unit delimiters, VP9 comes as IVF.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#define OUT V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define CAP V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
typedef unsigned char u8;
static struct { u8 *p; size_t len; } ob[32], cb[32];
static int fd, no, nc, changes, bad, frames;
static unsigned W, H;
static struct v4l2_rect R;
static struct seg { char *path; u8 *d; size_t n, *at; int num, flush; } sg[64];
static int ns;
static int i420;	/* HW_I420=1: HW_DUMP writes I420 */
static FILE *dump;	/* HW_DUMP=FILE: the frames as plain NV12, for codecs that need not be exact */

static void die(const char *s) { printf("FAIL %s: %s\n", s, strerror(errno)); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static unsigned long long hash(unsigned long long h, const u8 *p, size_t n)
{
	unsigned long long w;

	for (; n >= 8; n -= 8, p += 8) { memcpy(&w, p, 8); h = (h ^ w) * 0x100000001b3ULL; h ^= h >> 29; }
	while (n--) h = (h ^ *p++) * 0x100000001b3ULL;
	return h;
}

/* cut into pieces: where each one starts */
static void cut(struct seg *s, const char *codec)
{
	size_t i, cap = 4096; int vop = 0; const u8 *d = s->d;

	char idx[4096]; FILE *f; unsigned long l;

	s->at = malloc(cap * sizeof(size_t)); s->num = 0;
#define START(x) do { if (s->num + 2 >= (int)cap) die("too many pieces"); s->at[s->num++] = (x); } while (0)
	snprintf(idx, sizeof(idx), "%s.idx", s->path); f = fopen(idx, "r");
	if (f) {
		for (i = 0; i < s->n && fscanf(f, "%lu", &l) == 1; i += l) START(i);
		fclose(f); if (i != s->n) die("the index does not fit the file");
		s->at[s->num] = s->n; return;
	}
	if (!strcmp(codec, "vp9")) {
		for (i = 32; i + 12 <= s->n; i += 12 + (d[i] | d[i + 1] << 8 | d[i + 2] << 16)) START(i);
		s->at[s->num] = s->n; return;
	}
	START(0);
	for (i = 1; i + 4 < s->n; i++) {
		if (!strcmp(codec, "h263")) { if (!d[i] && !d[i + 1] && (d[i + 2] & 0xfc) == 0x80) START(i); continue; }
		if (d[i] || d[i + 1] || d[i + 2] != 1) continue;
		if (!strcmp(codec, "mpeg4")) { if (d[s->at[s->num - 1] + 3] == 0xb6) vop = 1; if (vop) { START(i); vop = 0; } if (d[i + 3] == 0xb6) vop = 1; }
		else if (!strcmp(codec, "hevc") ? (d[i + 3] >> 1 & 63) == 35 : (d[i + 3] & 31) == 9) { if (!d[i - 1]) { if (i > 1) START(i - 1); } else START(i); }
	}
	s->at[s->num] = s->n;
}
static int buffers(int type, int n)
{
	struct v4l2_requestbuffers r = { .count = n, .type = type, .memory = V4L2_MEMORY_MMAP };

	if (ioctl(fd, VIDIOC_REQBUFS, &r)) die("REQBUFS");
	for (unsigned i = 0; i < r.count; i++) {
		struct v4l2_plane p[1] = {}; struct v4l2_buffer b = { .index = i, .type = type, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1 };
		void *m;

		if (ioctl(fd, VIDIOC_QUERYBUF, &b)) die("QUERYBUF");
		m = mmap(NULL, p[0].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, p[0].m.mem_offset);
		if (m == MAP_FAILED) die("mmap");
		if (type == CAP) { cb[i].p = m; cb[i].len = p[0].length; } else { ob[i].p = m; ob[i].len = p[0].length; }
	}
	return r.count;
}
static void queue(int type, int i, unsigned bytes, int s, int k)
{
	struct v4l2_plane p[1] = { { .bytesused = bytes } };
	struct v4l2_buffer b = { .index = i, .type = type, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1, .timestamp = { s + 1, k } };

	if (ioctl(fd, VIDIOC_QBUF, &b)) die(type == CAP ? "QBUF frame" : "QBUF bitstream");
}
static void onoff(int type, int on) { if (ioctl(fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &type)) die(on ? "STREAMON" : "STREAMOFF"); }
static void cap_start(void)
{
	struct v4l2_format f = { .type = CAP }; struct v4l2_selection s = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
	struct v4l2_control c = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE }; struct v4l2_requestbuffers r = { .type = CAP, .memory = V4L2_MEMORY_MMAP };

	if (nc) {
		onoff(CAP, 0);
		for (int i = 0; i < nc; i++) munmap(cb[i].p, cb[i].len);
		if (ioctl(fd, VIDIOC_REQBUFS, &r)) die("REQBUFS 0");
	}
	if (ioctl(fd, VIDIOC_G_FMT, &f) || ioctl(fd, VIDIOC_G_SELECTION, &s) || ioctl(fd, VIDIOC_G_CTRL, &c)) die("G_FMT");
	W = f.fmt.pix_mp.width; H = f.fmt.pix_mp.height; R = s.r;
	if (W > 8192 || f.fmt.pix_mp.num_planes != 1) die("format");
	printf("size %ux%u, picture %ux%u\n", W, H, R.width, R.height);
	nc = buffers(CAP, c.value + 2 + (getenv("HW_MORE") ? atoi(getenv("HW_MORE")) : 0));
	for (int i = 0; i < nc; i++) queue(CAP, i, 0, 0, 0);
	onoff(CAP, 1); changes++;
}
/* the frame as plain I420, as the md5 sums of the conformance streams want it; odd sizes too */
static void dump_i420(int b)
{
	unsigned cw = (R.width + 1) / 2, ch = (R.height + 1) / 2; u8 *c = malloc(2 * cw * ch), line[8192];

	for (int k = 0; k < 2; k++) {
		u8 *s = k ? cb[b].p + W * H : cb[b].p; unsigned th = k ? 16 : 32, top = k ? R.top / 2 : R.top, n = k ? ch : R.height;

		for (unsigned i = 0; i < n; i++) {
			unsigned r = top + i; u8 *row = s + (r / th) * th * W + (r % th) * 16;

			for (unsigned x = 0; x < W; x += 16) memcpy(line + x, row + x * th, 16);
			if (!k) fwrite(line + R.left, 1, R.width, dump);
			else for (unsigned x = 0; x < cw; x++) { c[i * cw + x] = line[R.left + 2 * x]; c[(ch + i) * cw + x] = line[R.left + 2 * x + 1]; }
		}
	}
	fwrite(c, 2 * cw, ch, dump); free(c);
}
/* blocks of 16 pixels width; 32 lines of brightness, 16 of colour */
static unsigned long long frame_hash(int b)
{
	unsigned long long h = 1469598103934665603ULL; u8 line[8192];

	for (int k = 0; k < 2; k++) {
		u8 *s = k ? cb[b].p + W * H : cb[b].p; unsigned th = k ? 16 : 32, top = k ? R.top / 2 : R.top, n = k ? R.height / 2 : R.height;

		for (unsigned r = top; r < top + n; r++) {
			u8 *row = s + (r / th) * th * W + (r % th) * 16;

			for (unsigned x = 0; x < W; x += 16) memcpy(line + x, row + x * th, 16);
			h = hash(h, line + R.left, R.width);
			if (dump && !i420) fwrite(line + R.left, 1, R.width, dump);
		}
	}
	if (dump && i420) dump_i420(b);
	return h;
}
static int ref(int w, int h, const char *path)
{
	FILE *f = fopen(path, "rb"); u8 *b = malloc(w * h * 3 / 2);

	if (!f) die(path);
	while (fread(b, w * h * 3 / 2, 1, f) == 1) {
		unsigned long long x = 1469598103934665603ULL;

		for (int r = 0; r < h * 3 / 2; r++) x = hash(x, b + r * w, w);
		printf("%016llx\n", x);
	}
	return 0;
}
int main(int ac, char **av)
{
	struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE }, sube = { .type = V4L2_EVENT_EOS }; struct v4l2_format f = { .type = OUT };
	int fr[32], nf = 0, s = 0, k = 0, stop = 0, done = 0, change = 0, tail = 0, eos = 0; double end = now() + 50, t0 = now();
	const char *c;

	if (ac == 5 && !strcmp(av[1], "ref")) return ref(atoi(av[2]), atoi(av[3]), av[4]);
	if (ac < 4) return 2;
	i420 = !!getenv("HW_I420"); if (getenv("HW_SECS")) end = now() + atoi(getenv("HW_SECS"));
	if (getenv("HW_DUMP")) dump = fopen(getenv("HW_DUMP"), "wb");
	setvbuf(stdout, NULL, _IOLBF, 0); c = av[2];
	for (int i = 3; i < ac && ns < 64; i++, ns++) {
		struct seg *g = &sg[ns]; size_t l = strlen(av[i]); char *a; FILE *in;

		g->path = av[i];
		if (av[i][l - 1] == '!' || av[i][l - 1] == '=') { g->flush = av[i][l - 1]; av[i][l - 1] = 0; }
		a = strchr(av[i], '@'); if (a) *a++ = 0;
		in = fopen(av[i], "rb"); if (!in) die(av[i]);
		fseek(in, 0, SEEK_END); g->n = ftell(in); rewind(in); g->d = calloc(g->n + 8, 1);
		if (fread(g->d, 1, g->n, in) != g->n) die("read");
		fclose(in); cut(g, c);
		if (a && atoi(a) < g->num) { g->num = atoi(a); }
	}
	fd = open(av[1], O_RDWR | O_NONBLOCK); if (fd < 0) die(av[1]);
	f.fmt.pix_mp.pixelformat = !strcmp(c, "vp9") ? V4L2_PIX_FMT_VP9 : !strcmp(c, "hevc") ? V4L2_PIX_FMT_HEVC : !strcmp(c, "mpeg4") ? V4L2_PIX_FMT_MPEG4 :
				   !strcmp(c, "h263") ? V4L2_PIX_FMT_H263 : V4L2_PIX_FMT_H264;
	f.fmt.pix_mp.width = 640; f.fmt.pix_mp.height = 480; f.fmt.pix_mp.num_planes = 1; f.fmt.pix_mp.plane_fmt[0].sizeimage = 2 << 20;
	if (ioctl(fd, VIDIOC_S_FMT, &f)) die("S_FMT");
	if (ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) || ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sube)) die("SUBSCRIBE_EVENT");
	no = buffers(OUT, 6); for (; nf < no; nf++) fr[nf] = nf;
	onoff(OUT, 1);
	while (!done && now() < end) {
		struct pollfd pf = { .fd = fd }; struct v4l2_event e;

		while (nf && s < ns) {
			struct seg *g = &sg[s]; int i, off = !strcmp(c, "vp9") ? 12 : 0; size_t l;

			if (k == g->num) {
				if (g->flush) {
					usleep(30000 * (s % 3));	/* sometimes a few frames are ready, sometimes none */
					onoff(OUT, 0);
					while (!ioctl(fd, VIDIOC_DQEVENT, &e)) change |= e.type == V4L2_EVENT_SOURCE_CHANGE;
					if (g->flush == '=' && change) { cap_start(); change = tail = 0; }	/* the old buffers do not fit */
					else if (g->flush == '=' && nc) { onoff(CAP, 0); for (int j = 0; j < nc; j++) queue(CAP, j, 0, 0, 0); onoff(CAP, 1); tail = 0; }
					onoff(OUT, 1);
					for (nf = 0; nf < no; nf++) fr[nf] = nf;
				}
				s++; k = 0; continue;
			}
			l = g->at[k + 1] - g->at[k] - off; i = fr[--nf];
			if (l > ob[i].len) die("piece too big");
			memcpy(ob[i].p, g->d + g->at[k] + off, l); queue(OUT, i, l, s, k++);
		}
		if (s == ns && !stop) { struct v4l2_decoder_cmd cmd = { .cmd = V4L2_DEC_CMD_STOP }; if (ioctl(fd, VIDIOC_DECODER_CMD, &cmd)) die("STOP"); stop = 1; }
		pf.events = POLLIN | POLLPRI | (nf < no ? POLLOUT : 0); poll(&pf, 1, 100);
		while (!ioctl(fd, VIDIOC_DQEVENT, &e)) { change |= e.type == V4L2_EVENT_SOURCE_CHANGE; eos |= stop && e.type == V4L2_EVENT_EOS; }
		for (;;) {
			struct v4l2_plane p[1] = {}; struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1 };

			if (ioctl(fd, VIDIOC_DQBUF, &b)) { if (errno != EAGAIN && errno != EPIPE) die("DQBUF bitstream"); break; }
			bad += !!(b.flags & V4L2_BUF_FLAG_ERROR); fr[nf++] = b.index;
		}
		while (nc && !tail) {
			struct v4l2_plane p[1] = {}; struct v4l2_buffer b = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1 };

			if (ioctl(fd, VIDIOC_DQBUF, &b)) { if (errno == EPIPE) tail = 1; else if (errno != EAGAIN) die("DQBUF frame"); break; }
			if (p[0].bytesused) {
				printf("f %ld %ld %016llx%s\n", b.timestamp.tv_sec - 1, b.timestamp.tv_usec, frame_hash(b.index), b.flags & V4L2_BUF_FLAG_ERROR ? " ERROR" : "");
				frames++; bad += !!(b.flags & V4L2_BUF_FLAG_ERROR);
			}
			if (b.flags & V4L2_BUF_FLAG_LAST) tail = 1; else queue(CAP, b.index, 0, 0, 0);
		}
		while (!ioctl(fd, VIDIOC_DQEVENT, &e)) { change |= e.type == V4L2_EVENT_SOURCE_CHANGE; eos |= stop && e.type == V4L2_EVENT_EOS; }
		if (eos && !nc && !change) { printf("FAIL: the stream ended without a header that the decoder knows\n"); return 1; }
		if (change && (!nc || tail)) { change = tail = 0; cap_start(); }
		else if (tail && stop) done = 1;
	}
	if (dump) fclose(dump);
	printf("%s: %d frames, %d size settings, %d errors, %.1f s\n", done && !bad ? "OK" : "FAIL", frames, changes, bad, now() - t0);
	return !(done && !bad);
}
