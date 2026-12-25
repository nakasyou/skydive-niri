#include "gtk-overlay.hpp"
#include <thread>
#include <mutex>
#include "drawing.h"
#include "window.h"
#include "desktop/x11-errors.hpp"

#include <gdk/gdkx.h>
#include <glib/gi18n.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void init_translations(void) {
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");
    const char *domain = "skydive-linux";
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (exe) {
        g_autofree char *dir = g_path_get_dirname(exe);
        g_autofree char *locales = g_canonicalize_filename("locale", dir);
        bindtextdomain(domain, locales);
    }
    bind_textdomain_codeset(domain, "UTF-8");
    textdomain(domain);
}

namespace ui {
// Only user events cross back to the worker. Widgets, drawing surfaces and
// animation state are confined to the thread running the default context.
struct View;
struct Channel {
    std::unique_ptr<View> view; // Accessed only on the GTK context.
    std::mutex mutex;
    std::deque<Event> events;
    bool closed = false;
    void push(Event event) {
        std::lock_guard guard(mutex);
        events.emplace_back(std::move(event));
    }
    void close() {
        std::lock_guard guard(mutex);
        closed = true;
    }
};

// Attach explicitly to the UI loop, even during startup before it owns the
// context. All commands, including teardown, have the same FIFO priority.
template <class F> static auto post(F fn) {
    using Job = std::packaged_task<std::invoke_result_t<F>()>;
    auto job = std::make_unique<Job>(std::move(fn));
    auto result = job->get_future();
    g_idle_add_full(
        G_PRIORITY_DEFAULT,
        [](gpointer p) -> gboolean {
            (*static_cast<Job *>(p))();
            return G_SOURCE_REMOVE;
        },
        job.release(), [](gpointer p) { delete static_cast<Job *>(p); });
    return result;
}

int run(std::function<int()> session) {
    XInitThreads();
    x11::install_error_handler();
    init_translations();
    gtk_disable_setlocale();
    // Backend selection is per overlay and can change after a fallback.
    g_unsetenv("GDK_BACKEND");
    g_autoptr(GMainLoop) loop = g_main_loop_new(nullptr, false);
    std::packaged_task<int()> work(std::move(session));
    auto result = work.get_future();
    std::jthread worker([&] {
        g_autoptr(GMainContext) context = g_main_context_new();
        g_main_context_push_thread_default(context);
        work();
        g_main_context_pop_thread_default(context);
        post([loop] { g_main_loop_quit(loop); });
    });
    g_main_loop_run(loop);
    worker.join();
    return result.get();
}
typedef enum {
    STATE_LISTENING = 0,
    STATE_WORKING = 1,
    STATE_INK = 2,
    STATE_CONFIRM = 3,
} UiPhase;

// One overlay is active at a time. Discard its entire view on disconnect.
struct View {
    Channel *channel;
    Layer layer;
    cairo_surface_t *drawing_layer{};
    std::optional<std::promise<bool>> ready;
    std::optional<std::promise<ReviewResponse>> response;
    GtkCssProvider *provider{};
    cairo_region_t *last_input{}, *last_background{}, *last_shape{};
    gint64 last{};
    int demo_step{};
    int width{}, height{};
    double pixels_per_unit = 1;
    bool live{}, x11{}, uncomposited{};
    GtkWidget *window{}, *panels{}, *bar{}, *mic{}, *hint{};
    GtkWidget *review{}, *review_action{}, *review_time{}, *open_card{};
    GtkEntry *entry{};
    gboolean composing{}, ink_bg{};
    guint animation{};
    UiPhase phase = STATE_LISTENING;
    double phase_t{};
    bool mic_on{};
    string task_title, confirm_action;
    double confirm_x{}, confirm_y{}, confirm_rem{}, confirm_total = 5;
    double ax{}, ay{}, avx{}, avy{}, atx{}, aty{};
    double aangle = -2.236, atangle = -2.236, aavel{};
    bool avisible{};
    double aclick_anim{}, aclick_x{}, aclick_y{}, confirm_anim{};
    bool confirm_painted{};
};

static void redraw(View &view);

static void ink_begin_card(View &view) {
    if (view.open_card && !gtk_widget_get_visible(view.open_card))
        return;
    g_autoptr(GList) children = gtk_container_get_children(GTK_CONTAINER(view.panels));
    if (g_list_length(children) > 6)
        gtk_widget_destroy(GTK_WIDGET(children->next->data));
    view.open_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_name(view.open_card, "card");
    gtk_box_pack_start(GTK_BOX(view.panels), view.open_card, FALSE, FALSE, 0);
}

static void ink_add_line(View &view, const char *text) {
    if (!view.open_card)
        ink_begin_card(view);
    g_autoptr(GList) lines = gtk_container_get_children(GTK_CONTAINER(view.open_card));
    if (g_list_length(lines) >= 8)
        return;
    g_autofree char *valid = g_utf8_make_valid(text, -1);
    GtkWidget *label = gtk_label_new(valid);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(label), 1);
    gtk_container_add(GTK_CONTAINER(view.open_card), label);
    gtk_widget_show_all(view.open_card);
}

