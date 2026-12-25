#include "window.h"
#include <gdk/gdkwayland.h>
#include <gtk-layer-shell.h>
#include "ext-background-effect-v1.h"

typedef struct {
    Layer *layer;
    uint32_t requested;
    int index, count;
    gboolean changed;
} Seats;

static void global(void *data, struct wl_registry *registry, uint32_t id, const char *interface,
                   uint32_t version) {
    Seats *seats = (Seats *)data;
    if (!strcmp(interface, "wl_seat")) {
        if (id == seats->requested)
            seats->index = seats->count;
        seats->count++;
    } else if (!strcmp(interface, ext_background_effect_manager_v1_interface.name)) {
        seats->layer->effects = (ext_background_effect_manager_v1 *)wl_registry_bind(
            registry, id, &ext_background_effect_manager_v1_interface, 1);
    }
}

static void removed(void *data, struct wl_registry *registry, uint32_t id) {
    ((Seats *)data)->changed = TRUE;
}

static void dispatch_event(GdkEvent *event, gpointer human) {
    GdkDevice *device = gdk_event_get_device(event);
    if (human && device && gdk_device_get_seat(device) != human)
        return;
    gtk_main_do_event(event);
}

static gboolean select_seat(Layer &layer, GdkDisplay *display, uint32_t requested) {
    struct wl_display *wl = gdk_wayland_display_get_wl_display(display);
    struct wl_registry *registry = wl_display_get_registry(wl);
    static const struct wl_registry_listener listener = {global, removed};
    Seats selection = {.layer = &layer, .requested = requested, .index = -1};
    wl_registry_add_listener(registry, &listener, &selection);
    int result = wl_display_roundtrip(wl);
    wl_registry_destroy(registry);
    if (result < 0 || selection.changed)
        return FALSE;
    if (!requested)
        return TRUE;

    // GTK 3 adds seats in registry order. Registry names and client proxy IDs
    // are different namespaces. Check the initial binding order before routing.
    g_autoptr(GList) seats = gdk_display_list_seats(display);
    if (selection.index < 0 || g_list_length(seats) != (guint)selection.count)
        return FALSE;
    uint32_t previous = 0;
    for (GList *l = seats; l; l = l->next) {
        struct wl_seat *seat = gdk_wayland_seat_get_wl_seat(GDK_SEAT(l->data));
        uint32_t proxy = wl_proxy_get_id((struct wl_proxy *)seat);
        if (proxy <= previous)
            return FALSE;
        previous = proxy;
    }
    GdkSeat *human = (GdkSeat *)g_list_nth_data(seats, selection.index);
    layer.filtering = true;
    gdk_event_handler_set(dispatch_event, g_object_ref(human), g_object_unref);
    return TRUE;
}

gboolean Layer::setup(GtkWindow *window, const GdkRectangle *geometry, uint32_t seat) {
    GdkDisplay *display = gtk_widget_get_display(GTK_WIDGET(window));
    if (!gtk_layer_is_supported() || gtk_layer_get_protocol_version() < 4 ||
        !select_seat(*this, display, seat))
        return FALSE;

    gtk_layer_init_for_window(window);
#ifdef HAVE_LAYER_RESPECT_CLOSE
    // Before 0.10 compositor close requests were always forwarded to GTK.
    gtk_layer_set_respect_close(window, TRUE);
#endif
    gtk_layer_set_namespace(window, "skydive-ui");
    gtk_layer_set_layer(window, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_exclusive_zone(window, -1);
    gtk_layer_set_keyboard_mode(window, GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
    for (int edge = 0; edge < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; edge++)
        gtk_layer_set_anchor(window, GtkLayerShellEdge(edge), TRUE);
    if (geometry) {
        GdkMonitor *monitor = gdk_display_get_monitor_at_point(display, geometry->x, geometry->y);
        GdkRectangle area;
        if (!monitor)
            return FALSE;
        gdk_monitor_get_geometry(monitor, &area);
        if (!gdk_rectangle_equal(geometry, &area))
            return FALSE;
        gtk_layer_set_monitor(window, monitor);
    }
    return TRUE;
}

void Layer::update_blur(GtkWidget *window, cairo_region_t *region) {
    if (!effects)
        return;
    if (!blur) {
        struct wl_surface *surface = gdk_wayland_window_get_wl_surface(gtk_widget_get_window(window));
        if (!surface)
            return;
        blur = ext_background_effect_manager_v1_get_background_effect(effects, surface);
    }
    GdkDisplay *display = gtk_widget_get_display(window);
    struct wl_region *r = wl_compositor_create_region(gdk_wayland_display_get_wl_compositor(display));
    for (int i = 0; i < cairo_region_num_rectangles(region); ++i) {
        cairo_rectangle_int_t rect;
        cairo_region_get_rectangle(region, i, &rect);
        wl_region_add(r, rect.x, rect.y, rect.width, rect.height);
    }
    ext_background_effect_surface_v1_set_blur_region(blur, r);
    wl_region_destroy(r);
}

Layer::~Layer() {
    g_clear_pointer(&blur, ext_background_effect_surface_v1_destroy);
    g_clear_pointer(&effects, ext_background_effect_manager_v1_destroy);
    if (filtering)
        gdk_event_handler_set(dispatch_event, nullptr, nullptr);
}
