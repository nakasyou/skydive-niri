#pragma once
#include <gtk/gtk.h>
#include <stdint.h>

/* The desktop session supplies logical monitor geometry and the human wl_seat. */
struct Layer {
    Layer() = default;
    Layer(const Layer &) = delete;
    Layer &operator=(const Layer &) = delete;
    struct ext_background_effect_manager_v1 *effects{};
    struct ext_background_effect_surface_v1 *blur{};
    bool filtering{};
    ~Layer();
    gboolean setup(GtkWindow *window, const GdkRectangle *geometry, uint32_t seat);
    void update_blur(GtkWidget *window, cairo_region_t *region);
};
