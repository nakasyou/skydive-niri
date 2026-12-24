// Synthetic capture backend. Write one Annex B access unit to stdout.
#include "../native/desktop/sdn.h"
#include <cairo.h>
#undef NDEBUG
#include <assert.h>

Session app = {.generation = 1, .capture = "pipewire"};
char error_text[256];
static const char *codes[] = {"735281", "984173", "437582", "251769"};
bool portal_open(void) { return true; }
bool pw_grab(Image *im) {
  int stride = app.w * 4;
  *im = (Image){g_malloc0_n(app.h, stride), app.w, app.h, stride, AV_PIX_FMT_BGRA, now_ms()};
  cairo_surface_t *surface = cairo_image_surface_create_for_data(im->pixels, CAIRO_FORMAT_ARGB32,
                                                                app.w, app.h, stride);
  cairo_t *cr = cairo_create(surface);
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_paint(cr);
  cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_source_rgb(cr, 0.03, 0.09, 0.2);
  const int sizes[] = {160, 64, 32, 18};
  for (int i = 0; i < 4; i++) {
    cairo_set_font_size(cr, sizes[i]);
    cairo_text_extents_t ext;
    cairo_text_extents(cr, codes[i], &ext);
    cairo_move_to(cr, (app.w - ext.width) / 2 - ext.x_bearing, app.h * (.31 + .14 * i));
    cairo_show_text(cr, codes[i]);
  }
  assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
  cairo_destroy(cr);
  cairo_surface_destroy(surface);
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
void response(unsigned id, Json *o) { abort(); }

int main(int argc, char **argv) {
  alarm(10);
  app.w = argc > 1 ? atoi(argv[1]) : 5297;
  app.h = argc > 2 ? atoi(argv[2]) : 1490;
  int p[2];
  assert(pipe(p) == 0);
  int reader = dup(p[0]);
  assert(reader >= 4);
  close(p[0]);
  assert(dup2(p[1], 3) == 3);
  if (p[1] != 3) close(p[1]);
  if (!capture_open()) {
    fprintf(stderr, "%s\n", error_text);
    return 1;
  }
  assert(capture_request(1));
  FILE *stream = fdopen(reader, "rb");
  uint32_t header[8];
  assert(fread(header, 4, 8, stream) == 8 && !memcmp(header, "SDN1", 4));
  unsigned len = header[2];
  char *data = g_malloc(len);
  assert(fread(data, 1, len, stream) == len);
  // The first Annex B NAL is the SPS. Its level must match the helper metadata.
  assert(len >= 8 && !memcmp(data, "\0\0\0\1", 4) && (data[4] & 31) == 7);
  assert((unsigned char)data[7] == app.h264_level);
  assert(fwrite(data, 1, len, stdout) == len);
  g_free(data);
  capture_close();
  fclose(stream);
  close(3);
}
