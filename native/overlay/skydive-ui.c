#define _GNU_SOURCE
#include "pointer_sprite.h"
#include "commands.h"

#include <cairo.h>
#include <glib/gi18n.h>
#include <pango/pangocairo.h>

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static void init_translations(void) {
    // Keep LC_NUMERIC at "C" for the overlay command protocol.
    setlocale(LC_MESSAGES, "");
    const char *domain = "skydive-niri";
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (exe) {
        g_autofree char *dir = g_path_get_dirname(exe);
        g_autofree char *locales = g_canonicalize_filename("../../locale", dir);
        bindtextdomain(domain, locales);
    }
    bind_textdomain_codeset(domain, "UTF-8");
    textdomain(domain);
}

/* Strictly sequential Wayland object IDs */
#define ID_DISPLAY       1
#define ID_REGISTRY      2
#define ID_CALLBACK      3
#define ID_COMPOSITOR    4
#define ID_SHM           5
#define ID_LAYER_SHELL   6
#define ID_SEAT          7
#define ID_POINTER       8
#define ID_KEYBOARD      9
#define ID_SURFACE       10
#define ID_REGION        11

static int wl_fd = -1;
static int x11_mode;
static uint32_t target_output, target_seat;
static void x11_regions(void);
static uint32_t g_compositor = 0, g_shm = 0, g_layer_shell = 0, g_seat = 0;
static uint32_t g_bg_effect_mgr = 0;
static uint32_t g_bg_effect_mgr_id = 0, g_bg_effect_surf_id = 0;
/* Allocate IDs in wire order, including the optional wl_output. */
static uint32_t g_next_id = ID_REGION + 1;
static uint32_t g_layer_surface, g_first_buffer;
static int g_registry_done;
static int g_width = 1920, g_height = 1200;
static int g_configured = 0;
static int g_running = 1;
static int g_live_mode = 0;
static int external_bar = 0;
static uint32_t *g_pixels_all = NULL;
static uint32_t *g_pixels = NULL;
static int g_cur_buf = 0;
static int g_buf_busy[3] = {0, 0, 0};
static uint32_t g_frame_cb = 0;
static int g_frame_ready = 1;
static size_t g_buf_size = 0;

/* Pointer & keyboard interaction state */
static double g_mouse_x = -1, g_mouse_y = -1;
static int g_mouse_down = 0;
static int g_mouse_clicked = 0;
static double g_click_x = 0, g_click_y = 0;

/* Interactive UI rects */
typedef struct { double x, y, w, h; } Rect;
static Rect g_composer_rect = {0};
static Rect g_confirm_rect  = {0};
static Rect g_btn_mic       = {0};
static Rect g_btn_close     = {0};

/* Ink response cards (1 card per response, stacked below top bar, rendered natively via PangoCairo) */
#define MAX_INK_CARDS 6
#define MAX_CARD_LINES 8
typedef struct {
    char lines[MAX_CARD_LINES][512];
    int line_count;
} InkCard;
static InkCard g_ink_cards[MAX_INK_CARDS];
static int g_ink_card_count = 0;
static int g_ink_card_open = 0;
static int g_ink_bg = 0;
static Rect g_ink_rects[MAX_INK_CARDS];
static int g_ink_rect_count = 0;

static void ink_begin_card(void) {
    if (g_ink_card_open && g_ink_card_count > 0 && g_ink_cards[g_ink_card_count - 1].line_count == 0) {
        return; /* already have an empty open card */
    }
    if (g_ink_card_count >= MAX_INK_CARDS) {
        memmove(&g_ink_cards[0], &g_ink_cards[1], sizeof(InkCard) * (MAX_INK_CARDS - 1));
        g_ink_card_count = MAX_INK_CARDS - 1;
    }
    memset(&g_ink_cards[g_ink_card_count], 0, sizeof(InkCard));
    g_ink_card_count++;
    g_ink_card_open = 1;
}

static void ink_add_line(const char *text) {
    if (!g_ink_card_open || g_ink_card_count == 0) ink_begin_card();
    InkCard *c = &g_ink_cards[g_ink_card_count - 1];
    if (c->line_count < MAX_CARD_LINES) {
        snprintf(c->lines[c->line_count], sizeof(c->lines[0]), "%s", text);
        c->line_count++;
    }
}

static void ink_clear_all(void) {
    g_ink_bg = 0;
    g_ink_card_count = 0;
    g_ink_card_open = 0;
}

/* Skydive UI State */
typedef enum {
    STATE_LISTENING = 0,
    STATE_WORKING   = 1,
    STATE_INK       = 2,
    STATE_CONFIRM   = 3,
} UiPhase;

static UiPhase g_phase = STATE_LISTENING;
static double g_phase_t = 0.0;
static int g_mic_on = 1;
static char g_input_buf[256] = "";
static size_t g_input_len = 0;
static char g_task_title[256] = "";
static char g_confirm_action[MAX_CONFIRMATION_BYTES + 1] = "";
static double g_confirm_x = 1260.0, g_confirm_y = 420.0;
static double g_confirm_rem = 0.0;
static double g_confirm_total = 5.0;

/* Agent virtual pointer (wayluse spring physics) */
static double g_ax = 960.0, g_ay = 540.0, g_avx = 0.0, g_avy = 0.0;
static double g_atx = 960.0, g_aty = 540.0;
static double g_aangle = -2.236, g_atangle = -2.236, g_aavel = 0.0;
static int g_avisible = 0;
static double g_aclick_anim = 0.0;
static double g_aclick_x = 0.0, g_aclick_y = 0.0;

/* Animations */
static double g_confirm_anim = 0.0;
static int g_confirm_painted;

static int pt_in(double x, double y, Rect r) {
    return r.w > 0 && r.h > 0 && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

static void print_hex_line(const char *prefix, const char *s) {
    printf("%s ", prefix);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        printf("%02x", *p);
    }
    printf("\n");
    fflush(stdout);
}

/* ---------- Raw Wayland wire protocol ---------- */

static int wl_send(const void *buf, size_t len, int fd) {
    struct msghdr msg = {0};
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int))];
    if (fd >= 0) {
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fd, sizeof(int));
    }
    return sendmsg(wl_fd, &msg, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}

