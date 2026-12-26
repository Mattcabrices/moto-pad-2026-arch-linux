// SPDX-License-Identifier: MIT
// Moto Pad (archpad): makes Firefox decode H.264 and HEVC on the MediaTek hardware decoder.
// Firefox's own V4L2 path needs a DRM render node and DMA-BUF import into EGL, which this tablet does not have.
// Instead, this LD_PRELOAD library runs FFmpeg's V4L2 decoders (h264_v4l2m2m, hevc_v4l2m2m, on top of
// libmtk-v4l2-shim.so with MTK_V4L2_SHIM_FORMAT=i420) behind the software decoder Firefox opens in system FFmpeg.
// Firefox then treats the result as software-decoded video (it copies each frame for display).
//  - Firefox resolves libavcodec functions with dlsym(), so dlsym() is wrapped to hand out wrappers for
//    avcodec_open2, avcodec_send_packet, avcodec_receive_frame, avcodec_flush_buffers and avcodec_free_context.
//  - When Firefox opens the H.264/HEVC software decoder, a second, private context with the V4L2 decoder is opened
//    from the same parameters, and packets/frames go through it. Firefox's own context stays open but idle.
//  - The V4L2 decoders cannot be flushed (no flush callback: after a seek old frames keep coming, after the end of
//    a video nothing more comes out), so every flush replaces the private context with a fresh one.
//  - Firefox sets no packet time base (its times are microseconds); the V4L2 decoders need one for frame pts.
//  - The V4L2 decoders leave frame durations at 0, which makes Firefox drop frames as late; they are filled in.
//  - Video above ARCHPAD_FF_HWDEC_MAXFPS (40) frames per second stays in software: on the 5.15 system Firefox waits for
//    each frame and gets only about 50 per second. The mainline driver keeps up with 60; firefox-gpu sets 70 there.
// Whenever the hardware decoder cannot do it (too large, 10 bit, no memory left, refused), Firefox's own software
// decoder does the work, without losing packets.
// Built against the system FFmpeg headers; it stays out of the way if Firefox loads a different libavcodec major.
// Env: ARCHPAD_FF_HWDEC=0 turns it off; ARCHPAD_FF_HWDEC_DEBUG=1 logs to stderr.
// Build: gcc -O2 -shared -fPIC -o libff-v4l2-redirect.so ff-v4l2-redirect.c -ldl -lpthread  (no FFmpeg linking)
#define _GNU_SOURCE
#include <dlfcn.h>
#include <libavcodec/avcodec.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *(*real_dlsym)(void *, const char *);
static pthread_once_t once = PTHREAD_ONCE_INIT;
static int enabled = 1, debug;

static void init(void) {
  // dlsym itself is not reachable through dlsym, so take glibc's by version (aarch64 baseline is GLIBC_2.17).
  real_dlsym = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
  if (!real_dlsym) real_dlsym = dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
  const char *e = getenv("ARCHPAD_FF_HWDEC");
  enabled = !(e && *e == '0');
  e = getenv("ARCHPAD_FF_HWDEC_DEBUG");
  debug = e && *e == '1';
}
#define LOG(...) do { if (debug) fprintf(stderr, "ff-v4l2-redirect: " __VA_ARGS__); } while (0)

