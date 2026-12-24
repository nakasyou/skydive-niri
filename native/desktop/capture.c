#include "sdn.h"
#include <libswscale/swscale.h>
#include <x264.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>

/* One frame in flight. Only this worker encodes and writes the video pipe. */
static GThread *worker;
static GCond requested;
static unsigned pending; // protected by lock, zero when idle
static GMutex lock;
static struct {
  uint32_t id;
  double at;
} proofs[64];
static atomic_bool stopping;
static bool (*grab)(Image *);
static x264_t *encoder;
static x264_picture_t pic;
static struct SwsContext *scale;
static int64_t pts;

bool capture_proof(unsigned id, double *at) {
  unsigned i = id % G_N_ELEMENTS(proofs);
  g_mutex_lock(&lock);
  bool ok = id && proofs[i].id == id;
  *at = proofs[i].at;
  g_mutex_unlock(&lock);
  return ok && *at <= now_ms() && now_ms() - *at <= 5000;
}
static bool write_all(const void *bytes, size_t count, unsigned id, double at) {
  const uint8_t *src = bytes;
  while (count && !stopping) {
    // A reader can request the next frame as soon as write returns. Serialize
    // admission with the final nonblocking write, never with poll or encoding.
    if (id)
      g_mutex_lock(&lock);
    ssize_t n = write(3, src, count);
    int err = errno;
    if (id) {
      if (n == (ssize_t)count && pending == id) {
        unsigned slot = id % G_N_ELEMENTS(proofs);
        proofs[slot].id = id;
        proofs[slot].at = at;
        pending = 0;
      }
      g_mutex_unlock(&lock);
    }
    if (n > 0) {
      src += n;
      count -= n;
      continue;
    }
    if (n < 0 && err == EINTR)
      continue;
    if (n < 0 && err == EAGAIN) {
      struct pollfd p = {.fd = 3, .events = POLLOUT};
      poll(&p, 1, 50);
      continue;
    }
    return false;
  }
  return count == 0;
}
static bool encode(unsigned id, Image *im) {
  if (!im->pixels || im->w <= 0 || im->h <= 0 || im->w > 16384 || im->h > 16384 || !isfinite(im->at))
    return false;
  scale = sws_getCachedContext(scale, im->w, im->h, im->format, app.video_w, app.video_h,
                               AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, NULL, NULL, NULL);
  const uint8_t *src[] = {im->pixels, NULL, NULL, NULL};
  int strides[] = {im->stride, 0, 0, 0};
  if (!scale || sws_scale(scale, src, strides, 0, im->h, pic.img.plane, pic.img.i_stride) != app.video_h)
    return false;
  x264_nal_t *nal;
  int count = 0;
  x264_picture_t out;
  pic.i_pts = pts++;
  pic.i_type = X264_TYPE_IDR;
  int len = x264_encoder_encode(encoder, &nal, &count, &pic, &out);
  if (len <= 0 || len > 16 * 1024 * 1024 || count <= 0)
    return false;
  g_mutex_lock(&lock);
  bool cancelled = pending != id;
  g_mutex_unlock(&lock);
  if (cancelled)
    return true;
  struct {
    char magic[4];
    uint32_t id, len, generation;
    double at, ntp;
  } header = {{'S', 'D', 'N', '1'}, id, len, app.generation, im->at, ntp_ms() - llround(now_ms() - im->at)};
  _Static_assert(sizeof header == 32, "unexpected header layout");
  // Once publication starts, finish even a cancelled frame to keep fd 3 aligned.
  return write_all(&header, sizeof header, 0, 0) && write_all(nal[0].p_payload, len, id, im->at);
}
static void *frame_loop(void *unused) {
  for (;;) {
    g_mutex_lock(&lock);
    while (!pending && !stopping)
      g_cond_wait(&requested, &lock);
    unsigned id = pending;
    g_mutex_unlock(&lock);
    if (stopping)
      break;
    Image im = {0};
    bool ok = grab(&im) && encode(id, &im);
    g_free(im.pixels);
    if (!ok) {
      g_mutex_lock(&lock);
      bool report = pending == id && !stopping;
      if (report)
        pending = 0;
      g_mutex_unlock(&lock);
      if (report) {
        Json *o = json_object_new_object();
        put(o, "error", "No valid frame from selected output");
        response(id, o);
      }
    }
  }
  return NULL;
}
void capture_cancel(unsigned id) {
  g_mutex_lock(&lock);
  if (pending == id)
    pending = 0;
  g_mutex_unlock(&lock);
}
bool capture_request(unsigned id) {
  if (!worker || stopping)
    FAIL("Capture worker unavailable");
  g_mutex_lock(&lock);
  if (pending) {
    g_mutex_unlock(&lock);
    FAIL("Capture already pending");
  }
  pending = id;
  g_cond_signal(&requested);
  g_mutex_unlock(&lock);
  return true;
}
bool capture_open(void) {
  if (eq(app.capture, "pipewire")) {
    if (!portal_open())
      return false;
    grab = pw_grab;
  } else if (eq(app.capture, "x11")) {
    if (!x_open_capture())
      return false;
    grab = x_grab;
  } else if (eq(app.capture, "drm")) {
    if (!kms_open())
      return false;
    grab = kms_grab;
  } else if (eq(app.capture, "ext-image-copy") || eq(app.capture, "wlr-screencopy")) {
    if (!wl_open_capture())
      return false;
    grab = wl_grab;
  } else
    FAIL("Unknown capture backend");
  if (app.w < 2 || app.h < 2 || app.w > 16384 || app.h > 16384)
    FAIL("Invalid display dimensions");
  double factor = MIN(1280. / app.w, 1280. / app.h);
  app.video_w = MAX(2, 2 * (int)round(app.w * factor / 2));
  app.video_h = MAX(2, 2 * (int)round(app.h * factor / 2));
  x264_param_t p;
  x264_param_default_preset(&p, "ultrafast", "zerolatency");
  p.i_width = app.video_w;
  p.i_height = app.video_h;
  p.i_csp = X264_CSP_I420;
  p.i_threads = 1;
  p.i_keyint_max = 1;
  p.b_repeat_headers = 1;
  p.b_annexb = 1;
  p.rc.i_rc_method = X264_RC_CRF;
  p.rc.f_rf_constant = 28;
  p.i_log_level = X264_LOG_ERROR;
  x264_param_apply_profile(&p, "baseline");
  encoder = x264_encoder_open(&p);
  if (!encoder || x264_picture_alloc(&pic, X264_CSP_I420, app.video_w, app.video_h) < 0)
    FAIL("Cannot initialize H.264");
  if (fcntl(3, F_SETFL, O_NONBLOCK) < 0)
    FAIL("Missing video pipe");
  worker = g_thread_new("sdn-video", frame_loop, NULL);
  return true;
}
void capture_close(void) {
  g_mutex_lock(&lock);
  stopping = true;
  pending = 0;
  g_cond_signal(&requested);
  g_mutex_unlock(&lock);
  if (worker) {
    g_thread_join(worker);
    worker = NULL;
  }
  if (encoder) {
    x264_encoder_close(encoder);
    x264_picture_clean(&pic);
  }
  sws_freeContext(scale);
  pw_finish();
  kms_close();
}