static int wl_req(uint32_t id, uint16_t op, const uint32_t *args, size_t n, int fd) {
    uint32_t data[32];
    data[0] = id;
    data[1] = ((uint32_t)(8 + n * 4) << 16) | op;
    if (n) memcpy(data + 2, args, n * 4);
    return wl_send(data, 8 + n * 4, fd);
}

static int wl_bind(uint32_t name, const char *iface, uint32_t version, uint32_t new_id) {
    unsigned char data[128] = {0};
    uint32_t slen = (uint32_t)strlen(iface) + 1;
    uint32_t padded = (slen + 3) & ~3u;
    uint32_t total = 8 + 4 + 4 + padded + 4 + 4;
    uint32_t reg = ID_REGISTRY;
    uint32_t hdr = (total << 16) | 0;
    memcpy(data + 0, &reg, 4);
    memcpy(data + 4, &hdr, 4);
    memcpy(data + 8, &name, 4);
    memcpy(data + 12, &slen, 4);
    memcpy(data + 16, iface, slen);
    memcpy(data + 16 + padded, &version, 4);
    memcpy(data + 20 + padded, &new_id, 4);
    return wl_send(data, total, -1);
}

static int wl_connect(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *disp = getenv("WAYLAND_DISPLAY");
    if (!runtime || !disp) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", runtime, disp);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void add_rounded_rect_to_region(uint32_t reg_id, Rect r, double radius) {
    if (r.w <= 0 || r.h <= 0) return;
    if (radius > r.w * 0.5) radius = r.w * 0.5;
    if (radius > r.h * 0.5) radius = r.h * 0.5;
    int rx = (int)lround(r.x), ry = (int)lround(r.y);
    int rw = (int)lround(r.w), rh = (int)lround(r.h);
    int ir = (int)floor(radius);
    if (rh > ir * 2) {
        int32_t a[4] = { rx, ry + ir, rw, rh - ir * 2 };
        wl_req(reg_id, 1, (uint32_t *)a, 4, -1);
    }
    for (int dy = 0; dy < ir; dy += 2) {
        double cy = (double)ir - (double)dy - 1.0;
        double dx = sqrt(fmax(0.0, radius * radius - cy * cy));
        int inset = (int)ceil(radius - dx);
        int sw = rw - inset * 2;
        int sh = (dy + 2 <= ir) ? 2 : (ir - dy);
        if (sw > 0 && sh > 0) {
            int32_t top[4] = { rx + inset, ry + dy, sw, sh };
            int32_t bot[4] = { rx + inset, ry + rh - dy - sh, sw, sh };
            wl_req(reg_id, 1, (uint32_t *)top, 4, -1);
            wl_req(reg_id, 1, (uint32_t *)bot, 4, -1);
        }
    }
}

static void update_regions(void) {
    if (x11_mode) return x11_regions();
    /* 1. Interactive pointer input region (pills only; rest of screen click-through) */
    uint32_t ir = g_next_id++;
    wl_req(ID_COMPOSITOR, 1, &ir, 1, -1);
    if (g_composer_rect.w > 0) {
        int32_t a[4] = { (int32_t)g_composer_rect.x, (int32_t)g_composer_rect.y,
                         (int32_t)g_composer_rect.w, (int32_t)g_composer_rect.h };
        wl_req(ir, 1, (uint32_t *)a, 4, -1);
    }
    if (g_confirm_anim > 0.1 && g_confirm_rect.w > 0) {
        int32_t a[4] = { (int32_t)g_confirm_rect.x, (int32_t)g_confirm_rect.y,
                         (int32_t)g_confirm_rect.w, (int32_t)g_confirm_rect.h };
        wl_req(ir, 1, (uint32_t *)a, 4, -1);
    }
    wl_req(ID_SURFACE, 5, &ir, 1, -1);
    wl_req(ir, 0, NULL, 0, -1);

    /* 2. Real-time GPU compositor backdrop blur region */
    if (g_bg_effect_surf_id) {
        uint32_t br = g_next_id++;
        wl_req(ID_COMPOSITOR, 1, &br, 1, -1);
        if (g_composer_rect.w > 0) {
            add_rounded_rect_to_region(br, g_composer_rect, g_composer_rect.h * 0.5);
        }
        for (int i = 0; i < g_ink_rect_count; i++) {
            add_rounded_rect_to_region(br, g_ink_rects[i], 14.0);
        }
        if (g_confirm_anim > 0.25 && g_confirm_rect.w > 0) {
            add_rounded_rect_to_region(br, g_confirm_rect, g_confirm_rect.h * 0.5);
        }
        wl_req(g_bg_effect_surf_id, 1, &br, 1, -1);
        wl_req(br, 0, NULL, 0, -1);
    }
}

static char evdev_to_ascii(uint32_t code) {
    static const char *row1 = "1234567890-=";
    static const char *row2 = "qwertyuiop[]";
    static const char *row3 = "asdfghjkl;'`";
    static const char *row4 = "\\zxcvbnm,./";
    if (code >= 2 && code <= 13) return row1[code - 2];
    if (code >= 16 && code <= 27) return row2[code - 16];
    if (code >= 30 && code <= 41) return row3[code - 30];
    if (code >= 43 && code <= 53) return row4[code - 43];
    if (code == 57) return ' ';
    return 0;
}

static void trigger_phase(UiPhase p);

static void handle_ui_key(uint32_t key) {
    if (external_bar && (g_phase != STATE_CONFIRM || (key != 1 && key != 15))) return;
    if (key == 1) { /* ESC */
        if (g_phase == STATE_CONFIRM) {
            g_phase = STATE_LISTENING;
            if (g_live_mode) { printf("ui_confirm_cancel\n"); fflush(stdout); }
        } else {
            if (g_live_mode) { printf("ui_close\n"); fflush(stdout); }
            else g_running = 0;
        }
    } else if (key == 15 && g_phase == STATE_CONFIRM && g_confirm_painted) { /* TAB */
        g_phase = STATE_LISTENING;
        if (g_live_mode) {
            printf("ui_confirm_ok\n");
            fflush(stdout);
        } else {
            ink_begin_card();
            char msg[192];
            snprintf(msg, sizeof(msg), _("Continued “%s”"), g_confirm_action);
            ink_add_line(msg);
            g_ink_card_open = 0;
            trigger_phase(STATE_INK);
        }
    } else if (key == 14) { /* Backspace */
        if (g_input_len > 0) g_input_buf[--g_input_len] = '\0';
    } else if (key == 28) { /* Enter */
        if (g_input_len > 0) {
            if (g_live_mode) {
                print_hex_line("ui_text", g_input_buf);
                snprintf(g_task_title, sizeof(g_task_title), "%.200s", g_input_buf);
            } else {
                snprintf(g_task_title, sizeof(g_task_title), _("Running “%.180s”…"), g_input_buf);
                ink_begin_card();
                char msg[240];
                snprintf(msg, sizeof(msg), _("Skydive received “%.160s”"), g_input_buf);
                ink_add_line(msg);
                g_ink_card_open = 0;
                trigger_phase(STATE_WORKING);
            }
            g_input_len = 0;
            g_input_buf[0] = '\0';
        }
    } else {
        char c = evdev_to_ascii(key);
        if (c && g_input_len + 1 < sizeof(g_input_buf)) {
            g_input_buf[g_input_len++] = c;
            g_input_buf[g_input_len] = '\0';
        }
    }
}