/* ---- libavcodec functions, looked up through the handle Firefox opened ---- */
#define NSLOT 4
static struct slot {
  void *handle;
  const AVCodec *(*by_name)(const char *);
  int (*is_decoder)(const AVCodec *);
  AVCodecContext *(*alloc)(const AVCodec *);
  void (*free_ctx)(AVCodecContext **);
  int (*open)(AVCodecContext *, const AVCodec *, AVDictionary **);
  int (*send)(AVCodecContext *, const AVPacket *);
  int (*receive)(AVCodecContext *, AVFrame *);
  void (*flush)(AVCodecContext *);
  AVCodecParameters *(*par_alloc)(void);
  void (*par_free)(AVCodecParameters **);
  int (*par_from_ctx)(AVCodecParameters *, const AVCodecContext *);
  int (*par_to_ctx)(AVCodecContext *, const AVCodecParameters *);
  int (*opt_set_q)(void *, const char *, AVRational, int);
  int (*opt_set_int)(void *, const char *, int64_t, int);
  AVPacket *(*pkt_alloc)(void);
  int (*pkt_ref)(AVPacket *, const AVPacket *);
  void (*pkt_free)(AVPacket **);
  void (*frame_move)(AVFrame *, AVFrame *);
  unsigned ver;                    // avcodec version; the bundled libavutil does not tell its own
  int bundled;                     // Firefox's own small FFmpeg (VP9): the work is done by the system's, see hw_slot()
} slots[NSLOT];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static struct slot *slot_for(void *handle) {
  pthread_mutex_lock(&lock);
  struct slot *s = NULL;
  for (int i = 0; i < NSLOT && !s; i++)
    if (slots[i].handle == handle) s = &slots[i];
  for (int i = 0; i < NSLOT && !s; i++)
    if (!slots[i].handle) {
      struct slot n = {handle};
#define SYM(f, name) n.f = (__typeof__(n.f))real_dlsym(handle, name)
      SYM(by_name, "avcodec_find_decoder_by_name"); SYM(alloc, "avcodec_alloc_context3");
      SYM(free_ctx, "avcodec_free_context"); SYM(open, "avcodec_open2"); SYM(send, "avcodec_send_packet");
      SYM(receive, "avcodec_receive_frame"); SYM(flush, "avcodec_flush_buffers");
      SYM(par_alloc, "avcodec_parameters_alloc"); SYM(par_free, "avcodec_parameters_free");
      SYM(par_from_ctx, "avcodec_parameters_from_context"); SYM(par_to_ctx, "avcodec_parameters_to_context");
      SYM(opt_set_q, "av_opt_set_q"); SYM(opt_set_int, "av_opt_set_int"); SYM(is_decoder, "av_codec_is_decoder");
      SYM(pkt_alloc, "av_packet_alloc"); SYM(pkt_ref, "av_packet_ref"); SYM(pkt_free, "av_packet_free");
      SYM(frame_move, "av_frame_move_ref");
      unsigned (*version)(void) = (unsigned (*)(void))real_dlsym(handle, "avcodec_version");
      int full = n.by_name && n.par_alloc && n.par_free && n.par_from_ctx && n.par_to_ctx && n.opt_set_q && n.opt_set_int &&
                 n.pkt_ref && n.by_name("h264_v4l2m2m");
      if (n.alloc && n.free_ctx && n.open && n.send && n.receive && n.flush && n.is_decoder && n.frame_move && n.pkt_alloc && n.pkt_free && version &&
          (version() >> 16) == LIBAVCODEC_VERSION_MAJOR) {
        n.ver = version();
        n.bundled = !full;         // has only what Firefox needs, and no V4L2 decoders
        slots[i] = n;
        s = &slots[i];
      } else {
        LOG("libavcodec %p (%x) not used (missing symbols, or major != %d)\n", handle, version ? version() : 0,
            LIBAVCODEC_VERSION_MAJOR);
      }
      break;
    }
  pthread_mutex_unlock(&lock);
  return s;
}

// Firefox decodes VP9 with a small FFmpeg of its own, which has no V4L2 decoders. If it is the same generation as the
// system's (which Firefox has loaded too, before its sandbox closed), the system's does the work. The structures have
// different lengths: Mozilla's AVPacket has more fields at the end, a newer version may have too. So packets that the
// bundled library gets are allocated by it, frames pass through zeroed memory with room to spare (receive_w()), and
// parameters are copied by field.
static struct slot *hw_slot(struct slot *s) {
  if (!s->bundled) return s;
  char name[32];
  snprintf(name, sizeof name, "libavcodec.so.%d", LIBAVCODEC_VERSION_MAJOR);
  void *h = dlopen(name, RTLD_NOW | RTLD_NOLOAD);
  struct slot *y = h ? slot_for(h) : NULL;
  if (h) dlclose(h);               // Firefox keeps it loaded
  return y && !y->bundled && y->ver >= s->ver ? y : NULL;
}

