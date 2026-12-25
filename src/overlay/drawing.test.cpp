#include <fontconfig/fontconfig.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "drawing.h"

static cairo_surface_t *drawing_layer;
static int render_fixture(const char *json, int w, int h) {
    return scene_render(drawing_layer, js::parse(json), w, h);
}

static uint32_t pixel(int x, int y) {
    cairo_surface_flush(drawing_layer);
    unsigned char *data = cairo_image_surface_get_data(drawing_layer);
    return ((uint32_t *)(data + y * cairo_image_surface_get_stride(drawing_layer)))[x];
}

int main(void) {
    assert(render_fixture(
        "{\"width\":100,\"height\":100,\"canvases\":[],\"shapes\":["
        "{\"kind\":\"fill\",\"points\":[{\"x\":10,\"y\":10},{\"x\":40,\"y\":40}],\"fill\":\"#ff0000\"},"
        "{\"kind\":\"eraser\",\"points\":[{\"x\":20,\"y\":15},{\"x\":20,\"y\":30}],\"width\":4,"
        "\"selected\":true},"
        "{\"kind\":\"circle\",\"points\":[{\"x\":70,\"y\":70}],\"radius\":10,\"end\":360,\"fill\":\"#"
        "00ff00\"},"
        "{\"kind\":\"label\",\"points\":[{\"x\":5,\"y\":50}],\"text\":\"Hi\",\"size\":16,\"stroke\":\"#"
        "ffffff\"}"
        "]}",
        200, 200));
    assert(pixel(25, 25) == 0xffff0000);
    assert(pixel(40, 30) == 0xff009fff);
    assert(pixel(40, 40) == 0);
    assert(pixel(140, 140) == 0xff00ff00);
    int glyph = 0;
    for (int x = 10; x < 80; ++x)
        for (int y = 100; y < 150; ++y)
            glyph += pixel(x, y) != 0;
    assert(glyph > 0);
    assert(!render_fixture("{}", 200, 200));
    assert(pixel(140, 140) == 0xff00ff00);
    assert(render_fixture(
        "{\"width\":100,\"height\":100,\"canvases\":["
        "{\"x\":20,\"y\":20,\"width\":10,\"height\":10,\"id\":\"c\"}],\"shapes\":["
        "{\"kind\":\"fill\",\"canvas\":\"c\",\"points\":[{\"x\":0,\"y\":0},{\"x\":40,\"y\":40}],"
        "\"fill\":\"#0000ff\"}]}",
        100, 100));
    assert(pixel(25, 25) == 0xff0000ff);
    assert(pixel(35, 35) == 0);
    assert(
        render_fixture("{\"width\":400,\"height\":160,\"canvases\":[],\"shapes\":["
                       "{\"kind\":\"polyline\",\"points\":[{\"x\":100,\"y\":96},{\"x\":360,\"y\":96}],"
                       "\"stroke\":\"#ffd60a\",\"fill\":\"#00000000\",\"width\":18},"
                       "{\"kind\":\"label\",\"points\":[{\"x\":100,\"y\":20}],\"text\":\"Hi\",\"size\":16,"
                       "\"stroke\":\"#000000\",\"fill\":\"#ffd60a\"}]}",
                       400, 160));
    assert(pixel(100, 96) == 0xffffd60a);
    assert(pixel(230, 96) == 0xffffd60a);
    assert(pixel(360, 96) == 0xffffd60a);
    assert(pixel(380, 96) == 0);
    assert(pixel(99, 19) == 0xffffd60a);
    assert(render_fixture("{\"width\":100,\"height\":100,\"shapes\":[],\"canvases\":[]}", 100, 100));
    assert(pixel(25, 25) == 0);
    cairo_surface_destroy(drawing_layer);
    // Release per-process font caches before the test exits.
    pango_cairo_font_map_set_default(nullptr);
    cairo_debug_reset_static_data();
    FcFini();
    puts("Drawing pixels, scaling, eraser, text, canvas clipping and clear passed");
}