static void wl_process_events(void) {
    static unsigned char buf[8192];
    static size_t used = 0;
    ssize_t n = recv(wl_fd, buf + used, sizeof(buf) - used, MSG_DONTWAIT);
    if (n > 0) used += (size_t)n;
    size_t off = 0;
    while (used - off >= 8) {
        uint32_t obj, hdr;
        memcpy(&obj, buf + off, 4);
        memcpy(&hdr, buf + off + 4, 4);
        uint16_t op = hdr & 0xffff;
        uint16_t sz = hdr >> 16;
        if (sz < 8 || used - off < sz) break;
        const uint32_t *args = (const uint32_t *)(buf + off + 8);
        if (obj == ID_DISPLAY && op == 0 && sz >= 16) {
            fprintf(stderr, "wl_display.error obj=%u code=%u msg=%s\n",
                    args[0], args[1], (const char *)(buf + off + 20));
            g_running = 0;
        } else if (obj == ID_CALLBACK && op == 0 && sz >= 12) {
            g_registry_done = 1;
        } else if (obj == ID_REGISTRY && op == 0 && sz >= 20) {
            uint32_t name = args[0];
            uint32_t slen = args[1];
            const char *iface = (const char *)(buf + off + 16);
            if (slen > 0 && slen < 128 && 20 + ((slen + 3) & ~3u) <= sz) {
                uint32_t version = args[2 + (slen + 3) / 4];
                if (strcmp(iface, "wl_compositor") == 0 && version >= 4) g_compositor = name;
                else if (strcmp(iface, "wl_shm") == 0) g_shm = name;
                else if (strcmp(iface, "zwlr_layer_shell_v1") == 0 && version >= 4) g_layer_shell = name;
                else if (strcmp(iface, "wl_seat") == 0 && !g_seat && (!target_seat || target_seat == name)) g_seat = name;
                else if (strcmp(iface, "ext_background_effect_manager_v1") == 0 && !g_bg_effect_mgr) g_bg_effect_mgr = name;
            }
        } else if (g_frame_cb && obj == g_frame_cb && op == 0) {
            g_frame_cb = 0;
            g_frame_ready = 1;
        } else if (g_first_buffer && obj >= g_first_buffer && obj < g_first_buffer + 3 && op == 0) {
            g_buf_busy[obj - g_first_buffer] = 0;
        } else if (obj == g_layer_surface && op == 0 && sz >= 20) {
            uint32_t serial = args[0];
            if ((g_live_mode || g_configured) &&
                ((args[1] && args[1] != (uint32_t)g_width) ||
                 (args[2] && args[2] != (uint32_t)g_height))) exit(1);
            if (args[1] > 0) g_width = (int)args[1];
            if (args[2] > 0) g_height = (int)args[2];
            wl_req(g_layer_surface, 6, &serial, 1, -1);
            g_configured = 1;
        } else if (obj == g_layer_surface && op == 1) {
            g_running = 0;
        } else if (obj == ID_POINTER) {
            if ((op == 0 && sz >= 24) || (op == 2 && sz >= 20)) {
                int32_t fx = (op == 0) ? (int32_t)args[2] : (int32_t)args[1];
                int32_t fy = (op == 0) ? (int32_t)args[3] : (int32_t)args[2];
                g_mouse_x = fx / 256.0;
                g_mouse_y = fy / 256.0;
            } else if (op == 1) {
                g_mouse_x = -1; g_mouse_y = -1;
            } else if (op == 3 && sz >= 24) {
                uint32_t btn = args[2], st = args[3];
                if (btn == 272) {
                    if (st == 1) {
                        g_mouse_down = 1;
                    } else if (st == 0 && g_mouse_down) {
                        g_mouse_down = 0;
                        g_mouse_clicked = 1;
                        g_click_x = g_mouse_x;
                        g_click_y = g_mouse_y;
                    }
                }
            }
        } else if (obj == ID_KEYBOARD && op == 3 && sz >= 24) {
            uint32_t key = args[2], state = args[3];
            if (state == 1) handle_ui_key(key);
        }
        off += sz;
    }
    if (off > 0) {
        memmove(buf, buf + off, used - off);
        used -= off;
    }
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
    while (a > M_PI) a -= 2.0 * M_PI;
    while (a < -M_PI) a += 2.0 * M_PI;
    return a;
}

static void move_agent_cursor(double nx, double ny, int do_click) {
    if (!g_avisible) { g_ax = nx; g_ay = ny; }
    double dx = nx - g_ax, dy = ny - g_ay;
    if (hypot(dx, dy) > 4.0) {
        double next_ang = atan2(dy, dx);
        g_atangle = g_aangle + wrap_angle(next_ang - g_aangle);
    }
    g_atx = nx; g_aty = ny;
    g_avisible = 1;
    if (do_click) {
        g_aclick_x = nx; g_aclick_y = ny;
        g_aclick_anim = 1.0;
    }
}

static void trigger_phase(UiPhase p) {
    g_phase = p;
    g_phase_t = 0.0;
    if (p == STATE_WORKING) {
        move_agent_cursor(g_width * 0.35, g_height * 0.34, 0);
    } else if (p == STATE_CONFIRM) {
        g_confirm_rem = g_confirm_total;
        move_agent_cursor(g_confirm_x, g_confirm_y, 0);
    } else if (p == STATE_LISTENING) {
        g_avisible = 0;
    }
}

/* ---------- Cairo / PangoCairo Simple Frosted Blur Renderer ---------- */

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI * 0.5);
    cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    cairo_close_path(cr);
}