static void ink_clear_all(View &view) {
    view.ink_bg = FALSE;
    view.open_card = NULL;
    g_autoptr(GList) children = gtk_container_get_children(GTK_CONTAINER(view.panels));
    for (GList *l = children->next; l; l = l->next)
        gtk_widget_destroy(GTK_WIDGET(l->data));
}

/* ---------- Spring Physics (nakasyou/wayluse) ---------- */

static void overlay_spring(double *pos, double *vel, double target, double dt) {
    const double omega = 28.2842712474619, damping = 0.6;
    double wd = omega * 0.8, decay = exp(-damping * omega * dt);
    double co = cos(wd * dt), si = sin(wd * dt);
    double x = *pos - target, v = *vel;
    double k = (v + damping * omega * x) / wd;
    *pos = target + decay * (x * co + k * si);
    *vel = decay * (v * co - (damping * omega * k + wd * x) * si);
}

static double wrap_angle(double a) {
    while (a > M_PI)
        a -= 2.0 * M_PI;
    while (a < -M_PI)
        a += 2.0 * M_PI;
    return a;
}

static void move_agent_cursor(View &view, double nx, double ny, int do_click) {
    if (!view.avisible) {
        view.ax = nx;
        view.ay = ny;
    }
    double dx = nx - view.ax, dy = ny - view.ay;
    if (hypot(dx, dy) > 4.0) {
        double next_ang = atan2(dy, dx);
        view.atangle = view.aangle + wrap_angle(next_ang - view.aangle);
    }
    view.atx = nx;
    view.aty = ny;
    view.avisible = 1;
    if (do_click) {
        view.aclick_x = nx;
        view.aclick_y = ny;
        view.aclick_anim = 1.0;
    }
}

static void trigger_phase(View &view, UiPhase p) {
    view.phase = p;
    view.phase_t = 0.0;
    if (p == STATE_WORKING) {
        move_agent_cursor(view, view.width * 0.35, view.height * 0.34, 0);
    } else if (p == STATE_CONFIRM) {
        view.confirm_painted = 0;
        gtk_label_set_text(GTK_LABEL(view.review_action), view.confirm_action.c_str());
        atk_object_set_name(gtk_widget_get_accessible(view.review), view.confirm_action.c_str());
        gtk_widget_set_opacity(view.review, 0);
        gtk_widget_set_sensitive(view.review, FALSE);
        gtk_widget_show(view.review);
        gtk_widget_queue_resize(view.review);
        view.confirm_rem = view.confirm_total;
        move_agent_cursor(view, view.confirm_x, view.confirm_y, 0);
    } else if (p == STATE_LISTENING) {
        view.avisible = 0;
    }
}

/* The arrow's tip is the hotspot. Stretch along the heading as it moves. */
static void draw_pointer(View &view, cairo_t *cr) {
    double stretch = fmin(0.2, hypot(view.avx, view.avy) / 30000.0);
    cairo_save(cr);
    cairo_translate(cr, view.ax, view.ay);
    cairo_rotate(cr, view.aangle);
    cairo_scale(cr, 0.2 * (1 + stretch), 0.2 * (1 - 0.55 * stretch));
    cairo_rotate(cr, 2.236);
    cairo_translate(cr, -14, -18);
    cairo_move_to(cr, 24, 13);
    cairo_curve_to(cr, 11, 10, 4, 18, 9, 31);
    cairo_line_to(cr, 43, 106);
    cairo_curve_to(cr, 48, 118, 60, 117, 64, 105);
    cairo_line_to(cr, 75, 76);
    cairo_curve_to(cr, 76.33, 72, 79, 68.67, 83, 66);
    cairo_line_to(cr, 109, 50);
    cairo_curve_to(cr, 122, 42, 121, 32, 107, 29);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, 0.23, 0.51, 0.96, 0.5);
    cairo_fill_preserve(cr);
    cairo_set_line_width(cr, 3.5);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void paint_scene(View &view, cairo_t *cr) {
    if (view.drawing_layer) {
        cairo_set_source_surface(cr, view.drawing_layer, 0, 0);
        cairo_paint(cr);
    }

    /* Optional Ink dim backdrop */
    if (view.ink_bg) {
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.30);
        cairo_rectangle(cr, 0, 0, view.width, view.height);
        cairo_fill(cr);
    }

    /* Countdown ring around the target. */
    if (view.confirm_anim > 0.01) {
        double a = view.confirm_anim;
        double frac = view.confirm_total > 0.0 ? (view.confirm_rem / view.confirm_total) : 0.0;
        if (frac < 0.0)
            frac = 0.0;

        cairo_new_path(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.18 * a);
        cairo_set_line_width(cr, 3.5);
        cairo_arc(cr, view.confirm_x, view.confirm_y, 26.0, 0, M_PI * 2.0);
        cairo_stroke(cr);
        cairo_new_path(cr);
        cairo_set_source_rgba(cr, 0.40, 0.82, 1.0, 0.95 * a);
        cairo_set_line_width(cr, 3.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_arc(cr, view.confirm_x, view.confirm_y, 26.0, -M_PI * 0.5, -M_PI * 0.5 + frac * M_PI * 2.0);
        cairo_stroke(cr);
    }

    /* Click ripple around Agent Cursor */
    if (view.aclick_anim > 0.01) {
        double radius = (1.0 - view.aclick_anim) * 30.0 + 6.0;
        cairo_new_path(cr);
        cairo_set_source_rgba(cr, 0.30, 0.72, 1.0, view.aclick_anim * 0.85);
        cairo_set_line_width(cr, 3.0);
        cairo_arc(cr, view.aclick_x, view.aclick_y, radius, 0, M_PI * 2.0);
        cairo_stroke(cr);
    }

    if (view.avisible)
        draw_pointer(view, cr);
}

