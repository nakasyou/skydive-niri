#pragma once
#include <gio/gio.h>
#include <json-c/json.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <stdatomic.h>
#include <time.h>
#include <libavutil/pixfmt.h>

typedef struct json_object Json;
static inline Json *get(Json *o, const char *field) { return json_object_object_get(o, field); }
static inline const char *str(Json *o, const char *field) {
  const char *s = json_object_get_string(get(o, field));
  return s ? s : "";
}
static inline int num(Json *o, const char *field) { return json_object_get_int(get(o, field)); }
static inline bool eq(const char *a, const char *b) { return strcmp(a, b) == 0; }
static inline void put(Json *o, const char *key, const char *value) {
  json_object_object_add(o, key, json_object_new_string(value));
}
static inline void integer(Json *o, const char *key, int64_t value) {
  json_object_object_add(o, key, json_object_new_int64(value));
}
static inline double now_ms(void) { return g_get_monotonic_time() / 1000.; }
static inline int64_t ntp_ms(void) { return g_get_real_time() / 1000 + 2208988800000LL; }

enum { MOTION, KEYBOARD, CLICK };
typedef struct {
  int w, h, x, y, video_w, video_h, h264_level;
  uint32_t output, seat;
  char name[160], capture[32], input[32], activity[32], overlay[32];
  bool auto_input, auto_activity;
  unsigned generation;
  bool utf8, single, open, quit, monitor_lost, input_lost, paused;
  double after[3];
  bool held[3];
  int px, py;
  _Atomic unsigned cancelled;
} Session;
extern Session app;
extern char error_text[256];
extern const char *unsupported;
#define FAIL(...)                                                                                          \
  do {                                                                                                     \
    snprintf(error_text, sizeof error_text, __VA_ARGS__);                                                  \
    return false;                                                                                          \
  } while (0)
#define UNSUPPORTED(role, ...)                                                                             \
  do {                                                                                                     \
    unsupported = role;                                                                                    \
    FAIL(__VA_ARGS__);                                                                                     \
  } while (0)
typedef struct {
  uint8_t *pixels;
  int w, h, stride;
  enum AVPixelFormat format;
  double at;
} Image;
void offer(Json *caps, const char *role, const char *name);
void response(unsigned id, Json *obj);
void failure(unsigned id, const char *msg);
void activity(int kind, double at, bool held);
void availability(void);
void revoke_access(const char *reason);
bool capture_open(void);
bool capture_request(unsigned id);
bool capture_proof(unsigned id, double *at);
void capture_close(void);
void probe_x(Json *caps);
void probe_drm(Json *caps);
void probe_wayland(Json *caps);
bool map_output(const char *name);
bool wl_open_capture(void);
bool wl_grab(Image *im);
bool wl_open_input(void);
bool wl_text(const char *s);
bool wl_input(int type, int code, int a, int b);
void wl_check(void);
void wl_finish(void);
bool x_open_capture(void);
bool x_grab(Image *im);
bool x_open_input(void);
bool x_input(int type, int code, int a, int b);
void x_finish(void);
bool kms_open(void);
bool kms_grab(Image *im);
void kms_close(void);
bool pw_open_capture(int fd, uint32_t node);
bool pw_grab(Image *im);
void pw_finish(void);
void cursor_update(void);
void cursor_expect(int x, int y);
void cursor_cancel_expectation(void);
void probe_portal(Json *caps);
bool portal_open(void);
bool portal_text(const char *s);
bool portal_input(int type, int code, int a, int b);
void portal_check(void);
void portal_close(void);
void probe_devices(Json *caps);
bool local_active(void);
bool monitor_open(void);
void monitor_check(void);
void monitor_close(void);
bool input_open(void);
bool perform(Json *msg);
void release_all(void);
void input_close(void);
bool button_held(void);
enum { MOVE, KEY, BUTTON, SCROLL };