static void draw_glass_pill(cairo_t *cr, double x, double y, double w, double h, double r,
                            double alpha, int highlight_border) {
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;

    for (int i = 3; i >= 1; i--) {
        double spread = i * 4.0;
        rounded_rect(cr, x - spread * 0.35, y + i * 2.5, w + spread * 0.7, h + spread * 0.5, r + spread * 0.35);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, (0.09 / i) * alpha);
        cairo_fill(cr);
    }

    rounded_rect(cr, x, y, w, h, r);
    cairo_set_source_rgba(cr, 0.08, 0.09, 0.12, 0.54 * alpha);
    cairo_fill_preserve(cr);

    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, (highlight_border ? 0.22 : 0.14) * alpha);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
}

static void draw_text(cairo_t *cr, const char *text, const char *font_desc_str,
                      double x, double y, double r, double g, double b, double a,
                      int *out_w, int *out_h) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string(font_desc_str);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    if (out_w) *out_w = tw;
    if (out_h) *out_h = th;
    cairo_move_to(cr, x, y);
    cairo_set_source_rgba(cr, r, g, b, a);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
}

static void measure_text(cairo_t *cr, const char *text, const char *font_desc_str, int *w, int *h) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string(font_desc_str);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, text, -1);
    pango_layout_get_pixel_size(layout, w, h);
    pango_font_description_free(desc);
    g_object_unref(layout);
}

static void draw_pill_button(cairo_t *cr, Rect r, const char *label, int active, int hovered) {
    rounded_rect(cr, r.x, r.y, r.w, r.h, r.h * 0.5);
    if (active) {
        cairo_set_source_rgba(cr, 0.20, 0.72, 0.98, hovered ? 0.36 : 0.24);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hovered ? 0.16 : 0.07);
    }
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 0.32 : 0.14);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    int tw = 0, th = 0;
    measure_text(cr, label, "Noto Sans CJK JP Medium 10", &tw, &th);
    draw_text(cr, label, "Noto Sans CJK JP Medium 10",
              r.x + (r.w - tw) * 0.5, r.y + (r.h - th) * 0.5 - 0.5,
              1.0, 1.0, 1.0, (active || hovered) ? 0.96 : 0.76, NULL, NULL);
}

static void draw_mic_icon(cairo_t *cr, Rect r, int on, int hovered) {
    double cx = r.x + r.w * 0.5;
    double cy = r.y + r.h * 0.5;
    cairo_new_path(cr);
    cairo_arc(cr, cx, cy, r.w * 0.5, 0, M_PI * 2.0);
    if (on) {
        cairo_set_source_rgba(cr, 0.25, 0.65, 1.0, hovered ? 0.34 : 0.22);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hovered ? 0.14 : 0.06);
    }
    cairo_fill(cr);

    cairo_set_source_rgba(cr, on ? 0.55 : 0.62, on ? 0.86 : 0.65, on ? 1.00 : 0.72, on ? 0.98 : 0.72);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

    rounded_rect(cr, cx - 3.2, cy - 7.2, 6.4, 10.0, 3.2);
    cairo_fill(cr);

    cairo_new_sub_path(cr);
    cairo_arc(cr, cx, cy - 0.8, 5.8, 0.12 * M_PI, 0.88 * M_PI);
    cairo_stroke(cr);

    cairo_move_to(cr, cx, cy + 5.0);
    cairo_line_to(cr, cx, cy + 7.8);
    cairo_move_to(cr, cx - 3.6, cy + 7.8);
    cairo_line_to(cr, cx + 3.6, cy + 7.8);
    cairo_stroke(cr);

    if (!on) {
        cairo_set_source_rgba(cr, 0.95, 0.40, 0.40, 0.92);
        cairo_set_line_width(cr, 1.8);
        cairo_move_to(cr, cx - 7.0, cy - 6.5);
        cairo_line_to(cr, cx + 7.0, cy + 6.5);
        cairo_stroke(cr);
    }
}

#include "drawing.h"

