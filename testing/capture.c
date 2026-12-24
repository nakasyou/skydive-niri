// Offline capture worker regression. Use the real encoder and pipe, no desktop.
#include "../native/desktop/sdn.h"
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>

static GAsyncQueue *events, *resume;
static void checkpoint(unsigned stage) {
  g_async_queue_push(events, GUINT_TO_POINTER(stage));
  g_async_queue_pop(resume);
}
static void wait_for(unsigned stage) {
  assert(GPOINTER_TO_UINT(g_async_queue_timeout_pop(events, 3000000)) == stage);
}
static void proceed(void) { g_async_queue_push(resume, GUINT_TO_POINTER(1)); }

// Link the production capture.o with wrappers only in this test executable.
void __real_g_free(void *);
ssize_t __real_write(int, const void *, size_t);
static _Thread_local void *first_pixels;
void __wrap_g_free(void *p) {
  if (p && p == first_pixels) {
    first_pixels = NULL;
    checkpoint(2); // full payload readable, worker still cleaning up
  }
  __real_g_free(p);
}
// Force short payload writes and pause after publishing one header.
ssize_t __wrap_write(int fd, const void *bytes, size_t n) {
  bool header = n == 32 && !memcmp(bytes, "SDN1", 4);
  ssize_t result = __real_write(fd, bytes, header ? n : MIN(n, 73));
  if (header && result == 32) {
    unsigned id;
    memcpy(&id, (const char *)bytes + 4, 4);
    if (id == 8) checkpoint(8);
  }
  if (result < 0 && errno == EAGAIN && header) {
    g_async_queue_push(events, GUINT_TO_POINTER(10));
    errno = EAGAIN;
  }
  return result;
}

Session app = {.generation = 42, .capture = "pipewire"};
char error_text[256];
bool portal_open(void) { app.w = app.h = 32; return true; }
bool pw_grab(Image *im) {
  static unsigned grabs;
  ++grabs;
  if (grabs == 1 || grabs == 3) checkpoint(grabs);
  if (grabs == 5) return false;
  *im = (Image){g_malloc0(32 * 32 * 4), 32, 32, 128, AV_PIX_FMT_BGRA, now_ms()};
  if (grabs == 1) first_pixels = im->pixels;
  return true;
}
void pw_finish(void) {}
void kms_close(void) {}
bool kms_open(void) { abort(); }
bool x_open_capture(void) { abort(); }
bool wl_open_capture(void) { abort(); }
bool kms_grab(Image *im) { abort(); }
bool x_grab(Image *im) { abort(); }
bool wl_grab(Image *im) { abort(); }
void response(unsigned id, Json *o) {
  assert(id == 6 && get(o, "error"));
  json_object_put(o);
  checkpoint(6);
}

static int reader;
static void receive(void *bytes, size_t n) {
  while (n) {
    ssize_t got = read(reader, bytes, n);
    assert(got > 0);
    bytes = (char *)bytes + got;
    n -= got;
  }
}
static void frame(unsigned expected) {
  struct { char magic[4]; uint32_t id, len, generation; double at, ntp; } h;
  receive(&h, 32);
  assert(!memcmp(h.magic, "SDN1", 4) && h.id == expected && h.generation == 42);
  assert(h.len >= 4 && h.len <= 16 * 1024 * 1024);
  char *data = g_malloc(h.len);
  receive(data, h.len);
  assert(!memcmp(data, "\0\0\0\1", 4));
  g_free(data);
  double at;
  if (expected == 8)
    assert(!capture_proof(expected, &at)); // cancelled during publication
  else
    assert(capture_proof(expected, &at) && at == h.at);
}
int main(void) {
  alarm(15);
  int p[2];
  assert(pipe(p) == 0);
  reader = fcntl(p[0], F_DUPFD, 4);
  assert(reader >= 4);
  close(p[0]);
  assert(dup2(p[1], 3) == 3);
  if (p[1] != 3) close(p[1]);
  events = g_async_queue_new();
  resume = g_async_queue_new();
  assert(!capture_request(1));
  assert(capture_open());
  assert(capture_request(1));
  wait_for(1);
  assert(!capture_request(2)); // genuine overlap while grabbing
  proceed();
  frame(1);
  wait_for(2);
  if (!capture_request(2)) {
    fprintf(stderr, "Frame 1 fully received, request 2 failed: %s\n", error_text);
    return 1;
  }
  assert(!capture_request(3));
  proceed();
  frame(2);
  assert(capture_request(3));
  wait_for(3);
  capture_cancel(3); // inside grab, before publication
  assert(capture_request(4));
  capture_cancel(3); // stale cancellation cannot release 4
  assert(!capture_request(5));
  proceed();
  frame(4);
  assert(capture_request(6)); // forced grab failure
  wait_for(6);
  assert(capture_request(7));
  proceed();
  frame(7);

  assert(capture_request(8));
  wait_for(8);
  assert(!capture_request(9)); // header alone is not completion
  capture_cancel(8);
  assert(capture_request(9));
  proceed();
  frame(8);
  frame(9);
  for (unsigned id = 10; id < 110; ++id) {
    assert(capture_request(id));
    frame(id);
  }

  // A full video pipe must not block cancellation or shutdown.
  char pad[4096] = {0};
  while (__real_write(3, pad, sizeof pad) > 0) {}
  assert(errno == EAGAIN);
  assert(capture_request(110));
  wait_for(10);
  assert(!capture_request(111));
  capture_cancel(110);
  assert(capture_request(111));
  capture_close();
  assert(!capture_request(112));
  close(3);
  close(reader);
  g_async_queue_unref(events);
  g_async_queue_unref(resume);
  puts("Capture handoff, cancellation, failure recovery, 100 rapid frames and shutdown passed");
  return 0;
}