static GdkRectangle bounds_of(View &view, GtkWidget *widget) {
    GdkRectangle rect;
    gtk_widget_get_allocation(widget, &rect);
    gtk_widget_translate_coordinates(widget, view.window, 0, 0, &rect.x, &rect.y);
    return rect;
}

static gboolean draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    auto &view = *static_cast<View *>(data);
    int w = gtk_widget_get_allocated_width(widget);
    int h = gtk_widget_get_allocated_height(widget);
    if (view.live && (w != view.width || h != view.height)) {
        g_printerr("skydive-ui: monitor dimensions changed\n");
        view.channel->close();
        return TRUE;
    }
    view.width = w;
    view.height = h;
    GdkRectangle bounds = bounds_of(view, view.bar);
    cairo_region_t *input = cairo_region_create_rectangle(&bounds);
    cairo_region_t *background = cairo_region_copy(input);
    g_autoptr(GList) children = gtk_container_get_children(GTK_CONTAINER(view.panels));
    for (GList *l = children->next; l; l = l->next) {
        if (!gtk_widget_get_visible(GTK_WIDGET(l->data)))
            continue;
        GdkRectangle card = bounds_of(view, GTK_WIDGET(l->data));
        cairo_region_union_rectangle(background, &card);
    }
    if (view.confirm_anim > 0.25) {
        GdkRectangle rect = bounds_of(view, view.review);
        cairo_region_union_rectangle(background, &rect);
        if (view.phase == STATE_CONFIRM) {
            cairo_region_union_rectangle(input, &rect);
            view.confirm_painted = 1;
        }
    }

    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    if (view.uncomposited) {
        // A bare X server needs a bounding shape in addition to the input shape.
        cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        cairo_t *buffer = cairo_create(image);
        paint_scene(view, buffer);
        cairo_destroy(buffer);
        cairo_region_t *shape = gdk_cairo_region_create_from_surface(image);
        cairo_region_union(shape, background);
        if (!view.last_shape || !cairo_region_equal(view.last_shape, shape))
            gtk_widget_shape_combine_region(widget, shape);
        g_clear_pointer(&view.last_shape, cairo_region_destroy);
        view.last_shape = shape;
        cairo_set_source_surface(cr, image, 0, 0);
        cairo_paint(cr);
        cairo_surface_destroy(image);
    } else {
        paint_scene(view, cr);
    }
    cairo_restore(cr);

    if (!view.last_input || !cairo_region_equal(view.last_input, input))
        gtk_widget_input_shape_combine_region(widget, input);
    if (!view.last_background || !cairo_region_equal(view.last_background, background))
        view.layer.update_blur(widget, background);
    g_clear_pointer(&view.last_input, cairo_region_destroy);
    g_clear_pointer(&view.last_background, cairo_region_destroy);
    view.last_input = input;
    view.last_background = background;
    if (view.ready) {
        view.ready->set_value(true);
        view.ready.reset();
    }
    return FALSE;
}

// GTK 3 hides its placeholder on focus. Keep the current task visible until typing starts.
static void update_hint(GtkEditable *editable, gpointer data) {
    auto &view = *static_cast<View *>(data);
    gtk_widget_set_visible(view.hint, !view.composing && !gtk_entry_get_text_length(view.entry));
}

static void update_placeholder(View &view) {
    const char *text = !view.task_title.empty() ? view.task_title.c_str()
                       : view.mic_on            ? _("Speak or type…")
                                                : _("Ask Skydive");
    gtk_label_set_text(GTK_LABEL(view.hint), text);
}

static void set_title(View &view, const char *text) {
    view.task_title = text ? text : "";
    update_placeholder(view);
}

