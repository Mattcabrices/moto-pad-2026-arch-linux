// SPDX-License-Identifier: GPL-2.0
// For hw-test.sh comp: v4l2-compliance tests the default format only, this selects PRE_FMT each time it opens the decoder.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
static int fix(int fd, const char *p)
{
	const char *w = getenv("PRE_FMT"); struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
	if (fd >= 0 && w && !strncmp(p, "/dev/video", 10)) { ioctl(fd, VIDIOC_G_FMT, &f); memcpy(&f.fmt.pix_mp.pixelformat, w, 4); f.fmt.pix_mp.plane_fmt[0].sizeimage = 0; ioctl(fd, VIDIOC_S_FMT, &f); }
	return fd;
}
#define W(n) int n(const char *p, int fl, ...) { int (*r)(const char *, int, ...) = dlsym(RTLD_NEXT, #n); int m; va_list a; va_start(a, fl); m = va_arg(a, int); va_end(a); return fix(r(p, fl, m), p); }
W(open) W(open64)
int __open_2(const char *p, int fl) { return open(p, fl); }
int __open64_2(const char *p, int fl) { return open64(p, fl); }