static void render_frame(double t) {
    memset(g_pixels, 0, g_buf_size);

    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        (unsigned char *)g_pixels, CAIRO_FORMAT_ARGB32, g_width, g_height, g_width * 4);
    cairo_t *cr = cairo_create(surf);

    if (drawing_layer) {
        cairo_set_source_surface(cr, drawing_layer, 0, 0);
        cairo_paint(cr);
    }

    /* 1. Optional Ink dim backdrop */
    if (g_ink_bg) {
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.30);
        cairo_rectangle(cr, 0, 0, g_width, g_height);
        cairo_fill(cr);
    }

    /* 2. DesktopDrawingOverlay (computer.ink: 1 frosted card per response, stacked below top bar) */
    g_ink_rect_count = 0;
    {
        double bar_w = 520.0;
        double bar_x = (g_width - bar_w) * 0.5;
        double pad_x = 18.0, pad_y = 12.0, line_gap = 6.0, card_gap = 8.0;
        int max_text_w = (int)(bar_w - pad_x * 2.0);
        double cur_card_y = 20.0 + 48.0 + 8.0;

        for (int c = 0; c < g_ink_card_count; c++) {
            InkCard *card = &g_ink_cards[c];
            if (card->line_count <= 0) continue;
            double total_h = pad_y * 2.0;
            double line_heights[MAX_CARD_LINES];
            for (int i = 0; i < card->line_count; i++) {
                PangoLayout *lay = pango_cairo_create_layout(cr);
                PangoFontDescription *desc = pango_font_description_from_string("Noto Sans CJK JP Regular 12");
                pango_layout_set_font_description(lay, desc);
                pango_layout_set_width(lay, max_text_w * PANGO_SCALE);
                pango_layout_set_wrap(lay, PANGO_WRAP_WORD_CHAR);
                pango_layout_set_text(lay, card->lines[i], -1);
                int tw = 0, th = 0;
                pango_layout_get_pixel_size(lay, &tw, &th);
                line_heights[i] = th;
                total_h += th + (i > 0 ? line_gap : 0.0);
                pango_font_description_free(desc);
                g_object_unref(lay);
            }

            g_ink_rects[g_ink_rect_count++] = (Rect){ bar_x, cur_card_y, bar_w, total_h };
            draw_glass_pill(cr, bar_x, cur_card_y, bar_w, total_h, 16.0, 1.0, 0);

            double cur_y = cur_card_y + pad_y;
            for (int i = 0; i < card->line_count; i++) {
                PangoLayout *lay = pango_cairo_create_layout(cr);
                PangoFontDescription *desc = pango_font_description_from_string("Noto Sans CJK JP Regular 12");
                pango_layout_set_font_description(lay, desc);
                pango_layout_set_width(lay, max_text_w * PANGO_SCALE);
                pango_layout_set_wrap(lay, PANGO_WRAP_WORD_CHAR);
                pango_layout_set_text(lay, card->lines[i], -1);
                cairo_move_to(cr, bar_x + pad_x, cur_y);
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
                pango_cairo_show_layout(cr, lay);
                pango_font_description_free(desc);
                g_object_unref(lay);
                cur_y += line_heights[i] + line_gap;
            }
            cur_card_y += total_h + card_gap;
        }
    }

    /* 3. computer.confirm: Target countdown ring and keyboard hint */
    if (g_confirm_anim > 0.01) {
        double a = g_confirm_anim;
        double frac = g_confirm_total > 0.0 ? (g_confirm_rem / g_confirm_total) : 0.0;
        if (frac < 0.0) frac = 0.0;

        cairo_new_path(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.18 * a);
        cairo_set_line_width(cr, 3.5);
        cairo_arc(cr, g_confirm_x, g_confirm_y, 26.0, 0, M_PI * 2.0);
        cairo_stroke(cr);

        cairo_new_path(cr);
        cairo_set_source_rgba(cr, 0.40, 0.82, 1.0, 0.95 * a);
        cairo_set_line_width(cr, 3.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_arc(cr, g_confirm_x, g_confirm_y, 26.0, -M_PI * 0.5, -M_PI * 0.5 + frac * M_PI * 2.0);
        cairo_stroke(cr);

        char time_txt[32];
        // Translators: Time remaining in seconds.
        snprintf(time_txt, sizeof(time_txt), _("%.1fs"), g_confirm_rem);
        const char *key = _("Tab");
        // Translators: Follows the Tab keycap in the confirmation prompt.
        const char *hint = _("to continue");
        int lw = 0, lh = 0, kw = 0, kh = 0, hw = 0, hh = 0, tw2 = 0, th2 = 0;
        measure_text(cr, g_confirm_action, "Noto Sans CJK JP Medium 11", &lw, &lh);
        measure_text(cr, key, "Noto Sans CJK JP Medium 9", &kw, &kh);
        measure_text(cr, hint, "Noto Sans CJK JP Regular 10", &hw, &hh);
        measure_text(cr, time_txt, "Noto Sans CJK JP Medium 10", &tw2, &th2);

        double keycap_w = kw + 14.0;
        double pw = 18.0 + lw + 12.0 + keycap_w + 6.0 + hw + 12.0 + tw2 + 18.0;
        double ph = 38.0;
        double px = g_confirm_x - pw * 0.5;
        double py = g_confirm_y - ph - 36.0 + (1.0 - a) * 8.0;
        if (px < 16) px = 16;
        if (px + pw > g_width - 16) px = g_width - pw - 16;
        if (py < 80) py = g_confirm_y + 36.0;
        g_confirm_rect = (Rect){ px, py, pw, ph };

        draw_glass_pill(cr, px, py, pw, ph, ph * 0.5, a, 1);

        double cur_x = px + 18.0;
        draw_text(cr, g_confirm_action, "Noto Sans CJK JP Medium 11",
                  cur_x, py + (ph - lh) * 0.5 - 0.5, 1.0, 1.0, 1.0, 0.96 * a, NULL, NULL);
        cur_x += lw + 12.0;

        rounded_rect(cr, cur_x, py + (ph - 22.0) * 0.5, keycap_w, 22.0, 6.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14 * a);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.30 * a);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
        draw_text(cr, key, "Noto Sans CJK JP Medium 9",
                  cur_x + 7.0, py + (ph - kh) * 0.5 - 0.5, 1.0, 1.0, 1.0, 0.92 * a, NULL, NULL);
        cur_x += keycap_w + 6.0;

        draw_text(cr, hint, "Noto Sans CJK JP Regular 10",
                  cur_x, py + (ph - hh) * 0.5 - 0.5, 0.78, 0.84, 0.94, 0.85 * a, NULL, NULL);
        cur_x += hw + 12.0;

        draw_text(cr, time_txt, "Noto Sans CJK JP Medium 10",
                  cur_x, py + (ph - th2) * 0.5 - 0.5, 0.45, 0.85, 1.0, 0.95 * a, NULL, NULL);
    } else {
        g_confirm_rect = (Rect){0};
    }

    /* 4. Single Constant-Width Top-Center Skydive Pill (Mic icon | Input/Placeholder | ×) */
    if (!external_bar) {
        double pw = 520.0;
        double ph = 48.0;
        double px = (g_width - pw) * 0.5;
        double py = 20.0;
        g_composer_rect = (Rect){ px, py, pw, ph };

        draw_glass_pill(cr, px, py, pw, ph, ph * 0.5, 1.0, g_mic_on || g_task_title[0] != '\0');

        /* Left: clickable Microphone icon */
        g_btn_mic = (Rect){ px + 10.0, py + 8.0, 32.0, 32.0 };
        draw_mic_icon(cr, g_btn_mic, g_mic_on, pt_in(g_mouse_x, g_mouse_y, g_btn_mic));

        /* Center: input text or current-task placeholder */
        double text_x = px + 52.0;
        double text_max_w = pw - 52.0 - 52.0;
        cairo_save(cr);
        cairo_rectangle(cr, text_x, py, text_max_w, ph);
        cairo_clip(cr);
        if (g_input_len > 0) {
            char display[300];
            int blink = ((int)(t * 2.0) % 2) == 0;
            snprintf(display, sizeof(display), "%s%s", g_input_buf, blink ? "|" : "");
            int tw = 0, th = 0;
            measure_text(cr, display, "Noto Sans CJK JP Regular 11", &tw, &th);
            draw_text(cr, display, "Noto Sans CJK JP Regular 11",
                      text_x, py + (ph - th) * 0.5 - 0.5, 1.0, 1.0, 1.0, 0.96, NULL, NULL);
        } else {
            const char *ph_str = g_task_title[0]
                ? g_task_title
                : (g_mic_on ? _("Speak or type…") : _("Ask Skydive"));
            int tw = 0, th = 0;
            measure_text(cr, ph_str, "Noto Sans CJK JP Regular 11", &tw, &th);
            draw_text(cr, ph_str, "Noto Sans CJK JP Regular 11",
                      text_x, py + (ph - th) * 0.5 - 0.5,
                      0.84, 0.88, 0.94, g_task_title[0] ? 0.88 : 0.65, NULL, NULL);
        }
        cairo_restore(cr);

        /* Right: close button only */
        g_btn_close = (Rect){ px + pw - 40.0, py + 9.0, 30.0, 30.0 };
        draw_pill_button(cr, g_btn_close, "×", 0, pt_in(g_mouse_x, g_mouse_y, g_btn_close));
    }

    /* 5. Click ripple around Agent Cursor */
    if (g_aclick_anim > 0.01) {
        double radius = (1.0 - g_aclick_anim) * 30.0 + 6.0;
        cairo_new_path(cr);
        cairo_set_source_rgba(cr, 0.30, 0.72, 1.0, g_aclick_anim * 0.85);
        cairo_set_line_width(cr, 3.0);
        cairo_arc(cr, g_aclick_x, g_aclick_y, radius, 0, M_PI * 2.0);
        cairo_stroke(cr);
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);

    /* 6. Agent virtual pointer sprite (wayluse motion) */
    if (g_avisible) {
        double speed = hypot(g_avx, g_avy);
        double stretch = speed / 30000.0;
        if (stretch > 0.2) stretch = 0.2;
        int tip_x = 0, tip_y = 0;
        pointer_tip_offset(g_aangle, stretch, &tip_x, &tip_y);
        int gx = (int)lround(g_ax) - tip_x;
        int gy = (int)lround(g_ay) - tip_y;
        pointer_draw(g_pixels, g_width, g_height, gx, gy, 0xff3b82f6, g_aangle, stretch, 1, 1);
    }
}

