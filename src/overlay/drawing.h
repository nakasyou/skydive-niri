/* The desktop controller sends a validated, bounded scene in capture pixels. */
#pragma once
#include "json.hpp"
#include <pango/pangocairo.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static double num(const Json *o, const char *k) {
    auto &v = get(*o, k);
    return v.is_number() ? v.to_number<double>() : 0;
}
static const char *strval(const Json *o, const char *k) {
    auto &v = get(*o, k);
    return v.is_string() ? v.as_string().c_str() : "";
}
static void source_hex(cairo_t *cr, const char *hex) {
    unsigned long n = hex[0] == '#' ? strtoul(hex + 1, NULL, 16) : 0;
    if (strlen(hex) == 7)
        n = (n << 8) | 255;
    cairo_set_source_rgba(cr, ((n >> 24) & 255) / 255., ((n >> 16) & 255) / 255., ((n >> 8) & 255) / 255.,
                          (n & 255) / 255.);
}

static void scene_label(cairo_t *cr, const Json *s, double x, double y, int platter) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Sans");
    pango_font_description_set_absolute_size(font, num(s, "size") * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_layout_set_text(layout, strval(s, "text"), -1);
    int w, h;
    pango_layout_get_pixel_size(layout, &w, &h);
    double pad = platter ? 9 : 2;
    source_hex(cr, strval(s, "fill"));
    cairo_rectangle(cr, x - pad, y - pad, w + 2 * pad, h + 2 * pad);
    cairo_fill(cr);
    source_hex(cr, strval(s, "stroke"));
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(font);
    g_object_unref(layout);
}

static int scene_shape(cairo_t *cr, const Json *s) {
    const Json *points = &get(*s, "points");
    if (!points->is_array() || !points->as_array().size())
        return 0;
    const Json *a = &points->as_array()[0];
    double x = num(a, "x"), y = num(a, "y");
    const char *kind = strval(s, "kind");
    size_t n = points->as_array().size();
    cairo_new_path(cr);
    cairo_set_line_width(cr, num(s, "width"));
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    if (!get(*s, "text").is_null()) {
        scene_label(cr, s, x, y, !strcmp(kind, "platter"));
    } else {
        if (!strcmp(kind, "circle") || !strcmp(kind, "arc")) {
            double from = num(s, "start") * M_PI / 180., to = num(s, "end") * M_PI / 180.;
            if (to < from)
                cairo_arc_negative(cr, x, y, num(s, "radius"), from, to);
            else
                cairo_arc(cr, x, y, num(s, "radius"), from, to);
        } else if (!strcmp(kind, "line") || !strcmp(kind, "polyline") || !strcmp(kind, "eraser")) {
            cairo_move_to(cr, x, y);
            for (size_t j = n > 1 ? 1 : 0; j < n; j++) {
                const Json *p = &points->as_array()[j];
                cairo_line_to(cr, num(p, "x"), num(p, "y"));
            }
        } else {
            if (n < 2)
                return 0;
            const Json *b = &points->as_array()[1];
            double w = num(b, "x") - x, h = num(b, "y") - y;
            double radius = fmin(num(s, "radius"), fmin(w, h) / 2);
            if (radius > 0) {
                cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI_2, 0);
                cairo_arc(cr, x + w - radius, y + h - radius, radius, 0, M_PI_2);
                cairo_arc(cr, x + radius, y + h - radius, radius, M_PI_2, M_PI);
                cairo_arc(cr, x + radius, y + radius, radius, M_PI, 3 * M_PI_2);
                cairo_close_path(cr);
            } else
                cairo_rectangle(cr, x, y, w, h);
        }
        if (!strcmp(kind, "eraser"))
            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        else {
            source_hex(cr, strval(s, "fill"));
            cairo_fill_preserve(cr);
            source_hex(cr, strval(s, "stroke"));
        }
        cairo_stroke(cr);
    }
    if (get(*s, "selected") == true) {
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        source_hex(cr, "#009fff");
        cairo_arc(cr, x, y, 5, 0, 2 * M_PI);
        cairo_fill(cr);
    }
    return 1;
}

static int scene_render(cairo_surface_t *&drawing_layer, const Json &scene, int w, int h) {
    const Json *root = &scene;
    const Json *shapes = &get(*root, "shapes"), *canvases = &get(*root, "canvases");
    int ok =
        num(root, "width") > 0 && num(root, "height") > 0 && shapes->is_array() && canvases->is_array();
    if (!ok) {
        return 0;
    }
    cairo_surface_t *layer = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(layer);
    cairo_scale(cr, w / num(root, "width"), h / num(root, "height"));
    for (size_t i = 0; i < canvases->as_array().size(); i++) {
        const Json *c = &canvases->as_array()[i];
        source_hex(cr, "#191e2ce8");
        cairo_rectangle(cr, num(c, "x"), num(c, "y"), num(c, "width"), num(c, "height"));
        cairo_fill(cr);
    }
    for (size_t i = 0; ok && i < shapes->as_array().size(); i++) {
        const Json *s = &shapes->as_array()[i];
        cairo_save(cr);
        if (!get(*s, "canvas").is_null()) {
            ok = 0;
            for (size_t j = 0; j < canvases->as_array().size(); j++) {
                const Json *c = &canvases->as_array()[j];
                if (strcmp(strval(c, "id"), strval(s, "canvas")))
                    continue;
                cairo_translate(cr, num(c, "x"), num(c, "y"));
                cairo_rectangle(cr, 0, 0, num(c, "width"), num(c, "height"));
                cairo_clip(cr);
                ok = 1;
                break;
            }
        }
        ok = ok && scene_shape(cr, s);
        cairo_restore(cr);
    }
    ok = ok && cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);

    if (!ok) {
        cairo_surface_destroy(layer);
        return 0;
    }
    if (drawing_layer)
        cairo_surface_destroy(drawing_layer);
    drawing_layer = layer;
    return 1;
}
