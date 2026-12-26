// SPDX-License-Identifier: MIT
// Moto Pad (archpad): lets mpv seek and loop with FFmpeg's V4L2 decoders (*_v4l2m2m).
// Those decoders have no flush callback: after a seek old frames keep coming, and after the end of a video nothing
// comes out any more (mpv --loop-file hangs). This LD_PRELOAD library stands in front of the libavcodec functions mpv
// is linked to and, at each flush, puts a freshly opened decoder with the same settings behind mpv's context.
// It also tells mpv when to use the CPU instead, which FFmpeg's V4L2 decoders do not: they are not opened for video the
// chip cannot do (more than 8 bit, larger than 2560x1440 either way up), and one that swallows SILENT packets without
// giving a single picture reports an error, after which mpv falls back.
// Other codecs pass straight through. Firefox uses ff-v4l2-redirect.c instead (it finds libavcodec through dlsym).
// Build: gcc -O2 -shared -fPIC -o libmpv-v4l2-flush.so mpv-v4l2-flush.c -ldl -lpthread   (no FFmpeg linking)
#define _GNU_SOURCE
#include <dlfcn.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define REAL(name) static __typeof__(&name) real; if (!real) real = (__typeof__(&name))dlsym(RTLD_NEXT, #name)
#define CALL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))

#define N 16
#define SILENT 28   /* normal delay: up to about 18; mpv can give 32 packets again to the next decoder */
static struct proxy {
  AVCodecContext *outer, *inner;   // mpv's context; the decoder that does the work
  AVCodecParameters *par;
  int used, broken;                // packets sent since the last flush (-1: pictures came); no working decoder
} proxies[N];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int too_much(const AVCodecContext *c) {
  int l = c->width > c->height ? c->width : c->height, s = c->width > c->height ? c->height : c->width;
  const AVPixFmtDescriptor *d = c->pix_fmt == AV_PIX_FMT_NONE ? NULL : ((__typeof__(&av_pix_fmt_desc_get))dlsym(RTLD_DEFAULT, "av_pix_fmt_desc_get"))(c->pix_fmt);
  return l > 2560 || s > 1440 || (d && d->comp[0].depth > 8);
}

/* mpv's own context lives until the file ends, and each opened decoder holds memory of the driver (48 MiB for compressed
 * video, 192 MiB for frames). During a flush the old decoder's frames are also still in use while the new one starts. So
 * mpv's context is only a stand-in with the least buffers and never decodes, and the working ones ask for less than
 * FFmpeg's 16 and 20. */
static void buffers(AVCodecContext *c, int stand_in) {
  __typeof__(&av_opt_set_int) set = (__typeof__(&av_opt_set_int))dlsym(RTLD_DEFAULT, "av_opt_set_int");
  if (!c->priv_data || !set) return;
  set(c->priv_data, "num_output_buffers", stand_in ? 2 : 6, 0);
  if ((int64_t)c->width * c->height > 1920 * 1088) set(c->priv_data, "num_capture_buffers", 16, 0);
}

static AVCodecContext *open_worker(const AVCodecContext *c, const AVCodecParameters *par) {
  AVCodecContext *n = CALL(avcodec_alloc_context3)(c->codec);
  if (n && CALL(avcodec_parameters_to_context)(n, par) >= 0) {
    n->pkt_timebase = c->pkt_timebase;
    n->flags = c->flags;
    n->opaque = c->opaque;
    buffers(n, 0);
    if (CALL(avcodec_open2)(n, c->codec, NULL) >= 0) return n;
  }
  CALL(avcodec_free_context)(&n);
  fprintf(stderr, "mpv-v4l2-flush: cannot open %s\n", c->codec->name);
  return NULL;
}

static struct proxy *find(const AVCodecContext *c) {
  struct proxy *p = NULL;
  if (!c) return NULL;
  pthread_mutex_lock(&lock);
  for (int i = 0; i < N && !p; i++) if (proxies[i].outer == c) p = &proxies[i];
  pthread_mutex_unlock(&lock);
  return p;
}

int avcodec_open2(AVCodecContext *c, const AVCodec *codec, AVDictionary **o) {
  REAL(avcodec_open2);
  const AVCodec *k = codec ? codec : c->codec;
  if (k && strstr(k->name, "_v4l2m2m") && CALL(av_codec_is_decoder)(k)) {
    if (too_much(c)) return AVERROR(ENOSYS);
    buffers(c, 1);
  }
  int r = real(c, codec, o);
  if (r < 0 || !c->codec || !strstr(c->codec->name, "_v4l2m2m") || !CALL(av_codec_is_decoder)(c->codec)) return r;
  AVCodecParameters *par = CALL(avcodec_parameters_alloc)();
  AVCodecContext *n = NULL;
  if (!par || CALL(avcodec_parameters_from_context)(par, c) < 0 || !(n = open_worker(c, par))) {
    CALL(avcodec_parameters_free)(&par);
    return AVERROR(ENOMEM);
  }
  pthread_mutex_lock(&lock);
  int i = 0;
  while (i < N && proxies[i].outer) i++;
  if (i < N) proxies[i] = (struct proxy){ .outer = c, .inner = n, .par = par };
  pthread_mutex_unlock(&lock);
  if (i == N) { CALL(avcodec_free_context)(&n); CALL(avcodec_parameters_free)(&par); return AVERROR(ENOMEM); }
  return r;
}

int avcodec_send_packet(AVCodecContext *c, const AVPacket *pkt) {
  REAL(avcodec_send_packet);
  struct proxy *p = find(c);
  if (!p) return real(c, pkt);
  if (p->broken) return AVERROR(EIO);
  int r = real(p->inner, pkt);
  if (r >= 0 && pkt && pkt->size && p->used >= 0 && ++p->used > SILENT) p->broken = 1;
  return r;
}

int avcodec_receive_frame(AVCodecContext *c, AVFrame *f) {
  REAL(avcodec_receive_frame);
  struct proxy *p = find(c);
  if (!p) return real(c, f);
  if (p->broken) return AVERROR(EIO);
  int r = real(p->inner, f);
  if (r >= 0) p->used = -1;
  c->width = p->inner->width; c->height = p->inner->height;
  c->coded_width = p->inner->coded_width; c->coded_height = p->inner->coded_height;
  c->pix_fmt = p->inner->pix_fmt;
  return r;
}

void avcodec_flush_buffers(AVCodecContext *c) {
  REAL(avcodec_flush_buffers);
  struct proxy *p = find(c);
  if (!p) { real(c); return; }
  if (!p->used && !p->broken) return;   // nothing in it
  p->used = 0;
    CALL(avcodec_free_context)(&p->inner);
  p->inner = open_worker(c, p->par);
  p->broken = !p->inner;                // mpv then goes back to software decoding
}

void avcodec_free_context(AVCodecContext **pc) {
  REAL(avcodec_free_context);
  struct proxy *p = pc ? find(*pc) : NULL;
  if (p) {
        real(&p->inner);
      CALL(avcodec_parameters_free)(&p->par);
    pthread_mutex_lock(&lock);
    memset(p, 0, sizeof *p);
    pthread_mutex_unlock(&lock);
  }
  real(pc);
}