static int acquire_free_buffer(void) {
    for (int i = 0; i < 3; i++) {
        int idx = (g_cur_buf + i) % 3;
        if (!g_buf_busy[idx]) {
            g_cur_buf = idx;
            g_pixels = g_pixels_all + (size_t)idx * ((size_t)g_width * (size_t)g_height);
            return 1;
        }
    }
    return 0;
}

static void commit_frame(void) {
    uint32_t buf_id = g_first_buffer + g_cur_buf;
    g_buf_busy[g_cur_buf] = 1;
    uint32_t attach[] = { buf_id, 0, 0 };
    uint32_t damage[] = { 0, 0, (uint32_t)g_width, (uint32_t)g_height };
    g_frame_cb = g_next_id++;
    g_frame_ready = 0;
    wl_req(ID_SURFACE, 1, attach, 3, -1);
    wl_req(ID_SURFACE, 9, damage, 4, -1);
    wl_req(ID_SURFACE, 3, &g_frame_cb, 1, -1);
    wl_req(ID_SURFACE, 6, NULL, 0, -1);
    g_cur_buf = (g_cur_buf + 1) % 3;
}

static void handle_stdin_line(const char *line) {
    int nx = 0, ny = 0, ms = 0;
    double degrees;
    if (sscanf(line, "angle %lf", &degrees) == 1 && fabs(degrees) <= 360) {
        g_atangle = g_aangle + wrap_angle(degrees * M_PI / 180.0 - g_aangle);
        g_avisible = 1;
    } else if (strncmp(line, "scene ", 6) == 0) {
        char *json;
        unsigned long serial = strtoul(line + 6, &json, 10);
        int ok = *json == ' ' && scene_render(json + 1, g_width, g_height);
        printf("scene %lu %s\n", serial, ok ? "ok" : "err");
        fflush(stdout);
    } else if (sscanf(line, "move %d %d", &nx, &ny) == 2) {
        move_agent_cursor(nx, ny, 0);
    } else if (sscanf(line, "click %d %d", &nx, &ny) == 2) {
        move_agent_cursor(nx, ny, 1);
    } else if (strcmp(line, "hide") == 0) {
        g_avisible = 0; g_aclick_anim = 0.0;
    } else if (strncmp(line, "mic_state ", 10) == 0) {
        g_mic_on = atoi(line + 10) != 0;
    } else if (strncmp(line, "task_hex ", 9) == 0) {
        unsigned char dec[256];
        size_t n = decode_hex(line + 9, dec, sizeof(dec) - 1);
        dec[n] = '\0';
        snprintf(g_task_title, sizeof(g_task_title), "%s", (const char *)dec);
    } else if (strcmp(line, "task_clear") == 0) {
        g_task_title[0] = '\0';
    } else if (strncmp(line, "ink_bg ", 7) == 0) {
        int next_bg = (strcmp(line + 7, "on") == 0);
        if (next_bg && !g_ink_bg) {
            ink_begin_card();
        } else if (!next_bg) {
            g_ink_card_open = 0;
        }
        g_ink_bg = next_bg;
    } else if (strncmp(line, "ink_hex ", 8) == 0) {
        char hex[1024] = {0};
        if (sscanf(line + 8, "%d %d %1023s", &nx, &ny, hex) == 3) {
            unsigned char dec[512];
            size_t n = decode_hex(hex, dec, sizeof(dec) - 1);
            dec[n] = '\0';
            ink_add_line((const char *)dec);
        }
    } else if (strcmp(line, "ink_clear") == 0) {
        ink_clear_all();
    } else if (parse_confirm_hex(line, &nx, &ny, &ms, g_confirm_action)) {
        g_confirm_x = nx;
        g_confirm_y = ny;
        g_confirm_painted = 0;
        g_confirm_total = ms > 0 ? ms / 1000.0 : 5.0;
        g_confirm_rem = g_confirm_total;
        trigger_phase(STATE_CONFIRM);
    } else if (strcmp(line, "confirm_cancel") == 0) {
        if (g_phase == STATE_CONFIRM) g_phase = STATE_LISTENING;
    } else if (strcmp(line, "quit") == 0) {
        g_running = 0;
    }
}

#include "x11.h"

