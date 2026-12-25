// Give the test compositor a simulated human seat. Never emit an input event.
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/mman.h>
#include "wlr-virtual-pointer-unstable-v1.h"
#include "virtual-keyboard-unstable-v1.h"

static struct wl_seat *seat;
static struct zwlr_virtual_pointer_manager_v1 *pointer;
static struct zwp_virtual_keyboard_manager_v1 *keyboard;
static void seat_name(void *d, struct wl_seat *s, const char *name) {
  if (!strcmp(name, "seat0"))
    seat = s;
}
static void caps(void *d, struct wl_seat *s, uint32_t c) {
}
static const struct wl_seat_listener listener = {caps, seat_name};
static void global(void *data, struct wl_registry *r, uint32_t id, const char *s, uint32_t v) {
  if (!strcmp(s, "wl_seat")) {
    struct wl_seat *obj = static_cast<struct wl_seat *>(wl_registry_bind(r, id, &wl_seat_interface, 2));
    wl_seat_add_listener(obj, &listener, NULL);
  }
  if (!strcmp(s, "zwlr_virtual_pointer_manager_v1"))
    pointer = static_cast<struct zwlr_virtual_pointer_manager_v1 *>(
        wl_registry_bind(r, id, &zwlr_virtual_pointer_manager_v1_interface, 1));
  if (!strcmp(s, "zwp_virtual_keyboard_manager_v1"))
    keyboard = static_cast<struct zwp_virtual_keyboard_manager_v1 *>(
        wl_registry_bind(r, id, &zwp_virtual_keyboard_manager_v1_interface, 1));
}
static void removed(void *data, struct wl_registry *r, uint32_t id) {
}
static const struct wl_registry_listener reg = {global, removed};
int main(void) {
  struct wl_display *d = wl_display_connect(NULL);
  if (!d)
    return 1;
  wl_registry_add_listener(wl_display_get_registry(d), &reg, NULL);
  wl_display_roundtrip(d);
  wl_display_roundtrip(d);
  if (!seat || !pointer || !keyboard)
    return 1;
  zwlr_virtual_pointer_manager_v1_create_virtual_pointer(pointer, seat);
  struct zwp_virtual_keyboard_v1 *kbd =
      zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(keyboard, seat);
  struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
  char *map = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  int fd = memfd_create("test-keymap", MFD_CLOEXEC);
  if (write(fd, map, strlen(map) + 1) < 0)
    return 1;
  zwp_virtual_keyboard_v1_keymap(kbd, 1, fd, strlen(map) + 1);
  close(fd);
  wl_display_roundtrip(d);
  while (wl_display_dispatch(d) >= 0) {
  }
  return 0;
}
