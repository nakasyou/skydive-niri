// Synthetic monitor for the private PipeWire test instance.
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/buffer/meta.h>
#include <time.h>

static struct pw_stream *stream;
static uint32_t seq;
static void process(void *unused) {
  struct pw_buffer *p = pw_stream_dequeue_buffer(stream);
  if (!p)
    return;
  struct spa_buffer *buf = p->buffer;
  struct spa_meta_header *header =
      static_cast<spa_meta_header *>(spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof *header));
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (header)
    *header = (struct spa_meta_header){.pts = now.tv_sec * 1000000000LL + now.tv_nsec, .seq = ++seq};
  struct spa_meta_cursor *cursor =
      static_cast<spa_meta_cursor *>(spa_buffer_find_meta_data(buf, SPA_META_Cursor, sizeof *cursor));
  if (cursor) {
    *cursor = (struct spa_meta_cursor){.id = 1, .position = {100, 180}};
    if (access("cursor-moved", F_OK) == 0)
      cursor->position = SPA_POINT(320, 180);
    else if (access("cursor-echo", F_OK) == 0)
      cursor->position = SPA_POINT(200, 150);
  }
  struct spa_data *data = buf->datas;
  if (data->data && data->maxsize >= 640 * 360 * 4) {
    memset(data->data, seq, 640 * 360 * 4);
    *data->chunk = (struct spa_chunk){.size = 640 * 360 * 4, .stride = 640 * 4};
  }
  pw_stream_queue_buffer(stream, p);
}
static void param(void *unused, uint32_t id, const struct spa_pod *param) {
  if (!param || id != SPA_PARAM_Format)
    return;
  uint8_t bytes[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(bytes, sizeof bytes);
  const struct spa_pod *params[] = {
      (const spa_pod *)spa_pod_builder_add_object(
          &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(4),
          SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size, SPA_POD_Int(640 * 360 * 4),
          SPA_PARAM_BUFFERS_stride, SPA_POD_Int(640 * 4)),
      (const spa_pod *)spa_pod_builder_add_object(
          &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
          SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header))),
      (const spa_pod *)spa_pod_builder_add_object(
          &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
          SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_cursor)))};
  pw_stream_update_params(stream, params, 3);
}
static const struct pw_stream_events events = {
    .version = PW_VERSION_STREAM_EVENTS, .param_changed = param, .process = process};
static void tick(void *unused, uint64_t n) {
  pw_stream_trigger_process(stream);
}
int main(void) {
  if (!getenv("SDN_TEST_DIR") || chdir(getenv("SDN_TEST_DIR")))
    return 1;
  pw_init(NULL, NULL);
  struct pw_main_loop *main = pw_main_loop_new(NULL);
  struct pw_loop *loop = pw_main_loop_get_loop(main);
  struct pw_properties *props =
      pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_NODE_NAME, "mock-screen", NULL);
  stream = pw_stream_new_simple(loop, "mock-screen", props, &events, NULL);
  uint8_t bytes[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(bytes, sizeof bytes);
  struct spa_video_info_raw raw = {
      .format = SPA_VIDEO_FORMAT_BGRx, .size = {640, 360}, .framerate = {30, 1}};
  const struct spa_pod *fmt = spa_format_video_raw_build(&b, SPA_PARAM_EnumFormat, &raw);
  if (pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                        pw_stream_flags(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS), &fmt, 1) < 0)
    return 1;
  struct spa_source *timer = pw_loop_add_timer(loop, tick, NULL);
  struct timespec interval = {.tv_nsec = 33333333};
  pw_loop_update_timer(loop, timer, &interval, &interval, false);
  pw_main_loop_run(main);
}