static void set_mic(View &view, gboolean on) {
    view.mic_on = on;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(view.mic), on);
    const char *icon = on ? "audio-input-microphone-symbolic" : "microphone-sensitivity-muted-symbolic";
    gtk_button_set_image(GTK_BUTTON(view.mic), gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON));
    atk_object_set_name(gtk_widget_get_accessible(view.mic), on ? _("Mic on") : _("Mic off"));
    update_placeholder(view);
}

static void toggle_mic(GtkToggleButton *button, gpointer data) {
    auto &view = *static_cast<View *>(data);
    gboolean on = gtk_toggle_button_get_active(button);
    if (on == view.mic_on)
        return;
    set_mic(view, on);
    if (view.live)
        view.channel->push(bool(on));
}

static void stop(GtkButton *button, gpointer data) {
    auto &view = *static_cast<View *>(data);
    view.channel->close();
}

static void submit(GtkEntry *source, gpointer data) {
    auto &view = *static_cast<View *>(data);
    const char *text = gtk_entry_get_text(source);
    if (!*text || view.composing)
        return;
    if (view.live) {
        g_autofree char *trimmed = g_strdup(text);
        g_strstrip(trimmed);
        if (!validatePrompt(trimmed)) {
            gtk_entry_set_icon_from_icon_name(source, GTK_ENTRY_ICON_SECONDARY, "dialog-warning-symbolic");
            gtk_entry_set_icon_tooltip_text(source, GTK_ENTRY_ICON_SECONDARY,
                                            _("Input must be 1–8192 UTF-8 bytes"));
            return;
        }
        gtk_entry_set_icon_from_icon_name(source, GTK_ENTRY_ICON_SECONDARY, nullptr);
        view.channel->push(string(trimmed));
        set_title(view, text);
    } else {
        g_autofree char *sample = g_utf8_substring(text, 0, MIN(120, gtk_entry_get_text_length(source)));
        g_autofree char *title = g_strdup_printf(_("Running “%s”…"), sample);
        g_autofree char *msg = g_strdup_printf(_("Skydive received “%s”"), sample);
        set_title(view, title);
        ink_begin_card(view);
        ink_add_line(view, msg);
        view.open_card = NULL;
        trigger_phase(view, STATE_WORKING);
    }
    gtk_entry_set_text(source, "");
}

static void preedit_changed(GtkEntry *source, const char *text, gpointer data) {
    auto &view = *static_cast<View *>(data);
    view.composing = *text != '\0';
    update_hint(GTK_EDITABLE(source), &view);
}

static void finish_confirm(View &view, gboolean accept) {
    view.phase = STATE_LISTENING;
    if (view.live) {
        if (view.response) {
            view.response->set_value(accept ? ReviewResponse{ReviewOutcome::Continued} : cancelledReview);
            view.response.reset();
        }
    } else if (accept) {
        ink_begin_card(view);
        g_autofree char *msg = g_strdup_printf(_("Continued “%s”"), view.confirm_action.c_str());
        ink_add_line(view, msg);
        view.open_card = NULL;
        trigger_phase(view, STATE_INK);
    }
    redraw(view);
}

// Connected after GtkEntry so the IM context gets the first chance at Escape and Tab.
static gboolean shortcut(GtkWidget *widget, GdkEventKey *event, gpointer data) {
    auto &view = *static_cast<View *>(data);
    if (view.composing)
        return event->keyval == GDK_KEY_Tab;
    if (event->state & gtk_accelerator_get_default_mod_mask())
        return FALSE;
    if (event->keyval == GDK_KEY_Escape) {
        if (view.phase == STATE_CONFIRM)
            finish_confirm(view, FALSE);
        else
            stop(NULL, &view);
        return TRUE;
    }
    if (event->keyval == GDK_KEY_Tab && view.phase == STATE_CONFIRM && view.confirm_painted) {
        finish_confirm(view, TRUE);
        return TRUE;
    }
    return FALSE;
}

static gboolean focus_entry(GtkWidget *widget, GdkEventButton *event, gpointer data) {
    auto &view = *static_cast<View *>(data);
    // Override-redirect windows are outside the X window manager's focus policy.
    GdkWindow *target = gtk_widget_get_window(view.window);
    XSetInputFocus(GDK_WINDOW_XDISPLAY(target), GDK_WINDOW_XID(target), RevertToPointerRoot, event->time);
    return FALSE;
}

static void confirm_click(GtkButton *button, gpointer data) {
    auto &view = *static_cast<View *>(data);
    if (view.phase == STATE_CONFIRM && view.confirm_painted)
        finish_confirm(view, TRUE);
}

static gboolean position_review(GtkOverlay *overlay, GtkWidget *child, GdkRectangle *rect, gpointer data) {
    auto &view = *static_cast<View *>(data);
    if (child != view.review)
        return FALSE;
    GtkRequisition size;
    gtk_widget_get_preferred_size(child, NULL, &size);
    rect->width = MIN(size.width, MAX(1, view.width - 32));
    rect->height = size.height;
    rect->x = CLAMP((int)view.confirm_x - rect->width / 2, 16, MAX(16, view.width - rect->width - 16));
    rect->y = view.confirm_y - size.height - 36;
    if (rect->y < 80)
        rect->y = view.confirm_y + 36;
    return TRUE;
}