/* ---- Firefox context -> private hardware decoder ---- */
#define NPROXY 16
static struct proxy {
  AVCodecContext *outer, *inner;   // Firefox's context; the V4L2 decoder doing the work
  const AVCodec *hw;
  struct slot *h;                  // the libavcodec that inner, par belong to
  AVCodecParameters *par;          // to open fresh V4L2 decoders after a flush
  int64_t last_pts, step;          // for frame durations
  int decided;                     // hardware or software chosen (from the frame rate of the first packets)
  AVPacket *q[40]; int nq;         // packets sent (or held, until decided) since the start or a flush; dropped at the first frame
  int got;                         // a frame came since then
  int sw, drain;                   // the software decoder takes over: it gets q from the start, then maybe a drain
} proxies[NPROXY];

static struct proxy *find_proxy(const AVCodecContext *outer) {
  if (!outer) return NULL;
  pthread_mutex_lock(&lock);
  struct proxy *p = NULL;
  for (int i = 0; i < NPROXY && !p; i++)
    if (proxies[i].outer == outer) p = &proxies[i];
  pthread_mutex_unlock(&lock);
  return p;
}

static AVCodecContext *open_inner(struct proxy *p) {
  struct slot *s = p->h;
  AVCodecContext *c = s->alloc(p->hw);
  if (!c) return NULL;
  if (s->par_to_ctx(c, p->par) < 0) { s->free_ctx(&c); return NULL; }
  s->opt_set_q(c, "pkt_timebase", (AVRational){1, 1000000}, 0);   // Firefox's packet times are in microseconds
  // The mainline driver (pad-vdec) shares a fixed amount of memory between all videos: ask for less than FFmpeg's 16 + 20.
  if (c->priv_data) {
    s->opt_set_int(c->priv_data, "num_output_buffers", 6, 0);
    if ((int64_t)c->width * c->height > 1920 * 1088) s->opt_set_int(c->priv_data, "num_capture_buffers", 16, 0);
  }
  int r = s->open(c, p->hw, NULL);
  if (r < 0) { LOG("opening %s failed (%d)\n", p->hw->name, r); s->free_ctx(&c); return NULL; }
  p->last_pts = AV_NOPTS_VALUE;
  return c;
}

// What the hardware cannot decode: above 2560x1440 (either way up), or more than 8 bits (from the avcC / hvcC header).
static int too_much(const AVCodecContext *c) {
  int a = c->width > c->height ? c->width : c->height, b = c->width > c->height ? c->height : c->width;
  const uint8_t *x = c->extradata;
  if (a > 2560 || b > 1440) return 1;
  if (!x || x[0] != 1) return 0;
  if (c->codec_id == AV_CODEC_ID_H264) return c->extradata_size > 3 && x[1] != 66 && x[1] != 77 && x[1] != 88 && x[1] != 100;
  return c->codec_id == AV_CODEC_ID_HEVC && c->extradata_size > 18 && ((x[17] & 7) || (x[18] & 7));
}

