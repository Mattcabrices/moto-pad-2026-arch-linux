// SPDX-License-Identifier: GPL-2.0
/*
 * Decodes one H.264 or HEVC file (Annex B, with access unit delimiters: x264/x265 "aud=1") or a VP9 one (IVF) on /dev/videoN and writes plain NV12 frames, cropped, in
 * the order they come. Prints that order and the speed. play-file DEVICE h264|hevc|vp9 WIDTH HEIGHT IN OUT|-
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
static struct { unsigned char *p[2]; size_t len[2]; } ob[32], cb[32];
static int fd, planes, no, nc;
static unsigned W, H; static struct v4l2_rect R;
static void die(const char *s) { printf("play: FAIL %s: %s\n", s, strerror(errno)); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int buffers(int type, int n)
{
	struct v4l2_requestbuffers r = { .count = n, .type = type, .memory = V4L2_MEMORY_MMAP };
	if (ioctl(fd, VIDIOC_REQBUFS, &r)) die("REQBUFS");
	for (unsigned i = 0; i < r.count; i++) {
		struct v4l2_plane p[2] = {}; struct v4l2_buffer b = { .index = i, .type = type, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 2 };
		if (ioctl(fd, VIDIOC_QUERYBUF, &b)) die("QUERYBUF");
		for (int k = 0; k < (type == CAP ? planes : 1); k++) {
			void *m = mmap(NULL, p[k].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, p[k].m.mem_offset);
			if (m == MAP_FAILED) die("mmap");
			if (type == CAP) { cb[i].p[k] = m; cb[i].len[k] = p[k].length; } else { ob[i].p[k] = m; ob[i].len[k] = p[k].length; }
		}
	}
	return r.count;
}
static void queue(int type, int i, unsigned bytes, long id)
{
	struct v4l2_plane p[2] = { { .bytesused = bytes } };
	struct v4l2_buffer b = { .index = i, .type = type, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = type == CAP ? planes : 1, .timestamp = { id / 1000, id % 1000 * 1000 } };
	if (ioctl(fd, VIDIOC_QBUF, &b)) die(type == CAP ? "QBUF frame" : "QBUF bitstream");
}
/* blocks of 16 pixels width; 32 lines of brightness, 16 of colour */
static void write_frame(FILE *f, int i)
{
	unsigned char *y = cb[i].p[0], *c = planes == 2 ? cb[i].p[1] : y + W * H, line[8192];
	for (int k = 0; k < 2; k++) {
		unsigned char *s = k ? c : y; unsigned th = k ? 16 : 32, top = k ? R.top / 2 : R.top, n = k ? R.height / 2 : R.height;
		for (unsigned r = top; r < top + n; r++) {
			unsigned char *row = s + (r / th) * th * W + (r % th) * 16;
			for (unsigned x = 0; x < W; x += 16) memcpy(line + x, row + x * th, 16);
			fwrite(line + R.left, 1, R.width, f);
		}
	}
}
static void cap_start(void)
{
	struct v4l2_format f = { .type = CAP }; struct v4l2_selection s = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
	struct v4l2_control c = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE }; int t = CAP;
	if (ioctl(fd, VIDIOC_G_FMT, &f) || ioctl(fd, VIDIOC_G_SELECTION, &s) || ioctl(fd, VIDIOC_G_CTRL, &c)) die("G_FMT");
	W = f.fmt.pix_mp.width; H = f.fmt.pix_mp.height; planes = f.fmt.pix_mp.num_planes; R = s.r;
	printf("play: frames %.4s, %d plane(s), %ux%u, picture %ux%u at %d,%d, sizes %u %u, needs %d\n", (char *)&f.fmt.pix_mp.pixelformat, planes, W, H, R.width, R.height, R.left, R.top,
		f.fmt.pix_mp.plane_fmt[0].sizeimage, planes > 1 ? f.fmt.pix_mp.plane_fmt[1].sizeimage : 0, c.value);
	if (W > 8192 || nc) { printf("play: FAIL size or a second format change\n"); exit(1); }
	nc = buffers(CAP, c.value + 2);
	for (int i = 0; i < nc; i++) queue(CAP, i, 0, 0);
	if (ioctl(fd, VIDIOC_STREAMON, &t)) die("STREAMON frames");
}
int main(int ac, char **av)
{
	if (ac != 7) return 2;
	int hevc = !strcmp(av[2], "hevc"), vp9 = !strcmp(av[2], "vp9"), t = OUT, last = 0, frames = 0, bad = 0, stop = 0, change = 0, fr[32], nf = 0; long id = 0; char order[8000] = ""; double t0, end;
	struct v4l2_format f = { .type = OUT }; struct v4l2_event_subscription s = { .type = V4L2_EVENT_SOURCE_CHANGE };
	FILE *in = fopen(av[5], "rb"), *out = strcmp(av[6], "-") ? fopen(av[6], "wb") : NULL; unsigned char *d; size_t n, pos = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!in) die(av[5]);
	fseek(in, 0, SEEK_END); n = ftell(in); rewind(in); d = malloc(n + 8); if (fread(d, 1, n, in) != n) die("read"); memset(d + n, 0, 8);
	fd = open(av[1], O_RDWR | O_NONBLOCK); if (fd < 0) die(av[1]);
	f.fmt.pix_mp.pixelformat = vp9 ? V4L2_PIX_FMT_VP9 : hevc ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264; f.fmt.pix_mp.width = atoi(av[3]); f.fmt.pix_mp.height = atoi(av[4]); f.fmt.pix_mp.num_planes = 1;
	if (ioctl(fd, VIDIOC_S_FMT, &f)) die("S_FMT");
	if (ioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &s)) die("SUBSCRIBE_EVENT");
	planes = 1; no = buffers(OUT, 6); for (; nf < no; nf++) fr[nf] = nf;
	if (ioctl(fd, VIDIOC_STREAMON, &t)) die("STREAMON bitstream");
	t0 = now(); end = t0 + 40;
	while (!last && now() < end) {
		while (nf && pos < n) {		/* one access unit: from one delimiter to the next */
			size_t e = pos + 4; int i = fr[--nf];
			if (vp9) { pos += pos ? 0 : 32; if (n - pos < 12) die("short file"); e = pos + 12 + (d[pos] | d[pos + 1] << 8 | d[pos + 2] << 16); pos += 12; if (e > n) die("short file"); }
			else for (; e < n; e++) if (!d[e] && !d[e + 1] && !d[e + 2] && d[e + 3] == 1 && (hevc ? (d[e + 4] >> 1 & 63) == 35 : (d[e + 4] & 31) == 9)) break;
			if (e - pos > ob[i].len[0]) die("access unit too big");
			memcpy(ob[i].p[0], d + pos, e - pos); queue(OUT, i, e - pos, id++); pos = e;
		}
		if (pos >= n && !stop) { struct v4l2_decoder_cmd c = { .cmd = V4L2_DEC_CMD_STOP }; if (ioctl(fd, VIDIOC_DECODER_CMD, &c)) die("STOP"); stop = 1; }
		struct pollfd pf = { .fd = fd, .events = POLLIN | POLLPRI | (nf < no ? POLLOUT : 0) }; poll(&pf, 1, 200);
		struct v4l2_event e; while (!ioctl(fd, VIDIOC_DQEVENT, &e)) change |= e.type == V4L2_EVENT_SOURCE_CHANGE;
		if (change) { change = 0; cap_start(); }
		for (;;) {
			struct v4l2_plane p[2] = {}; struct v4l2_buffer b = { .type = OUT, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = 1 };
			if (ioctl(fd, VIDIOC_DQBUF, &b)) { if (errno != EAGAIN && errno != EPIPE) die("DQBUF bitstream"); break; }
			bad += !!(b.flags & V4L2_BUF_FLAG_ERROR); fr[nf++] = b.index;
		}
		while (nc && !last) {
			struct v4l2_plane p[2] = {}; struct v4l2_buffer b = { .type = CAP, .memory = V4L2_MEMORY_MMAP, .m.planes = p, .length = planes };
			if (ioctl(fd, VIDIOC_DQBUF, &b)) { if (errno != EAGAIN && errno != EPIPE) die("DQBUF frame"); break; }
			if (p[0].bytesused) {
				size_t l = strlen(order); if (l < sizeof(order) - 20) sprintf(order + l, " %ld%s", b.timestamp.tv_sec * 1000 + b.timestamp.tv_usec / 1000, b.flags & V4L2_BUF_FLAG_ERROR ? "!" : "");
				if (out) write_frame(out, b.index); frames++; bad += !!(b.flags & V4L2_BUF_FLAG_ERROR);
			}
			if (b.flags & V4L2_BUF_FLAG_LAST) last = 1; else queue(CAP, b.index, 0, 0);
		}
	}
	printf("play: %s: %ld pieces in, %d frames out, %d with errors, %.2f s, %.1f frames/s\nplay: order%.900s\n", last && frames == id && !bad ? "OK" : "FAIL", id, frames, bad, now() - t0, frames / (now() - t0), order);
	if (out) fclose(out);
	return !(last && frames == id && !bad);
}