static void build_review(View &view, GtkOverlay *overlay) {
    view.review = gtk_button_new();
    gtk_widget_set_name(view.review, "review");
    gtk_widget_set_focus_on_click(view.review, FALSE);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    view.review_action = gtk_label_new(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(view.review_action), PANGO_ELLIPSIZE_END);
    GtkWidget *key = gtk_label_new(_("Tab"));
    gtk_widget_set_name(key, "keycap");
    view.review_time = gtk_label_new(NULL);
    gtk_widget_set_name(view.review_time, "timer");
    gtk_box_pack_start(GTK_BOX(row), view.review_action, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(row), key);
    // Translators: Follows the Tab keycap in the confirmation prompt.
    gtk_container_add(GTK_CONTAINER(row), gtk_label_new(_("to continue")));
    gtk_container_add(GTK_CONTAINER(row), view.review_time);
    gtk_container_add(GTK_CONTAINER(view.review), row);
    gtk_widget_show_all(row);
    gtk_widget_set_no_show_all(view.review, TRUE);
    gtk_overlay_add_overlay(overlay, view.review);
    g_signal_connect(overlay, "get-child-position", G_CALLBACK(position_review), &view);
    g_signal_connect(view.review, "clicked", G_CALLBACK(confirm_click), &view);
    g_signal_connect_after(view.review, "key-press-event", G_CALLBACK(shortcut), &view);
}

static void update_review(View &view) {
    if (view.confirm_anim < 0.01 && view.phase != STATE_CONFIRM) {
        gtk_widget_hide(view.review);
        return;
    }
    char time[32];
    // Translators: Time remaining in seconds.
    g_snprintf(time, sizeof(time), _("%.1fs"), view.confirm_rem);
    gtk_label_set_text(GTK_LABEL(view.review_time), time);
    gtk_widget_set_opacity(view.review, view.confirm_anim);
    gtk_widget_set_sensitive(view.review, view.phase == STATE_CONFIRM && view.confirm_anim > 0.25);
}

static gboolean unmapped(GtkWidget *widget, GdkEvent *event, gpointer data) {
    auto &view = *static_cast<View *>(data);
    if (view.live && widget == view.window) {
        view.channel->close();
        if (view.response)
            finish_confirm(view, FALSE);
    }
    return FALSE;
}

static gboolean visibility(GtkWidget *widget, GdkEventVisibility *event, gpointer data) {
    auto &view = *static_cast<View *>(data);
    if (event->state == GDK_VISIBILITY_FULLY_OBSCURED && view.phase == STATE_CONFIRM)
        finish_confirm(view, FALSE);
    return FALSE;
}