static int setup_wayland(void) {
    wl_fd = wl_connect();
    if (wl_fd < 0) {
        fprintf(stderr, "skydive-ui: failed to connect to Wayland\n");
        return 1;
    }

    uint32_t reg_id = ID_REGISTRY;
    wl_req(ID_DISPLAY, 1, &reg_id, 1, -1);
    uint32_t cb_id = ID_CALLBACK;
    wl_req(ID_DISPLAY, 0, &cb_id, 1, -1);

    for (int i = 0; i < 40 && g_running && !g_registry_done; i++) {
        struct pollfd p = { .fd = wl_fd, .events = POLLIN };
        poll(&p, 1, 25);
        wl_process_events();
    }
    if (!g_running || !g_registry_done || !g_compositor || !g_shm || !g_layer_shell || !g_seat ||
        (g_live_mode && (!target_output || !target_seat))) {
        fprintf(stderr, "skydive-ui: missing Wayland globals\n");
        return 1;
    }

    wl_bind(g_compositor, "wl_compositor", 4, ID_COMPOSITOR);
    wl_bind(g_shm, "wl_shm", 1, ID_SHM);
    wl_bind(g_layer_shell, "zwlr_layer_shell_v1", 4, ID_LAYER_SHELL);
    wl_bind(g_seat, "wl_seat", 1, ID_SEAT);
    uint32_t ptr_id = ID_POINTER;
    wl_req(ID_SEAT, 0, &ptr_id, 1, -1);
    uint32_t kbd_id = ID_KEYBOARD;
    wl_req(ID_SEAT, 1, &kbd_id, 1, -1);

    uint32_t surf_id = ID_SURFACE;
    wl_req(ID_COMPOSITOR, 0, &surf_id, 1, -1);
    uint32_t regn_id = ID_REGION;
    wl_req(ID_COMPOSITOR, 1, &regn_id, 1, -1);
    wl_req(ID_SURFACE, 5, &regn_id, 1, -1);
    wl_req(ID_REGION, 0, NULL, 0, -1);

    uint32_t out = target_output ? g_next_id++ : 0;
    if (out) wl_bind(target_output, "wl_output", 1, out);
    g_layer_surface = g_next_id++;
    {
        const char *ns = "skydive-ui";
        uint32_t nlen = (uint32_t)strlen(ns) + 1;
        uint32_t npad = (nlen + 3) & ~3u;
        unsigned char req[64] = {0};
        uint32_t total = 8 + 4 + 4 + 4 + 4 + 4 + npad;
        uint32_t obj = ID_LAYER_SHELL, hdr = (total << 16) | 0;
        uint32_t sf = ID_SURFACE, layer = 3;
        memcpy(req + 0, &obj, 4);
        memcpy(req + 4, &hdr, 4);
        memcpy(req + 8, &g_layer_surface, 4);
        memcpy(req + 12, &sf, 4);
        memcpy(req + 16, &out, 4);
        memcpy(req + 20, &layer, 4);
        memcpy(req + 24, &nlen, 4);
        memcpy(req + 28, ns, nlen);
        wl_send(req, total, -1);
    }
    uint32_t size_args[] = { (uint32_t)g_width, (uint32_t)g_height };
    wl_req(g_layer_surface, 0, size_args, 2, -1);
    uint32_t anchor = 1 | 2 | 4 | 8;
    wl_req(g_layer_surface, 1, &anchor, 1, -1);
    int32_t excl = -1;
    wl_req(g_layer_surface, 2, (uint32_t *)&excl, 1, -1);
    uint32_t kbd_mode = 2; /* ON_DEMAND */
    wl_req(g_layer_surface, 4, &kbd_mode, 1, -1);
    wl_req(ID_SURFACE, 6, NULL, 0, -1);

    for (int i = 0; i < 40 && g_running && !g_configured; i++) {
        struct pollfd p = { .fd = wl_fd, .events = POLLIN };
        poll(&p, 1, 25);
        wl_process_events();
    }

    if (!g_configured || !g_running || g_width <= 0 || g_height <= 0 ||
        g_width > 16384 || g_height > 16384) return 1;
    g_buf_size = (size_t)g_width * (size_t)g_height * 4;
    size_t pool_size = g_buf_size * 3;
    if (pool_size > INT32_MAX) {
        fprintf(stderr, "skydive-ui: Wayland SHM pool exceeds the protocol size limit\n");
        return 1;
    }
    int mfd = memfd_create("skydive-ui", MFD_CLOEXEC);
    if (mfd < 0 || ftruncate(mfd, (off_t)pool_size) < 0) return 1;
    g_pixels_all = mmap(NULL, pool_size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (g_pixels_all == MAP_FAILED) return 1;
    g_pixels = g_pixels_all;

    uint32_t pool_id = g_next_id++;
    uint32_t pool_args[] = { pool_id, (uint32_t)pool_size };
    wl_req(ID_SHM, 0, pool_args, 2, mfd);
    close(mfd);
    g_first_buffer = g_next_id;
    for (int i = 0; i < 3; i++) {
        uint32_t b_args[] = {
            g_next_id++, (uint32_t)(g_buf_size * (size_t)i),
            (uint32_t)g_width, (uint32_t)g_height, (uint32_t)(g_width * 4), 0
        };
        wl_req(pool_id, 0, b_args, 6, -1);
    }

    if (g_bg_effect_mgr) {
        g_bg_effect_mgr_id = g_next_id++;
        wl_bind(g_bg_effect_mgr, "ext_background_effect_manager_v1", 1, g_bg_effect_mgr_id);
        g_bg_effect_surf_id = g_next_id++;
        uint32_t ge_args[] = { g_bg_effect_surf_id, ID_SURFACE };
        wl_req(g_bg_effect_mgr_id, 1, ge_args, 2, -1);
    }

    return 0;
}

int main(int argc, char **argv) {
    init_translations();
    external_bar = getenv("SDN_EXTERNAL_BAR") != NULL;
    int x = 0, y = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--live") == 0) g_live_mode = 1;
        else if (strcmp(argv[i], "--native") == 0 && i + 2 < argc) {
            target_output = strtoul(argv[++i], NULL, 10);
            target_seat = strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--x11") == 0 && i + 2 < argc) {
            x11_mode = 1;
            x = atoi(argv[++i]);
            y = atoi(argv[++i]);
        }
        else if (i == 1 && atoi(argv[i]) > 0) g_width = atoi(argv[i]);
        else if (i == 2 && atoi(argv[i]) > 0) g_height = atoi(argv[i]);
    }
    if (g_width > 16384 || g_height > 16384) return 1;
    if (x11_mode) {
        if (x11_start(x, y)) return 1;
    } else if (setup_wayland()) return 1;
    if (g_live_mode) fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK);
    static char linebuf[1024 * 1024 + 64];
    if (g_live_mode) { puts("ui_ready 1"); fflush(stdout); }
    size_t linelen = 0;

    struct timespec start_ts, last_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    last_ts = start_ts;
    int prev_region_key = -1;
    int demo_step = 0;

    while (g_running) {
        struct pollfd pfds[2] = {
            { .fd = wl_fd, .events = POLLIN },
            { .fd = STDIN_FILENO, .events = POLLIN },
        };
        int nfds = g_live_mode ? 2 : 1;
        if (poll(pfds, nfds, 16) > 0) {
            if (!x11_mode && (pfds[0].revents & POLLIN)) wl_process_events();
            if (pfds[0].revents & (POLLERR | POLLHUP)) break;
            if (g_live_mode && (pfds[1].revents & POLLIN)) {
                char tmp[16384];
                ssize_t r = read(STDIN_FILENO, tmp, sizeof(tmp));
                if (r == 0) break;
                if (r > 0) {
                    for (ssize_t i = 0; i < r; i++) {
                        if (tmp[i] == '\n') {
                            linebuf[linelen] = '\0';
                            handle_stdin_line(linebuf);
                            linelen = 0;
                        } else if (linelen + 1 < sizeof(linebuf)) {
                            linebuf[linelen++] = tmp[i];
                        }
                    }
                }
            }
            if (g_live_mode && (pfds[1].revents & POLLHUP)) break;
        }

        if (x11_mode) x11_events();
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double t = (now.tv_sec - start_ts.tv_sec) + (now.tv_nsec - start_ts.tv_nsec) / 1e9;
        double dt = (now.tv_sec - last_ts.tv_sec) + (now.tv_nsec - last_ts.tv_nsec) / 1e9;
        if (dt > 0.05) dt = 0.016;
        last_ts = now;

        if (g_mouse_clicked) {
            g_mouse_clicked = 0;
            if (pt_in(g_click_x, g_click_y, g_btn_close)) {
                if (g_live_mode) { printf("ui_close\n"); fflush(stdout); }
                else g_running = 0;
            } else if (pt_in(g_click_x, g_click_y, g_btn_mic)) {
                g_mic_on = !g_mic_on;
                if (g_live_mode) { printf("ui_mic %d\n", g_mic_on); fflush(stdout); }
            } else if (g_phase == STATE_CONFIRM && g_confirm_anim > 0.5 && pt_in(g_click_x, g_click_y, g_confirm_rect)) {
                g_phase = STATE_LISTENING;
                if (g_live_mode) { printf("ui_confirm_ok\n"); fflush(stdout); }
            }
        }

        g_phase_t += dt;
        if (!g_live_mode) {
            /* Standalone mock demo loop */
            if (g_phase == STATE_LISTENING && g_phase_t > 2.0) {
                demo_step = 0;
                g_strlcpy(g_task_title, _("Checking tomorrow’s weather in Tokyo…"), sizeof(g_task_title));
                ink_clear_all();
                trigger_phase(STATE_WORKING);
            } else if (g_phase == STATE_WORKING) {
                if (demo_step == 0 && g_phase_t > 0.9) {
                    move_agent_cursor(g_width * 0.58, g_height * 0.28, 1); demo_step = 1;
                } else if (demo_step == 1 && g_phase_t > 2.1) {
                    move_agent_cursor(g_width * 0.48, g_height * 0.44, 1); demo_step = 2;
                } else if (g_phase_t > 3.5) {
                    ink_begin_card();
                    ink_add_line(_("Tokyo, Dec 21 — Morning rain, then partly sunny"));
                    ink_add_line(_("High 6°C · Low 3°C · Chance of rain 40% → 0%"));
                    g_ink_card_open = 0;
                    g_task_title[0] = '\0';
                    trigger_phase(STATE_INK);
                }
            } else if (g_phase == STATE_INK && g_phase_t > 4.2) {
                ink_clear_all();
                g_confirm_x = g_width * 0.62; g_confirm_y = g_height * 0.38;
                g_confirm_total = 5.0;
                g_strlcpy(g_confirm_action, _("Post a tweet"), sizeof(g_confirm_action));
                g_strlcpy(g_task_title, _("Waiting for confirmation to post a tweet"), sizeof(g_task_title));
                trigger_phase(STATE_CONFIRM);
            } else if (g_phase == STATE_CONFIRM) {
                g_confirm_rem -= dt;
                if (g_confirm_rem <= 0.0) {
                    g_confirm_rem = 0.0;
                    g_task_title[0] = '\0';
                    trigger_phase(STATE_LISTENING);
                }
            }
        } else if (g_phase == STATE_CONFIRM && g_confirm_painted) {
            g_confirm_rem -= dt;
            if (g_confirm_rem <= 0.0) {
                g_confirm_rem = 0.0;
                g_phase = STATE_LISTENING;
                printf("ui_confirm_elapsed\n");
                fflush(stdout);
            }
        }

        double c_tgt = (g_phase == STATE_CONFIRM) ? 1.0 : 0.0;
        g_confirm_anim += (c_tgt - g_confirm_anim) * fmin(1.0, dt * 8.0);

        if (g_avisible) {
            overlay_spring(&g_ax, &g_avx, g_atx, dt);
            overlay_spring(&g_ay, &g_avy, g_aty, dt);
            overlay_spring(&g_aangle, &g_aavel, g_atangle, dt);
        }
        if (g_aclick_anim > 0.0) {
            g_aclick_anim -= dt * 2.5;
            if (g_aclick_anim < 0.0) g_aclick_anim = 0.0;
        }

        if (g_frame_ready && acquire_free_buffer()) {
            render_frame(t);
            int ink_sig = 0;
            for (int i = 0; i < g_ink_rect_count; i++) {
                ink_sig = ink_sig * 31 + (int)lround(g_ink_rects[i].h);
            }
            int key = (ink_sig & 0x3fff) | (g_ink_rect_count << 14) | ((g_confirm_anim > 0.25) << 18);
            if (key != prev_region_key) {
                update_regions();
                prev_region_key = key;
            }
            if (x11_mode) x11_draw();
            else commit_frame();
            if (g_phase == STATE_CONFIRM && g_confirm_anim > 0.25) g_confirm_painted = 1;
        }
    }

    return 0;
}