static int open_w(struct slot *s, AVCodecContext *ctx, const AVCodec *c, AVDictionary **opts) {
  // The shim keeps a thread that decodes in hardware on the big cores. The software decoder's threads, created here,
  // would inherit that.
  if (getenv("MTK_V4L2_SHIM_CPUS")) {
    cpu_set_t all;
    memset(&all, 0xff, sizeof all);
    sched_setaffinity(0, sizeof all, &all);
  }
  int r = s->open(ctx, c, opts);
  if (r < 0 || !c || !s->is_decoder(c) || strstr(c->name, "v4l2m2m")) return r;
  const char *hwname = c->id == AV_CODEC_ID_H264 ? "h264_v4l2m2m" : c->id == AV_CODEC_ID_HEVC ? "hevc_v4l2m2m"
                       : c->id == AV_CODEC_ID_VP9 ? "vp9_v4l2m2m" : NULL;
  if (!hwname || (s->bundled && c->id != AV_CODEC_ID_VP9)) return r;
  struct slot *h = hw_slot(s);
  const AVCodec *hw = h ? h->by_name(hwname) : NULL;
  if (!hw) { LOG("%s stays in software (no matching system FFmpeg)\n", c->name); return r; }
  if (too_much(ctx)) { LOG("%s %dx%d stays in software\n", c->name, ctx->width, ctx->height); return r; }
  struct proxy n = {.outer = ctx, .hw = hw, .h = h, .par = h->par_alloc()};
  if (n.par && s->bundled) {
    n.par->codec_type = AVMEDIA_TYPE_VIDEO;
    n.par->codec_id = c->id;
    n.par->width = ctx->width;
    n.par->height = ctx->height;
  }
  if (!n.par || (!s->bundled && s->par_from_ctx(n.par, ctx) < 0) || !(n.inner = open_inner(&n))) {
    h->par_free(&n.par);
    LOG("%s stays in software\n", c->name);
    return r;
  }
  pthread_mutex_lock(&lock);
  int i;
  for (i = 0; i < NPROXY && proxies[i].outer; i++) {}
  if (i < NPROXY) proxies[i] = n;
  pthread_mutex_unlock(&lock);
  if (i == NPROXY) { h->free_ctx(&n.inner); h->par_free(&n.par); return r; }
  LOG("%s -> %s\n", c->name, hw->name);
  return r;
}

static void clear_q(struct slot *s, struct proxy *p) {
  for (int i = 0; i < p->nq; i++) s->pkt_free(&p->q[i]);
  p->nq = 0;
}

static int add_q(struct slot *s, struct proxy *p, const AVPacket *pkt) {
  AVPacket *c = p->nq < (int)(sizeof p->q / sizeof p->q[0]) ? s->pkt_alloc() : NULL;
  if (!c || p->h->pkt_ref(c, pkt) < 0) { if (c) s->pkt_free(&c); return AVERROR(ENOMEM); }
  p->q[p->nq++] = c;
  return 0;
}

// Ends hardware decoding for this context: Firefox's own (software) decoder takes over.
static void drop_proxy(struct slot *s, struct proxy *p) {
  if (p->inner) p->h->free_ctx(&p->inner);
  clear_q(s, p);
  p->h->par_free(&p->par);
  pthread_mutex_lock(&lock);
  memset(p, 0, sizeof *p);
  pthread_mutex_unlock(&lock);
}

// Highest frame rate sent to the hardware decoder. Firefox decodes one frame at a time, waiting for each, and the
// hardware path's latency caps that at about 50 frames per second; faster video plays better in software.
static int max_fps(void) {
  static int m;
  if (!m) { const char *e = getenv("ARCHPAD_FF_HWDEC_MAXFPS"); m = e ? atoi(e) : 40; if (m <= 0) m = 1000; }
  return m;
}

// The hardware cannot go on (no memory for one more video, a stream it refuses): Firefox's own decoder gets everything
// since the last key frame that has not given a picture yet. No packet is lost, so the picture is right from the start.
static void take_over(struct proxy *p, const char *why) {
  LOG("%s: software decoder takes over (%d packets)\n", why, p->nq);
  if (p->inner) p->h->free_ctx(&p->inner);
  p->sw = p->decided = 1;
}

// FFmpeg does not report a stream the decoder refuses, it only stays silent.
#define SILENT 28