static void build_controls(View &view) {
    static const char css[] =
        "#sdn {background: transparent; box-shadow: none;}"
        "#composer, #review, #card {background: rgba(20,23,31,0.79); border: 1px solid "
        "rgba(255,255,255,0.22);"
        " color: white; font-size: 11pt; border-radius: 24px; box-shadow: 0 5px 12px rgba(0,0,0,0.18);}"
        "#composer {padding: 7px 9px;}"
        "#card {padding: 12px 18px; border-radius: 16px; font-size: 12pt;}"
        "#review {padding: 6px 17px; min-height: 24px; text-shadow: none;}"
        "#review:hover {background: rgba(36,43,60,0.94);}"
        "#keycap {padding: 2px 7px; border-radius: 6px; background: rgba(255,255,255,0.15); font-size: "
        "10pt;}"
        "#timer {color: #86dcff;}"
        "#hint {color: rgba(224,232,248,0.83);}"
        "#composer entry, #composer button {min-height: 0; background: transparent; border: none;"
        " box-shadow: none; text-shadow: none; padding: 0; color: white; caret-color: white;}"
        "#composer entry {font-size: 11pt;}"
        "#composer button {min-width: 32px; min-height: 32px; border-radius: 50%;"
        " background: rgba(255,255,255,0.08);}"
        "#composer button:checked {color: #9dddff; background: rgba(65,166,255,0.28);}"
        "#composer button:hover {background: rgba(255,255,255,0.22);}";
    auto provider = view.provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(provider, css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gtk_widget_get_screen(view.window),
                                              GTK_STYLE_PROVIDER(provider),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    gtk_widget_set_name(view.window, "sdn");
    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(view.window), overlay);
    view.panels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_size_request(view.panels, MIN(view.width, 520), -1);
    gtk_widget_set_margin_top(view.panels, 20);
    gtk_widget_set_halign(view.panels, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(view.panels, GTK_ALIGN_START);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), view.panels);
    build_review(view, GTK_OVERLAY(overlay));

    view.bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_name(view.bar, "composer");
    gtk_widget_set_size_request(view.bar, -1, 48);
    gtk_container_add(GTK_CONTAINER(view.panels), view.bar);
    GtkWidget *field = gtk_overlay_new();
    view.entry = GTK_ENTRY(gtk_entry_new());
    gtk_container_add(GTK_CONTAINER(field), GTK_WIDGET(view.entry));
    view.hint = gtk_label_new(NULL);
    gtk_widget_set_name(view.hint, "hint");
    gtk_label_set_ellipsize(GTK_LABEL(view.hint), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(view.hint), 0);
    gtk_widget_set_margin_start(view.hint, 3);
    gtk_overlay_add_overlay(GTK_OVERLAY(field), view.hint);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(field), view.hint, TRUE);

    view.mic = gtk_toggle_button_new();
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_focus_on_click(view.mic, FALSE);
    gtk_widget_set_focus_on_click(close, FALSE);
    atk_object_set_name(gtk_widget_get_accessible(close), _("Stop"));
    atk_object_set_name(gtk_widget_get_accessible(GTK_WIDGET(view.entry)), _("Ask Skydive"));
    gtk_box_pack_start(GTK_BOX(view.bar), view.mic, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(view.bar), field, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(view.bar), close, FALSE, FALSE, 0);
    set_mic(view, view.mic_on);
    g_signal_connect(view.mic, "toggled", G_CALLBACK(toggle_mic), &view);
    g_signal_connect(close, "clicked", G_CALLBACK(stop), &view);
    g_signal_connect(view.entry, "changed", G_CALLBACK(update_hint), &view);
    g_signal_connect(view.entry, "activate", G_CALLBACK(submit), &view);
    g_signal_connect(view.entry, "preedit-changed", G_CALLBACK(preedit_changed), &view);
    g_signal_connect_after(view.entry, "key-press-event", G_CALLBACK(shortcut), &view);
    g_signal_connect_after(view.mic, "key-press-event", G_CALLBACK(shortcut), &view);
    g_signal_connect_after(close, "key-press-event", G_CALLBACK(shortcut), &view);
    if (view.x11)
        g_signal_connect(view.entry, "button-press-event", G_CALLBACK(focus_entry), &view);
    gtk_window_set_focus(GTK_WINDOW(view.window), GTK_WIDGET(view.entry));
}

