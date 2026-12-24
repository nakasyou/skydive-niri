#include "sdn.h"
#include <libswscale/swscale.h>
#include <x264.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>

/* One frame in flight. Only this worker encodes and writes the video pipe. */
static GThread *worker;
static GAsyncQueue *queue;
static GMutex lock;
static struct {
  uint32_t id;
  double at;
} proofs[64];
static atomic_bool stopping, busy;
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
static bool write_all(const void *bytes, size_t count) {
  const uint8_t *src = bytes;
  while (count && !stopping) {
    ssize_t n = write(3, src, count);
    if (n > 0) {
      src += n;
      count -= n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN) {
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
  if (app.cancelled == id)
    return true;
  struct {
    char magic[4];
    uint32_t id, len, generation;
    double at, ntp;
  } header = {{'S', 'D', 'N', '1'}, id, len, app.generation, im->at, ntp_ms() - llround(now_ms() - im->at)};
  _Static_assert(sizeof header == 32, "unexpected header layout");
  unsigned slot = id % G_N_ELEMENTS(proofs);
  g_mutex_lock(&lock);
  proofs[slot].id = id;
  proofs[slot].at = im->at;
  g_mutex_unlock(&lock);
  return write_all(&header, sizeof header) && write_all(nal[0].p_payload, len);
}
static void *frame_loop(void *unused) {
  while (!stopping) {
    unsigned id = GPOINTER_TO_UINT(g_async_queue_pop(queue));
    if (!id || stopping)
      break;
    Image im = {0};
    bool ok = grab(&im) && encode(id, &im);
    g_free(im.pixels);
    busy = false;
    if (!ok && !stopping && app.cancelled != id) {
      Json *o = json_object_new_object();
      put(o, "error", "No valid frame from selected output");
      response(id, o);
    }
  }
  return NULL;
}
bool capture_request(unsigned id) {
  if (!worker || atomic_exchange(&busy, true))
    FAIL("Capture already pending");
  g_async_queue_push(queue, GUINT_TO_POINTER(id));
  return true;
}
bool capture_open(void) {
  const char *scale = g_getenv("SDN_VIDEO_SCALE");
  if (scale && !eq(scale, "0.25") && !eq(scale, "0.375") && !eq(scale, "0.5") &&
      !eq(scale, "0.625") && !eq(scale, "0.75") && !eq(scale, "1.0"))
    FAIL("Invalid SDN_VIDEO_SCALE");
  const char *limit = scale ? NULL : g_getenv("SDN_VIDEO_CAP");
  guint64 cap = 1280;
  if (limit && !g_ascii_string_to_unsigned(limit, 10, 1280, 3840, &cap, NULL))
    FAIL("SDN_VIDEO_CAP must be an integer from 1280 to 3840");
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
  // The selected display is authoritative, even if the tray saw another size.
  double edge = MAX(app.w, app.h);
  double factor = MIN(1., cap / edge);
  const int pixels = 3840 * 1080;
  if (scale) {
    // Keep smaller desktops native and avoid shrinking below the CLI baseline.
    double requested = g_ascii_strtod(scale, NULL);
    double floor_scale = MAX(1280. / edge, 360. / MIN(app.w, app.h));
    factor = edge <= 1920 ? 1. : MIN(1., MAX(requested, floor_scale));
    factor = MIN(factor, 3840. / edge);
  }
  double area_limit = sqrt((double)pixels / (app.w * app.h));
  factor = MIN(factor, area_limit);
  app.video_w = MIN(app.w & ~1, MAX(2, 2 * (int)round(app.w * factor / 2)));
  app.video_h = MIN(app.h & ~1, MAX(2, 2 * (int)round(app.h * factor / 2)));
  // Nearest-even rounding can cross the pixel budget by a partial row.
  if (app.video_w * app.video_h > pixels) {
    if (app.video_w >= app.video_h)
      app.video_h = (pixels / app.video_w) & ~1;
    else
      app.video_w = (pixels / app.video_h) & ~1;
  }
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
  // Use the actual encoder level for SDP, including frame rate constraints.
  x264_encoder_parameters(encoder, &p);
  app.h264_level = p.i_level_idc;
  if (fcntl(3, F_SETFL, O_NONBLOCK) < 0)
    FAIL("Missing video pipe");
  queue = g_async_queue_new();
  worker = g_thread_new("sdn-video", frame_loop, NULL);
  return true;
}
void capture_close(void) {
  stopping = true;
  if (worker) {
    g_async_queue_push(queue, GUINT_TO_POINTER(1));
    g_thread_join(worker);
    g_async_queue_unref(queue);
  }
  if (encoder) {
    x264_encoder_close(encoder);
    x264_picture_clean(&pic);
  }
  sws_freeContext(scale);
  pw_finish();
  kms_close();
}