static int send_w(struct slot *s, AVCodecContext *ctx, const AVPacket *pkt) {
  struct proxy *p = find_proxy(ctx);
  int data = pkt && pkt->size, r = 0;
  if (!p) return s->send(ctx, pkt);
  if (p->sw || !p->decided) {
    if (data) r = add_q(s, p, pkt); else p->drain = 1;
    if (r < 0 || p->sw || (p->nq < 2 && !p->drain)) return r;
    // The first two packets were held to measure the frame rate (times in microseconds).
    int64_t step = 0;
    if (p->nq == 2) {
      int64_t a = p->q[0]->dts != AV_NOPTS_VALUE ? p->q[0]->dts : p->q[0]->pts;
      int64_t b = p->q[1]->dts != AV_NOPTS_VALUE ? p->q[1]->dts : p->q[1]->pts;
      step = b - a;
      LOG("frame step %lld us\n", (long long)step);
    }
    p->decided = 1;
    // VP9 says in the frame header whether it has more than 8 bits or other colour formats (profile 1 to 3).
    if (p->hw->id == AV_CODEC_ID_VP9 && p->nq && (p->q[0]->data[0] & 0x30)) { take_over(p, "VP9 profile"); return 0; }
    if (step > 0 && step * max_fps() < 1000000) { take_over(p, "too fast"); return 0; }
    for (int i = 0; i < p->nq && r >= 0; i++) r = p->inner ? p->h->send(p->inner, p->q[i]) : AVERROR(EINVAL);
    if (r >= 0 && p->drain) r = p->h->send(p->inner, NULL);
    if (r < 0) take_over(p, "cannot start"); else p->drain = 0;
    return 0;
  }
  r = p->inner ? p->h->send(p->inner, pkt) : AVERROR(EINVAL);
  if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return r;
  if (r < 0) {
    LOG("send %s -> %d\n", data ? "packet" : "drain", r);
    take_over(p, "send failed");
    if (data) return add_q(s, p, pkt);
    p->drain = 1;
  } else if (data && !p->got) {
    if ((r = add_q(s, p, pkt)) < 0) return r;
    if (p->nq > SILENT) take_over(p, "no frames");
  }
  return 0;
}

// Software after take_over(): it takes a few packets at a time, so they go in whenever it has no frame to give.
static int receive_sw(struct slot *s, AVCodecContext *ctx, struct proxy *p, AVFrame *f) {
  for (;;) {
    int r = s->receive(ctx, f);
    if (r != AVERROR(EAGAIN)) return r;
    if (p->nq) {
      r = s->send(ctx, p->q[0]);
      if (r == AVERROR(EAGAIN)) return r;
      s->pkt_free(&p->q[0]);
      memmove(p->q, p->q + 1, --p->nq * sizeof p->q[0]);
      if (r < 0) return r;
    } else if (p->drain) {
      p->drain = 0;
      if ((r = s->send(ctx, NULL)) < 0) return r;
    } else {
      drop_proxy(s, p);   // all handed over: from now on Firefox talks to its decoder directly
      return AVERROR(EAGAIN);
    }
  }
}

static int receive_w(struct slot *s, AVCodecContext *ctx, AVFrame *f) {
  struct proxy *p = find_proxy(ctx);
  if (!p) return s->receive(ctx, f);
  if (p->sw) return receive_sw(s, ctx, p, f);
  if (!p->decided) return AVERROR(EAGAIN);   // still holding the first packets
  int r = AVERROR(EINVAL);
  if (p->inner && !s->bundled) r = s->receive(p->inner, f);
  else if (p->inner) {
    _Alignas(64) char room[4 * sizeof(AVFrame)] = {0};
    AVFrame *t = (AVFrame *)room;  // receive() sets it up; frame_move() leaves nothing in it
    r = p->h->receive(p->inner, t);
    if (r >= 0) s->frame_move(f, t);
  }
  if (r == AVERROR(EAGAIN) || (r == AVERROR_EOF && !p->nq)) return r;
  if (r < 0) {
    p->drain = r == AVERROR_EOF;             // a stream that ended without a single frame
    LOG("receive -> %d\n", r);
    take_over(p, "no frame");
    return receive_sw(s, ctx, p, f);
  }
  if (!p->got) { p->got = 1; clear_q(s, p); }
  // Durations: the spacing between the last two frame times (ignoring jumps), else 1/30 s.
  if (f->duration <= 0 && f->pts != AV_NOPTS_VALUE) {
    int64_t d = p->last_pts != AV_NOPTS_VALUE ? f->pts - p->last_pts : 0;
    if (d > 0 && d < 1000000) p->step = d;
    p->last_pts = f->pts;
    f->duration = p->step > 0 ? p->step : 33333;
  }
  // Keep Firefox's context in step with the stream (it may look at the size and format).
  ctx->width = p->inner->width;
  ctx->height = p->inner->height;
  ctx->coded_width = p->inner->coded_width;
  ctx->coded_height = p->inner->coded_height;
  ctx->pix_fmt = p->inner->pix_fmt;
  return r;
}