static gboolean tick(GtkWidget *widget, GdkFrameClock *clock, gpointer data) {
    auto &view = *static_cast<View *>(data);
    gint64 now = gdk_frame_clock_get_frame_time(clock);
    double dt = view.last ? CLAMP((now - view.last) / 1e6, 0.0, 0.05) : 0.0;
    view.last = now;
    view.phase_t += dt;
    if (!view.live) {
        /* Standalone mock demo loop */
        if (view.phase == STATE_LISTENING && view.phase_t > 2.0) {
            view.demo_step = 0;
            set_title(view, _("Checking tomorrow’s weather in Tokyo…"));
            ink_clear_all(view);
            trigger_phase(view, STATE_WORKING);
        } else if (view.phase == STATE_WORKING) {
            if (view.demo_step == 0 && view.phase_t > 0.9) {
                move_agent_cursor(view, view.width * 0.58, view.height * 0.28, 1);
                view.demo_step = 1;
            } else if (view.demo_step == 1 && view.phase_t > 2.1) {
                move_agent_cursor(view, view.width * 0.48, view.height * 0.44, 1);
                view.demo_step = 2;
            } else if (view.phase_t > 3.5) {
                ink_begin_card(view);
                ink_add_line(view, _("Tokyo, Dec 21 — Morning rain, then partly sunny"));
                ink_add_line(view, _("High 6°C · Low 3°C · Chance of rain 40% → 0%"));
                view.open_card = NULL;
                set_title(view, NULL);
                trigger_phase(view, STATE_INK);
            }
        } else if (view.phase == STATE_INK && view.phase_t > 4.2) {
            ink_clear_all(view);
            view.confirm_x = view.width * 0.62;
            view.confirm_y = view.height * 0.38;
            view.confirm_total = 5.0;
            view.confirm_action = _("Post a tweet");
            set_title(view, _("Waiting for confirmation to post a tweet"));
            trigger_phase(view, STATE_CONFIRM);
        } else if (view.phase == STATE_CONFIRM) {
            view.confirm_rem -= dt;
            if (view.confirm_rem <= 0.0) {
                view.confirm_rem = 0.0;
                set_title(view, NULL);
                trigger_phase(view, STATE_LISTENING);
            }
        }
    } else if (view.phase == STATE_CONFIRM && view.confirm_painted) {
        view.confirm_rem -= dt;
        if (view.confirm_rem <= 0.0) {
            view.confirm_rem = 0.0;
            view.phase = STATE_LISTENING;
            if (view.response) {
                view.response->set_value(ReviewOutcome::Elapsed);
                view.response.reset();
            }
        }
    }

    double c_tgt = (view.phase == STATE_CONFIRM) ? 1.0 : 0.0;
    view.confirm_anim += (c_tgt - view.confirm_anim) * fmin(1.0, dt * 8.0);

    update_review(view);
    if (view.avisible) {
        overlay_spring(&view.ax, &view.avx, view.atx, dt);
        overlay_spring(&view.ay, &view.avy, view.aty, dt);
        overlay_spring(&view.aangle, &view.aavel, view.atangle, dt);
    }
    if (view.aclick_anim > 0.0) {
        view.aclick_anim -= dt * 2.5;
        if (view.aclick_anim < 0.0)
            view.aclick_anim = 0.0;
    }

    gtk_widget_queue_draw(widget);
    if (view.live && view.phase != STATE_CONFIRM && view.confirm_anim < 0.01 && view.aclick_anim <= 0 &&
        (!view.avisible ||
         (hypot(view.ax - view.atx, view.ay - view.aty) < 0.05 && hypot(view.avx, view.avy) < 0.1 &&
          fabs(view.aangle - view.atangle) < 0.001 && fabs(view.aavel) < 0.01))) {
        view.animation = 0;
        view.last = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void redraw(View &view) {
    if (!view.animation)
        view.animation = gtk_widget_add_tick_callback(view.window, tick, &view, NULL);
}

static GdkDisplay *select_display(bool x11) {
    static bool initialized = false;
    gdk_set_allowed_backends(x11 ? "x11" : "wayland");
    if (!initialized) {
        initialized = gtk_init_check(nullptr, nullptr);
        if (x11)
            x11::install_error_handler();
        if (!initialized)
            return nullptr;
    }
    auto manager = gdk_display_manager_get();
    g_autoptr(GSList) displays = gdk_display_manager_list_displays(manager);
    GdkDisplay *display = nullptr;
    for (auto item = displays; item; item = item->next) {
        auto candidate = GDK_DISPLAY(item->data);
        if (bool(GDK_IS_X11_DISPLAY(candidate)) == x11 && !gdk_display_is_closed(candidate)) {
            display = candidate;
            break;
        }
    }
    if (!display) {
        display = gdk_display_open(nullptr);
        if (x11)
            x11::install_error_handler();
    }
    if (!display || bool(GDK_IS_X11_DISPLAY(display)) != x11)
        return nullptr;
    if (gdk_display_get_default() != display)
        gdk_display_manager_set_default_display(manager, display);
    return display;
}

static void destroyed(GtkWidget *widget, gpointer data) {
    auto &view = *static_cast<View *>(data);
    if (view.ready) {
        view.ready->set_value(false);
        view.ready.reset();
    }
    if (view.response) {
        view.response->set_value(cancelledReview);
        view.response.reset();
    }

    if (view.provider) {
        gtk_style_context_remove_provider_for_screen(gtk_widget_get_screen(widget),
                                                     GTK_STYLE_PROVIDER(view.provider));
        g_clear_object(&view.provider);
    }

    g_clear_pointer(&view.last_input, cairo_region_destroy);
    g_clear_pointer(&view.last_shape, cairo_region_destroy);
    g_clear_pointer(&view.last_background, cairo_region_destroy);
    g_clear_pointer(&view.drawing_layer, cairo_surface_destroy);
    view.channel->close();
    view.window = nullptr;
}

static bool open_window(View &view, Geometry g) {
    if (g.width < 1 || g.height < 1 || g.width > 16384 || g.height > 16384 ||
        (!g.demo && !g.x11 && !g.seat))
        return false;
    GdkDisplay *display = select_display(g.x11);
    if (!display || !gdk_display_supports_input_shapes(display))
        return false;
    GdkScreen *screen = gdk_display_get_default_screen(display);
    GdkVisual *visual = gdk_screen_get_rgba_visual(screen);
    if (!visual)
        return false;
    if (g.x11) {
        // X11 reports physical pixels. GTK layout and scene_render use logical units.
        auto root = gdk_screen_get_root_window(screen);
        int scale = gdk_window_get_scale_factor(root);
        if (g.x < 0 || g.y < 0 || g.x > gdk_window_get_width(root) * scale - g.width ||
            g.y > gdk_window_get_height(root) * scale - g.height)
            return false;
        view.pixels_per_unit = scale;
        g.x /= scale;
        g.y /= scale;
        g.width = (g.width + scale - 1) / scale;
        g.height = (g.height + scale - 1) / scale;
    }
    view.width = g.width;
    view.height = g.height;
    view.live = !g.demo;
    view.mic_on = g.demo;
    view.x11 = g.x11;
    auto window = view.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    g_signal_connect(window, "destroy", G_CALLBACK(destroyed), &view);
    auto top = GTK_WINDOW(window);
    gtk_widget_set_visual(window, visual);
    gtk_widget_set_app_paintable(window, true);
    gtk_window_set_title(top, "sdn-controls");
    gtk_window_set_decorated(top, false);
    gtk_window_set_focus_on_map(top, false);
    if (g.x11) {
        gtk_window_set_default_size(top, g.width, g.height);
        gtk_window_move(top, g.x, g.y);
        view.uncomposited = !gdk_screen_is_composited(screen);
        g_signal_connect(window, "unmap-event", G_CALLBACK(unmapped), &view);
        g_signal_connect(window, "visibility-notify-event", G_CALLBACK(visibility), &view);
    } else {
        GdkRectangle geometry{g.x, g.y, g.width, g.height};
        if (!view.layer.setup(top, g.demo ? nullptr : &geometry, g.seat))
            return false;
    }
    build_controls(view);
    gtk_widget_add_events(window, GDK_VISIBILITY_NOTIFY_MASK);
    g_signal_connect(window, "draw", G_CALLBACK(draw), &view);
    gtk_widget_realize(window);
    if (g.x11)
        gdk_window_set_override_redirect(gtk_widget_get_window(window), true);
    auto empty = cairo_region_create();
    gtk_widget_input_shape_combine_region(window, empty);
    if (view.uncomposited) {
        // A fully empty bounding shape would suppress the first expose event.
        GdkRectangle seed{g.width / 2, 20, 1, 1};
        cairo_region_union_rectangle(empty, &seed);
        gtk_widget_shape_combine_region(window, empty);
    }
    cairo_region_destroy(empty);
    gtk_widget_show_all(window);
    if (g.demo)
        redraw(view);
    return true;
}

GtkControls::GtkControls() : channel(std::make_shared<Channel>()) {
}
GtkControls::~GtkControls() {
    post([owner = channel] {
        if (owner->view && owner->view->window)
            gtk_widget_destroy(owner->view->window);
        owner->view.reset();
    });
}

std::future<bool> GtkControls::open(Geometry g) {
    std::promise<bool> ready;
    auto result = ready.get_future();
    post([owner = channel, g, ready = std::move(ready)]() mutable {
        if (owner->view) {
            ready.set_value(false);
            return;
        }
        owner->view = std::make_unique<View>();
        auto &view = *owner->view;
        view.channel = owner.get();
        view.ready.emplace(std::move(ready));
        if (!open_window(view, g) && view.ready) {
            view.ready->set_value(false);
            view.ready.reset();
        }
    });
    return result;
}

bool GtkControls::poll(std::deque<Event> &events) {
    std::lock_guard guard(channel->mutex);
    while (!channel->events.empty()) {
        events.push_back(std::move(channel->events.front()));
        channel->events.pop_front();
    }
    return !channel->closed;
}

template <class F> static auto update(std::shared_ptr<Channel> owner, F fn) {
    return post([owner = std::move(owner), fn = std::move(fn)]() mutable {
        check(owner->view && owner->view->window, "Overlay closed");
        return fn(*owner->view);
    });
}

void GtkControls::task(string title) {
    update(channel, [title = std::move(title)](View &view) { set_title(view, title.c_str()); });
}
void GtkControls::microphone(bool on) {
    update(channel, [on](View &view) { set_mic(view, on); });
}
void GtkControls::pointer(int x, int y, bool click) {
    update(channel, [=](View &view) {
        move_agent_cursor(view, x / view.pixels_per_unit, y / view.pixels_per_unit, click);
        redraw(view);
    });
}
void GtkControls::angle(double degrees) {
    update(channel, [degrees](View &view) {
        view.atangle = view.aangle + wrap_angle(degrees * M_PI / 180. - view.aangle);
        view.avisible = true;
        redraw(view);
    });
}
std::future<bool> GtkControls::render(Object scene) {
    return update(channel, [data = Json(std::move(scene))](View &view) {
        if (!scene_render(view.drawing_layer, data, view.width, view.height))
            return false;
        gtk_widget_queue_draw(view.window);
        return true;
    });
}
std::future<ReviewResponse> GtkControls::confirm(int x, int y, int ms, string action) {
    std::promise<ReviewResponse> response;
    auto result = response.get_future();
    update(channel,
           [x, y, ms, action = std::move(action), response = std::move(response)](View &view) mutable {
               view.response.emplace(std::move(response));
               view.confirm_x = x / view.pixels_per_unit;
               view.confirm_y = y / view.pixels_per_unit;
               view.confirm_total = ms / 1000.;
               view.confirm_action = std::move(action);
               view.confirm_anim = 0;
               trigger_phase(view, STATE_CONFIRM);
               redraw(view);
           });
    return result;
}
void GtkControls::cancel() {
    update(channel, [](View &view) {
        if (view.phase == STATE_CONFIRM)
            finish_confirm(view, false);
    });
}
} // namespace ui
