#include "backends.hpp"
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/buffer/meta.h>
#include <math.h>
#include <stdlib.h>

struct PipeWireFrames final : NativeResource {
  GMutex lock{};
  GCond changed{};
  Image latest{};
  std::atomic_bool dead{};

  bool grab(Image *im, std::stop_token stop) {
    std::stop_callback wake(stop, [this] { g_cond_signal(&changed); });
    g_mutex_lock(&lock);
    double requested = now_ms();
    gint64 until = g_get_monotonic_time() + 300000;
    while (!stop.stop_requested() && !dead && latest.at < requested &&
           g_cond_wait_until(&changed, &lock, until)) {
    }
    bool ok = !stop.stop_requested() && !dead && latest.pixels && latest.at > requested - 4500;
    if (ok) {
      im->w = latest.w;
      im->h = latest.h;
      im->at = latest.at;
      im->stride = latest.stride;
      im->format = latest.format;
      im->copy(latest.pixels.get(), (size_t)im->stride * im->h);
    }
    g_mutex_unlock(&lock);
    return ok;
  }
  ~PipeWireFrames() {
    g_cond_clear(&changed);
    g_mutex_clear(&lock);
  }
};

struct PipeWire::Stream : NativeResource {
  DesktopContext &owner;
  DesktopState &app;
  explicit Stream(DesktopContext &ctx) : owner(ctx), app(ctx.state) {}
  struct pw_thread_loop *loop{};
  struct pw_context *context{};
  struct pw_core *core{};
  struct pw_stream *stream{};
  struct spa_hook listener{};
  struct spa_video_info_raw format{};
  std::shared_ptr<PipeWireFrames> frames = std::make_shared<PipeWireFrames>();
  std::atomic_bool metadata{};
  bool started{}, seen{}, available{};
  int cx{}, cy{}, expected_x{}, expected_y{};
  double expectation{}, moved{};
  void stream_failed(void) {
    g_mutex_lock(&frames->lock);
    frames->dead = true;
    g_cond_broadcast(&frames->changed);
    g_mutex_unlock(&frames->lock);
  }
  void state_changed(enum pw_stream_state old, enum pw_stream_state state, const char *error) {
    if (state == PW_STREAM_STATE_ERROR ||
        (old >= PW_STREAM_STATE_PAUSED && state == PW_STREAM_STATE_UNCONNECTED))
      stream_failed();
  }
  void param(uint32_t id, const struct spa_pod *pod) {
    if (id != SPA_PARAM_Format || !pod)
      return;
    if (spa_format_video_raw_parse(pod, &format) < 0) {
      stream_failed();
      return;
    }
    uint8_t bytes[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(bytes, sizeof bytes);
    const struct spa_pod *params[3];
    params[0] = (const spa_pod *)spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
    params[1] = (const spa_pod *)spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    params[2] = (const spa_pod *)spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
        SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(65536 + (int)sizeof(struct spa_meta_cursor) + 128,
                                 (int)sizeof(struct spa_meta_cursor), 1024 * 1024));
    pw_stream_update_params(stream, params, metadata ? 3 : 2);
  }
  void update(struct spa_buffer *b) {
    int w = format.size.width, h = format.size.height;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384)
      return;
    struct spa_meta_cursor *cursor =
        (spa_meta_cursor *)spa_buffer_find_meta_data(b, SPA_META_Cursor, sizeof *cursor);
    struct spa_meta_header *header =
        (spa_meta_header *)spa_buffer_find_meta_data(b, SPA_META_Header, sizeof *header);
    double now = now_ms();
    if (metadata) {
      available = cursor != NULL;
      if (cursor && cursor->id) {
        int x = lround(cursor->position.x * (double)app.w / w),
            y = lround(cursor->position.y * (double)app.h / h);
        if (seen && (x != cx || y != cy)) {
          if (now <= expectation && abs(x - expected_x) <= 2 && abs(y - expected_y) <= 2)
            expectation = 0;
          else
            moved = now;
        }
        cx = x;
        cy = y;
        seen = true;
      }
    }
    if (!header || header->pts < 0 || !b->n_datas ||
        header->flags & (SPA_META_HEADER_FLAG_CORRUPTED | SPA_META_HEADER_FLAG_GAP))
      return;
    double at = header->pts / 1e6;
    // Never give cached pixels a new timestamp when a cursor-only update arrives.
    if (at > now + 1 || at < now - 5000 || at <= frames->latest.at)
      return;
    struct spa_data *d = b->datas;
    if (!d->data || !d->chunk || !d->chunk->size || d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)
      return;
    int stride = d->chunk->stride;
    if (stride < 4 * w || stride > 65536 || d->chunk->offset > d->maxsize)
      return;
    size_t size = (size_t)stride * h;
    if (size > d->maxsize - d->chunk->offset || size > d->chunk->size)
      return;
    if (frames->latest.pixels && (frames->latest.w != w || frames->latest.h != h)) {
      frames->dead = true;
      return;
    }
    if (llabs((int64_t)w * app.h - (int64_t)h * app.w) > 2LL * MAX(app.w, app.h)) {
      frames->dead = true;
      return;
    }
    frames->latest.pixels.reset(static_cast<uint8_t *>(g_realloc(frames->latest.pixels.release(), size)));
    memcpy(frames->latest.pixels.get(), (uint8_t *)d->data + d->chunk->offset, size);
    frames->latest.w = w;
    frames->latest.h = h;
    frames->latest.stride = stride;
    frames->latest.at = at;
    frames->latest.format =
        (format.format == SPA_VIDEO_FORMAT_BGRx || format.format == SPA_VIDEO_FORMAT_BGRA)
            ? AV_PIX_FMT_BGR0
            : AV_PIX_FMT_RGB0;
  }
  void process() {
    struct pw_buffer *buf;
    while ((buf = pw_stream_dequeue_buffer(stream))) {
      g_mutex_lock(&frames->lock);
      update(buf->buffer);
      g_cond_broadcast(&frames->changed);
      g_mutex_unlock(&frames->lock);
      pw_stream_queue_buffer(stream, buf);
    }
  }
  inline static const struct pw_stream_events events = {
      .version = PW_VERSION_STREAM_EVENTS,
      .state_changed =
          [](void *p, pw_stream_state old, pw_stream_state state, const char *error) {
            static_cast<Stream *>(p)->state_changed(old, state, error);
          },
      .param_changed = [](void *p, uint32_t id,
                          const spa_pod *pod) { static_cast<Stream *>(p)->param(id, pod); },
      .process = [](void *p) { static_cast<Stream *>(p)->process(); }};
  void cursor_expect(int x, int y) {
    if (!metadata)
      return;
    g_mutex_lock(&frames->lock);
    expected_x = x;
    expected_y = y;
    expectation = now_ms() + 300;
    g_mutex_unlock(&frames->lock);
  }
  void cursor_cancel_expectation(void) {
    if (!metadata)
      return;
    g_mutex_lock(&frames->lock);
    expectation = 0;
    g_mutex_unlock(&frames->lock);
  }
  void cursor_update(void) {
    if (!stream)
      return;
    if (frames->dead) {
      owner.revoke_access("PipeWire source closed or changed");
      return;
    }
    if (!metadata)
      return;
    g_mutex_lock(&frames->lock);
    double t = moved;
    moved = 0;
    app.monitor_lost = !available;
    g_mutex_unlock(&frames->lock);
    if (t)
      owner.desktop.activity(MOTION, t, false);
  }
  void pw_open_capture(int fd, uint32_t node) {
    static const auto initialized = [] {
      pw_init(nullptr, nullptr);
      return true;
    }();
    (void)initialized;
    FileDescriptor remote(fd);
    metadata = app.activity == ActivityBackend::Cursor;
    loop = pw_thread_loop_new("sdn-screen", NULL);
    if (!loop || !(context = pw_context_new(pw_thread_loop_get_loop(loop), NULL, 0)) ||
        !(core = pw_context_connect_fd(context, remote.release(), NULL, 0)) ||
        !(stream = pw_stream_new(
              core, "sdn-controls",
              pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", NULL))))
      throw BackendError("Cannot create PipeWire stream");
    pw_stream_add_listener(stream, &listener, &events, this);
    uint8_t bytes[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(bytes, sizeof bytes);
    spa_rectangle size{(unsigned)app.w, (unsigned)app.h}, lo{1, 1}, hi{16384, 16384};
    spa_fraction fps{30, 1}, low{0, 1}, high{120, 1};
    const struct spa_pod *pod = (const spa_pod *)spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                               SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&size, &lo, &hi), SPA_FORMAT_VIDEO_framerate,
        SPA_POD_CHOICE_RANGE_Fraction(&fps, &low, &high));
    if (pw_stream_connect(stream, PW_DIRECTION_INPUT, node,
                          pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), &pod,
                          1) < 0 ||
        pw_thread_loop_start(loop) < 0)
      throw BackendError("Cannot start PipeWire stream");
    started = true;
    gint64 until = g_get_monotonic_time() + 5000000;
    g_mutex_lock(&frames->lock);
    while (!frames->dead && (!frames->latest.pixels || (metadata && !seen)) &&
           g_cond_wait_until(&frames->changed, &frames->lock, until)) {
    }
    bool ok = !frames->dead && frames->latest.pixels;
    bool has_cursor = available && seen;
    if (metadata && !has_cursor && app.auto_activity) {
      metadata = false;
      app.activity = ActivityBackend::Disabled;
    }
    g_mutex_unlock(&frames->lock);
    if (!ok)
      throw BackendError("No valid PipeWire frame with monotonic PTS and mappable pixels");
    if (metadata && !has_cursor)
      throw BackendError("PipeWire cursor metadata unavailable");
  }
  ~Stream() {
    if (started)
      pw_thread_loop_stop(loop);
    if (stream)
      pw_stream_destroy(stream);
    if (core)
      pw_core_disconnect(core);
    if (context)
      pw_context_destroy(context);
    if (loop)
      pw_thread_loop_destroy(loop);
  }
};
PipeWire::PipeWire(DesktopContext &ctx) : stream(std::make_unique<Stream>(ctx)) {
}
PipeWire::~PipeWire() = default;
Grab PipeWire::open(int fd, uint32_t node) {
  stream->pw_open_capture(fd, node);
  return [frames = stream->frames, stop = stream->owner.captureStop.get_token()](Image *im) {
    return frames->grab(im, stop);
  };
}
void PipeWire::poll() {
  stream->cursor_update();
}
void PipeWire::expect(int x, int y) {
  stream->cursor_expect(x, y);
}
void PipeWire::cancelExpectation() {
  stream->cursor_cancel_expectation();
}