static void flush_w(struct slot *s, AVCodecContext *ctx) {
  s->flush(ctx);
  struct proxy *p = find_proxy(ctx);
  if (!p) return;
  if (p->sw) { drop_proxy(s, p); return; }
  clear_q(s, p);
  p->got = p->drain = 0;
  if (p->inner) p->h->free_ctx(&p->inner);
  p->inner = open_inner(p);
  LOG("flush: new %s decoder%s\n", p->hw->name, p->inner ? "" : " failed to open");
}

static void free_w(struct slot *s, AVCodecContext **pctx) {
  struct proxy *p = pctx ? find_proxy(*pctx) : NULL;
  if (p) drop_proxy(s, p);
  s->free_ctx(pctx);
}

/* ---- dlsym ---- */
#define WRAPPERS(n)                                                                                                \
  static int open_##n(AVCodecContext *x, const AVCodec *c, AVDictionary **o) { return open_w(&slots[n], x, c, o); } \
  static int send_##n(AVCodecContext *x, const AVPacket *p) { return send_w(&slots[n], x, p); }                     \
  static int receive_##n(AVCodecContext *x, AVFrame *f) { return receive_w(&slots[n], x, f); }                     \
  static void flush_##n(AVCodecContext *x) { flush_w(&slots[n], x); }                                              \
  static void free_##n(AVCodecContext **x) { free_w(&slots[n], x); }
WRAPPERS(0) WRAPPERS(1) WRAPPERS(2) WRAPPERS(3)
static const struct { const char *sym; void *fn[NSLOT]; } wrapped[] = {
    {"avcodec_open2", {open_0, open_1, open_2, open_3}},
    {"avcodec_send_packet", {send_0, send_1, send_2, send_3}},
    {"avcodec_receive_frame", {receive_0, receive_1, receive_2, receive_3}},
    {"avcodec_flush_buffers", {flush_0, flush_1, flush_2, flush_3}},
    {"avcodec_free_context", {free_0, free_1, free_2, free_3}},
};
#define NWRAPPED (int)(sizeof wrapped / sizeof wrapped[0])

__attribute__((noinline)) static void *wrap(void *handle, const char *sym, int which) {
  void *p = real_dlsym(handle, sym);
  if (!p) return p;
  struct slot *s = slot_for(handle);
  if (!s) return p;
  LOG("wrapping %s (slot %d)\n", sym, (int)(s - slots));
  return wrapped[which].fn[s - slots];
}

// Everything not wrapped goes to glibc's dlsym as a tail call, so glibc still sees the original caller's return
// address (it needs it for RTLD_NEXT / RTLD_DEFAULT lookups, which libmtk-v4l2-shim and Firefox's sandbox use).
void *dlsym(void *handle, const char *sym) {
  pthread_once(&once, init);
  if (enabled && handle != RTLD_NEXT && handle != RTLD_DEFAULT && sym[0] == 'a' && sym[1] == 'v' && sym[2] == 'c')
    for (int i = 0; i < NWRAPPED; i++)
      if (!strcmp(sym, wrapped[i].sym)) return wrap(handle, sym, i);
  return real_dlsym(handle, sym);
}
