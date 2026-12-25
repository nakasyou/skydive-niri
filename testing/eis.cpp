// Synthetic EIS peer, only accessible inside the private Portal test directory.
#include <libeis.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
int main(void) {
  const char *dir = getenv("SDN_TEST_DIR");
  if (!dir || chdir(dir))
    return 1;
  struct eis *server = eis_new(NULL);
  if (eis_setup_backend_socket(server, "test-eis") < 0)
    return 1;
  enum eis_device_capability caps[] = {EIS_DEVICE_CAP_POINTER_ABSOLUTE, EIS_DEVICE_CAP_BUTTON,
                                       EIS_DEVICE_CAP_SCROLL, EIS_DEVICE_CAP_KEYBOARD};
  struct eis_device *keys = NULL;
  bool mapped = false;
  long resume = 0;
  while (true) {
    struct pollfd p = {.fd = eis_get_fd(server), .events = POLLIN};
    poll(&p, 1, 10);
    if (resume && now() >= resume) {
      eis_device_resume(keys);
      resume = 0;
    }
    eis_dispatch(server);
    struct eis_event *e;
    while ((e = eis_get_event(server))) {
      switch (eis_event_get_type(e)) {
      case EIS_EVENT_CLIENT_CONNECT: {
        struct eis_client *client = eis_event_get_client(e);
        eis_client_connect(client);
        struct eis_seat *s = eis_client_new_seat(client, "fixture");
        for (int i = 0; i < 4; i++)
          eis_seat_configure_capability(s, caps[i]);
        eis_seat_add(s);
        break;
      }
      case EIS_EVENT_SEAT_BIND: {
        if (keys)
          break;
        struct eis_seat *s = eis_event_get_seat(e);
        struct eis_device *mouse = eis_seat_new_device(s);
        eis_device_configure_name(mouse, "test pointer");
        for (int i = 0; i < 3; i++)
          eis_device_configure_capability(mouse, caps[i]);
        struct eis_region *r = eis_device_new_region(mouse);
        eis_region_set_mapping_id(r, "fixture-display");
        eis_region_set_offset(r, 100, 50);
        eis_region_set_size(r, 1280, 720);
        eis_region_add(r);
        eis_device_add(mouse);
        eis_device_resume(mouse);
        keys = eis_seat_new_device(s);
        eis_device_configure_name(keys, "test keyboard");
        eis_device_configure_capability(keys, EIS_DEVICE_CAP_KEYBOARD);
        eis_device_add(keys);
        eis_device_resume(keys);
        break;
      }
      case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
        mapped = eis_event_pointer_get_absolute_x(e) == 346 && eis_event_pointer_get_absolute_y(e) == 518;
        break;
      case EIS_EVENT_KEYBOARD_KEY:
        if (mapped && !eis_event_keyboard_get_key_is_press(e)) {
          eis_device_pause(keys);
          resume = now() + 200;
        }
        break;
      case EIS_EVENT_CLIENT_DISCONNECT:
        return 0;
      default:
        break;
      }
      eis_event_unref(e);
    }
  }
}
