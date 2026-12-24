#include "sdn.h"
#include <signal.h>
#include <errno.h>

Session app;
char error_text[256];
const char *unsupported;

void offer(Json *caps, const char *role, const char *name) {
  json_object_array_add(get(caps, role), json_object_new_string(name));
}
void response(unsigned id, Json *obj) {
  integer(obj, "id", id);
  integer(obj, "generation", app.generation);
  flockfile(stdout);
  puts(json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN));
  fflush(stdout);
  funlockfile(stdout);
  json_object_put(obj);
}
void failure(unsigned id, const char *msg) {
  Json *o = json_object_new_object();
  put(o, "error", msg);
  if (unsupported)
    put(o, "unsupported", unsupported);
  response(id, o);
}
static void event(const char *kind, double at, bool held, const char *reason) {
  Json *o = json_object_new_object();
  put(o, "kind", kind);
  json_object_object_add(o, "at", json_object_new_double(at));
  json_object_object_add(o, "held", json_object_new_boolean(held));
  if (reason)
    put(o, "reason", reason);
  response(0, o);
}
void revoke_access(const char *reason) {
  if (app.quit)
    return;
  app.quit = true;
  event("revoked", now_ms(), false, reason);
}
void availability(void) {
  bool paused = app.monitor_lost || app.input_lost;
  if (!app.open || paused == app.paused)
    return;
  app.paused = paused;
  release_all();
  double t = now_ms();
  for (int i = 0; i < 3; i++) {
    app.after[i] = t;
    app.held[i] = false;
  }
  event(paused ? "lost" : "restored", t, false, paused ? "Waiting for devices" : "Devices available");
}
void activity(int kind, double at, bool held) {
  if (app.paused || !app.open || app.quit)
    return;
  static const char *names[] = {"pointer", "keyboard", "click"};
  app.held[kind] = held;
  for (int i = 0; i < 3; i++)
    if (kind == CLICK || i == CLICK || (i == KEYBOARD && kind == KEYBOARD) || eq(app.activity, "cursor"))
      app.after[i] = MAX(app.after[i], at);
  if (kind != MOTION || button_held() || eq(app.activity, "cursor"))
    release_all();
  event(names[kind], at, held, NULL);
}

static void probe(unsigned id) {
  Json *o = json_object_new_object(), *caps = json_object_new_object();
  json_object_object_add(o, "caps", caps);
  const char *roles[] = {"capture", "input", "activity", "overlay"};
  for (unsigned i = 0; i < G_N_ELEMENTS(roles); i++)
    json_object_object_add(caps, roles[i], json_object_new_array());
  offer(caps, "activity", "none");
  if (getenv("WAYLAND_DISPLAY")) {
    probe_wayland(caps);
    probe_portal(caps);
  }
  probe_x(caps);
  probe_devices(caps);
  probe_drm(caps);
  response(id, o);
}
static bool open_session(Json *m, unsigned id) {
  if (app.open)
    FAIL("Already open");
#define OPTION(k) g_strlcpy(app.k, str(m, #k), sizeof app.k)
  OPTION(capture);
  OPTION(input);
  OPTION(activity);
  OPTION(overlay);
  app.auto_input = num(m, "autoInput");
  app.auto_activity = num(m, "autoActivity");
  if ((eq(app.capture, "drm") || eq(app.input, "uinput") || eq(app.activity, "evdev")) && !local_active())
    FAIL("Direct access requires the active unlocked local session");
  if (!capture_open() || !input_open() || !monitor_open())
    return false;
  app.px = app.w / 2;
  app.py = app.h / 2;
  Json *o = json_object_new_object(), *d = json_object_new_object(), *s = json_object_new_object();
  Json *l = json_object_new_object(), *p = json_object_new_object();
  json_object_object_add(o, "utf8", json_object_new_boolean(app.utf8));
  put(s, "capture", app.capture);
  put(s, "input", app.input);
  put(s, "overlay", app.overlay);
  put(s, "activity", app.activity);
  put(d, "name", app.name);
  integer(d, "h264Level", app.h264_level);
  integer(d, "output", app.output);
  integer(d, "seat", app.seat);
  integer(d, "x", app.x);
  integer(d, "y", app.y);
  integer(l, "width", app.w);
  integer(l, "height", app.h);
  integer(p, "width", app.video_w);
  integer(p, "height", app.video_h);
  json_object_object_add(d, "logical", l);
  json_object_object_add(d, "picture", p);
  json_object_object_add(o, "display", d);
  json_object_object_add(o, "selected", s);
  app.open = true;
  response(id, o);
  for (int i = KEYBOARD; i <= CLICK; i++)
    if (app.held[i])
      activity(i, now_ms(), true);
  return true;
}
static void command(Json *m) {
  unsigned id = num(m, "id"), gen = num(m, "generation");
  const char *op = str(m, "op");
  if (!gen || !id)
    return;
  if (!app.generation && eq(op, "probe"))
    app.generation = gen;
  if (gen != app.generation)
    return;
  unsupported = NULL;
  error_text[0] = 0;
  if (eq(op, "probe"))
    return probe(id);
  if (eq(op, "open")) {
    if (!open_session(m, id))
      failure(id, error_text);
    return;
  }
  if (eq(op, "cancel")) {
    app.cancelled = id;
    release_all();
    return;
  }
  if (eq(op, "close")) {
    app.quit = true;
    release_all();
  } else if (!app.open)
    return failure(id, "Not open");
  else if (eq(op, "release"))
    release_all();
  else if (eq(op, "capture")) {
    if (!capture_request(id))
      failure(id, error_text);
    return;
  } else if (eq(op, "input")) {
    if (!perform(m)) {
      release_all();
      failure(id, error_text);
      return;
    }
  } else
    return failure(id, "Unknown command");
  response(id, json_object_new_object());
}
static volatile sig_atomic_t interrupted;
static void terminate(int sig) { interrupted = 1; }
int main(void) {
  signal(SIGTERM, terminate);
  signal(SIGINT, terminate);
  signal(SIGPIPE, SIG_IGN);
  GString *line = g_string_new(NULL);
  while (!interrupted && !app.quit) {
    struct pollfd p = {.fd = STDIN_FILENO, .events = POLLIN};
    int r = poll(&p, 1, 5);
    if (r < 0 && errno == EINTR)
      continue;
    if (r < 0 || (p.revents & (POLLHUP | POLLERR) && !(p.revents & POLLIN)))
      break;
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    if (app.open) {
      monitor_check();
      portal_check();
      wl_check();
      cursor_update();
      availability();
    }
    if (app.quit || r == 0)
      continue;
    char buf[8192];
    ssize_t n = read(0, buf, sizeof buf);
    if (n <= 0)
      break;
    for (ssize_t i = 0; i < n && !app.quit; i++) {
      if (buf[i] != '\n') {
        g_string_append_c(line, buf[i]);
        if (line->len > 1048576)
          app.quit = true;
        continue;
      }
      Json *msg = json_tokener_parse(line->str);
      if (!msg) {
        app.quit = true;
        break;
      }
      command(msg);
      json_object_put(msg);
      g_string_truncate(line, 0);
    }
  }
  release_all();
  monitor_close();
  input_close();
  capture_close();
  portal_close();
  wl_finish();
  x_finish();
  g_string_free(line, TRUE);
  return 0;
}
