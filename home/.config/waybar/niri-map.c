/*
 * Native Waybar CFFI module: zero-flicker, 0.02ms Cairo column-frame Niri map.
 *
 * Left zone  (rail):  vertical workspace tick rail.
 *                     Scroll up/down -> focus workspace up/down.
 *                     Click          -> toggle overview.
 * Right zone (strip): proportional column frames for the active workspace.
 *                     Scroll up/down -> focus column left/right.
 *                     Click frame    -> focus that exact window.
 *
 * Build:
 *   gcc -O2 -shared -fPIC -Wall -Wextra -o niri-map.so niri-map.c \
 *       $(pkg-config --cflags --libs gtk+-3.0 cairo jansson glib-2.0)
 */

#define _GNU_SOURCE
#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <jansson.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Waybar 0.16.0 CFFI ABI v2 */
typedef struct wbcffi_module wbcffi_module;

typedef struct {
    wbcffi_module *obj;
    const char *waybar_version;
    GtkContainer *(*get_root_widget)(wbcffi_module *);
    void (*queue_update)(wbcffi_module *);
} wbcffi_init_info;

typedef struct {
    const char *key;
    const char *value;
} wbcffi_config_entry;

const size_t wbcffi_version = 2;

/* Layout constants (exact match to column-frame mockup + 36px bar) */
#define BAR_H      36
#define RAIL_LEFT  10
#define RAIL_MAX_W 12
#define RAIL_PAD   10
#define RAIL_W     (RAIL_LEFT + RAIL_MAX_W + RAIL_PAD) /* 32 */
#define RAIL_GAP   14
#define STRIP_X    (RAIL_LEFT + RAIL_MAX_W + RAIL_GAP) /* 36 */
#define COL_GAP    3
#define COL_RADIUS 2.0
#define COL_BORDER 1.0
#define FULL_W_PX  28
#define TOP_Y      10
#define INNER_H    (BAR_H - TOP_Y * 2) /* 16 */
#define FLOAT_R    4.0
#define FLOAT_W    8
#define FLOAT_GAP  5
#define EMPTY_W    16

/* Palette (bar #131318, idle frame #62678c, focus #bdc2ff) */
#define RGB(hex) \
    (((hex) >> 16) & 0xff) / 255.0, (((hex) >> 8) & 0xff) / 255.0, ((hex) & 0xff) / 255.0

static const double C_RAIL_HOVER[3] = {RGB(0x1e1e2e)};
static const double C_EMPTY_DOT[3]  = {RGB(0x45475a)};
static const double C_LAV[3]        = {RGB(0xbdc2ff)};
static const double C_IDLE_FRAME[3] = {RGB(0x62678c)};
static const double C_SUBTEXT[3]    = {RGB(0xa6adc8)};
static const double C_MUTED_RAIL[3] = {RGB(0x313244)};
static const double C_WHITE[3]      = {1.0, 1.0, 1.0};
static const double C_URGENT[3]     = {RGB(0xf38ba8)};
static const double C_FLOAT_IDLE[3] = {RGB(0xfab387)};

typedef struct {
    int64_t id;
    int idx;
    char output[64];
    char name[64];
    bool is_active;
    bool is_focused;
    bool is_urgent;
    int64_t active_window_id; /* -1 if none */
} WsInfo;

typedef struct {
    int64_t id;
    int64_t ws_id;
    char app_id[96];
    char title[128];
    bool is_focused;
    bool is_floating;
    bool is_urgent;
    bool has_pos;
    int col;
    int row;
    double tile_w;
    double tile_h;
} WinInfo;

typedef struct {
    char name[64];
    double logical_w;
} OutInfo;

typedef struct {
    double x, y, w, h;
    int64_t win_id;
    int col_idx; /* -1 for floating */
    bool is_floating;
    bool is_focused;
    bool is_urgent;
    char tooltip[256];
} HitRect;

typedef struct {
    wbcffi_module *obj;
    GtkWidget *area;
    char target_output[64];
    char sock_path[512];

    int event_fd;
    guint event_src;
    guint reconnect_src;
    GString *line_buf;

    GArray *workspaces; /* WsInfo */
    GArray *windows;    /* WinInfo */
    GArray *outputs;    /* OutInfo */

    GArray *hits;       /* HitRect */
    int total_w;
    int strip_w;
    bool is_empty_strip;
    bool ws_urgent;
    int64_t active_ws_id;
    double active_out_w;
    char rail_tip[2048];

    bool hover_rail;
    int hover_hit; /* index in hits, or -1 */
    double scroll_accum_y;
} State;

static void find_socket(State *st) {
    const char *env = getenv("NIRI_SOCKET");
    if (env && *env && access(env, F_OK) == 0) {
        snprintf(st->sock_path, sizeof(st->sock_path), "%s", env);
        return;
    }
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char dir_path[256];
    if (rt && *rt) {
        snprintf(dir_path, sizeof(dir_path), "%s", rt);
    } else {
        snprintf(dir_path, sizeof(dir_path), "/run/user/%u", (unsigned)getuid());
    }
    GDir *dir = g_dir_open(dir_path, 0, NULL);
    if (!dir) return;
    const char *entry;
    char best[256] = "";
    while ((entry = g_dir_read_name(dir)) != NULL) {
        if (strncmp(entry, "niri.", 5) == 0 && g_str_has_suffix(entry, ".sock")) {
            if (strcmp(entry, best) > 0) {
                snprintf(best, sizeof(best), "%s", entry);
            }
        }
    }
    g_dir_close(dir);
    if (best[0]) {
        snprintf(st->sock_path, sizeof(st->sock_path), "%s/%s", dir_path, best);
    }
}

static int connect_niri(const char *path) {
    if (!path || !*path) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_all(int fd, const char *s, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, s + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)n;
    }
}

static void niri_action(State *st, const char *action_json) {
    if (!st->sock_path[0]) find_socket(st);
    int fd = connect_niri(st->sock_path);
    if (fd < 0) return;
    send_all(fd, action_json, strlen(action_json));
    send_all(fd, "\n", 1);
    close(fd);
}

static json_t *niri_query(State *st, const char *cmd_json) {
    if (!st->sock_path[0]) find_socket(st);
    int fd = connect_niri(st->sock_path);
    if (fd < 0) return NULL;
    send_all(fd, cmd_json, strlen(cmd_json));
    send_all(fd, "\n", 1);
    GString *buf = g_string_new(NULL);
    char tmp[8192];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n <= 0) break;
        char *nl = memchr(tmp, '\n', (size_t)n);
        if (nl) {
            g_string_append_len(buf, tmp, (gssize)(nl - tmp));
            break;
        }
        g_string_append_len(buf, tmp, n);
    }
    close(fd);
    json_error_t err;
    json_t *root = json_loads(buf->str, 0, &err);
    g_string_free(buf, TRUE);
    return root;
}

static void parse_outputs(State *st, json_t *outputs_obj) {
    g_array_set_size(st->outputs, 0);
    if (!json_is_object(outputs_obj)) return;
    const char *key;
    json_t *val;
    json_object_foreach(outputs_obj, key, val) {
        OutInfo oi;
        memset(&oi, 0, sizeof(oi));
        snprintf(oi.name, sizeof(oi.name), "%s", key);
        json_t *logical = json_object_get(val, "logical");
        json_t *w = logical ? json_object_get(logical, "width") : NULL;
        oi.logical_w = json_is_number(w) ? json_number_value(w) : 1920.0;
        g_array_append_val(st->outputs, oi);
    }
}

static void fetch_outputs(State *st) {
    json_t *root = niri_query(st, "\"Outputs\"");
    if (!root) return;
    json_t *ok = json_object_get(root, "Ok");
    json_t *out = ok ? json_object_get(ok, "Outputs") : NULL;
    if (out) parse_outputs(st, out);
    json_decref(root);
}

static void parse_ws_item(WsInfo *ws, json_t *obj) {
    memset(ws, 0, sizeof(*ws));
    ws->id = json_integer_value(json_object_get(obj, "id"));
    ws->idx = (int)json_integer_value(json_object_get(obj, "idx"));
    json_t *out = json_object_get(obj, "output");
    if (json_is_string(out)) snprintf(ws->output, sizeof(ws->output), "%s", json_string_value(out));
    json_t *name = json_object_get(obj, "name");
    if (json_is_string(name)) snprintf(ws->name, sizeof(ws->name), "%s", json_string_value(name));
    ws->is_active = json_is_true(json_object_get(obj, "is_active"));
    ws->is_focused = json_is_true(json_object_get(obj, "is_focused"));
    ws->is_urgent = json_is_true(json_object_get(obj, "is_urgent"));
    json_t *aw = json_object_get(obj, "active_window_id");
    ws->active_window_id = json_is_integer(aw) ? json_integer_value(aw) : -1;
}

static void parse_layout(WinInfo *w, json_t *layout) {
    if (!json_is_object(layout)) return;
    json_t *pos = json_object_get(layout, "pos_in_scrolling_layout");
    if (json_is_array(pos) && json_array_size(pos) >= 2) {
        w->has_pos = true;
        w->col = (int)json_integer_value(json_array_get(pos, 0));
        w->row = (int)json_integer_value(json_array_get(pos, 1));
    } else {
        w->has_pos = false;
        w->col = 999;
        w->row = 0;
    }
    json_t *ts = json_object_get(layout, "tile_size");
    if (json_is_array(ts) && json_array_size(ts) >= 2) {
        w->tile_w = json_number_value(json_array_get(ts, 0));
        w->tile_h = json_number_value(json_array_get(ts, 1));
    }
}

static void parse_win_item(WinInfo *w, json_t *obj) {
    memset(w, 0, sizeof(*w));
    w->id = json_integer_value(json_object_get(obj, "id"));
    json_t *ws = json_object_get(obj, "workspace_id");
    w->ws_id = json_is_integer(ws) ? json_integer_value(ws) : -1;
    json_t *app = json_object_get(obj, "app_id");
    if (json_is_string(app)) snprintf(w->app_id, sizeof(w->app_id), "%s", json_string_value(app));
    json_t *title = json_object_get(obj, "title");
    if (json_is_string(title)) snprintf(w->title, sizeof(w->title), "%s", json_string_value(title));
    w->is_focused = json_is_true(json_object_get(obj, "is_focused"));
    w->is_floating = json_is_true(json_object_get(obj, "is_floating"));
    w->is_urgent = json_is_true(json_object_get(obj, "is_urgent"));
    parse_layout(w, json_object_get(obj, "layout"));
}

static int cmp_ws(const void *a, const void *b) {
    return ((const WsInfo *)a)->idx - ((const WsInfo *)b)->idx;
}

static int cmp_win_ptr(const void *a, const void *b) {
    const WinInfo *wa = *(const WinInfo *const *)a;
    const WinInfo *wb = *(const WinInfo *const *)b;
    if (wa->col != wb->col) return wa->col - wb->col;
    return wa->row - wb->row;
}

static const char *effective_output(State *st) {
    if (st->target_output[0]) return st->target_output;
    for (guint i = 0; i < st->workspaces->len; i++) {
        WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
        if (ws->is_focused && ws->output[0]) return ws->output;
    }
    if (st->workspaces->len > 0) return g_array_index(st->workspaces, WsInfo, 0).output;
    return "";
}

static double output_width(State *st, const char *name) {
    for (guint i = 0; i < st->outputs->len; i++) {
        OutInfo *oi = &g_array_index(st->outputs, OutInfo, i);
        if (strcmp(oi->name, name) == 0 && oi->logical_w > 0) return oi->logical_w;
    }
    return 1920.0;
}

static void recompute_layout(State *st) {
    g_array_set_size(st->hits, 0);
    st->rail_tip[0] = '\0';
    st->active_ws_id = -1;
    st->ws_urgent = false;

    const char *out = effective_output(st);
    st->active_out_w = output_width(st, out);

    GArray *ws_list = g_array_new(FALSE, FALSE, sizeof(WsInfo));
    WsInfo *active_ws = NULL;
    for (guint i = 0; i < st->workspaces->len; i++) {
        WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
        if (out[0] && strcmp(ws->output, out) != 0) continue;
        g_array_append_val(ws_list, *ws);
    }
    g_array_sort(ws_list, cmp_ws);

    for (guint i = 0; i < ws_list->len; i++) {
        WsInfo *ws = &g_array_index(ws_list, WsInfo, i);
        if (ws->is_active) {
            active_ws = ws;
            break;
        }
    }
    if (!active_ws) {
        for (guint i = 0; i < ws_list->len; i++) {
            WsInfo *ws = &g_array_index(ws_list, WsInfo, i);
            if (ws->is_focused) {
                active_ws = ws;
                break;
            }
        }
    }
    if (active_ws) {
        st->active_ws_id = active_ws->id;
        st->ws_urgent = active_ws->is_urgent;
    }

    /* Build rail tooltip */
    size_t off = 0;
    for (guint i = 0; i < ws_list->len && off < sizeof(st->rail_tip) - 64; i++) {
        WsInfo *ws = &g_array_index(ws_list, WsInfo, i);
        bool is_act = (ws->id == st->active_ws_id);
        int count = 0;
        for (guint j = 0; j < st->windows->len; j++) {
            if (g_array_index(st->windows, WinInfo, j).ws_id == ws->id) count++;
        }
        if (ws->name[0]) {
            off += (size_t)snprintf(st->rail_tip + off, sizeof(st->rail_tip) - off,
                                    "%sWS %d (%s)%s", i ? "\n" : "", ws->idx, ws->name,
                                    is_act ? " *" : "");
        } else {
            off += (size_t)snprintf(st->rail_tip + off, sizeof(st->rail_tip) - off,
                                    "%sWS %d%s", i ? "\n" : "", ws->idx,
                                    is_act ? " *" : "");
        }
        if (count == 0) {
            off += (size_t)snprintf(st->rail_tip + off, sizeof(st->rail_tip) - off, ": (empty)");
        } else {
            off += (size_t)snprintf(st->rail_tip + off, sizeof(st->rail_tip) - off, ":");
            for (guint j = 0; j < st->windows->len && off < sizeof(st->rail_tip) - 64; j++) {
                WinInfo *w = &g_array_index(st->windows, WinInfo, j);
                if (w->ws_id != ws->id) continue;
                const char *lbl = w->app_id[0] ? w->app_id : (w->title[0] ? w->title : "?");
                if (w->is_floating) {
                    off += (size_t)snprintf(st->rail_tip + off, sizeof(st->rail_tip) - off,
                                            "\n  float: %s%s", lbl, w->is_focused ? " *" : "");
                } else {
                    off += (size_t)snprintf(st->rail_tip + off, sizeof(st->rail_tip) - off,
                                            "\n  %d: %s%s", w->col, lbl, w->is_focused ? " *" : "");
                }
            }
        }
    }

    /* Gather active workspace tiled & floating windows */
    GPtrArray *tiled = g_ptr_array_new();
    GPtrArray *floats = g_ptr_array_new();
    for (guint i = 0; i < st->windows->len; i++) {
        WinInfo *w = &g_array_index(st->windows, WinInfo, i);
        if (w->ws_id != st->active_ws_id) continue;
        if (w->is_floating) g_ptr_array_add(floats, w);
        else g_ptr_array_add(tiled, w);
    }
    if (tiled->len > 1) qsort(tiled->pdata, tiled->len, sizeof(void *), cmp_win_ptr);

    if (tiled->len == 0 && floats->len == 0) {
        st->is_empty_strip = true;
        st->strip_w = EMPTY_W;
    } else {
        st->is_empty_strip = false;
        double cx = STRIP_X;
        guint i = 0;
        while (i < tiled->len) {
            int col_idx = ((WinInfo *)tiled->pdata[i])->col;
            guint j = i;
            double max_w = 0.0;
            double sum_h = 0.0;
            while (j < tiled->len && ((WinInfo *)tiled->pdata[j])->col == col_idx) {
                WinInfo *w = (WinInfo *)tiled->pdata[j];
                if (w->tile_w > max_w) max_w = w->tile_w;
                sum_h += (w->tile_h > 1.0 ? w->tile_h : 1.0);
                j++;
            }
            guint n = j - i;
            int col_w = (max_w > 0.0)
                ? (int)lrint(FULL_W_PX * (max_w / st->active_out_w))
                : 16;
            if (col_w < 6) col_w = 6;
            if (col_w > 30) col_w = 30;

            int sub_gap = 2;
            while (n > 1 && (INNER_H - (int)(n - 1) * sub_gap) < (int)n * 2 && sub_gap > 1) {
                sub_gap--;
            }
            int avail_h = INNER_H - (int)(n - 1) * sub_gap;
            if (avail_h < (int)n) avail_h = (int)n;

            int heights[32];
            guint count = n > 32 ? 32 : n;
            int sum_px = 0;
            guint tallest = 0;
            for (guint k = 0; k < count; k++) {
                WinInfo *w = (WinInfo *)tiled->pdata[i + k];
                double rh = w->tile_h > 1.0 ? w->tile_h : 1.0;
                int sh = (int)lrint(avail_h * (rh / sum_h));
                if (sh < 2) sh = 2;
                heights[k] = sh;
                sum_px += sh;
                if (sh > heights[tallest]) tallest = k;
            }
            int diff = avail_h - sum_px;
            if (diff != 0 && heights[tallest] + diff >= 1) heights[tallest] += diff;

            double sy = TOP_Y;
            for (guint k = 0; k < count; k++) {
                WinInfo *w = (WinInfo *)tiled->pdata[i + k];
                HitRect hr;
                memset(&hr, 0, sizeof(hr));
                hr.x = cx;
                hr.y = sy;
                hr.w = col_w;
                hr.h = heights[k];
                hr.win_id = w->id;
                hr.col_idx = col_idx;
                hr.is_floating = false;
                hr.is_urgent = w->is_urgent;
                hr.is_focused = w->is_focused ||
                    (active_ws && w->id == active_ws->active_window_id);
                const char *app = w->app_id[0] ? w->app_id : "?";
                if (w->title[0] && strcmp(w->title, app) != 0) {
                    snprintf(hr.tooltip, sizeof(hr.tooltip), "%s — %s", app, w->title);
                } else {
                    snprintf(hr.tooltip, sizeof(hr.tooltip), "%s", app);
                }
                g_array_append_val(st->hits, hr);
                sy += heights[k] + sub_gap;
            }
            cx += col_w;
            if (j < tiled->len) cx += COL_GAP;
            i = j;
        }

        if (floats->len > 0) {
            if (tiled->len > 0) cx += 8;
            for (guint k = 0; k < floats->len; k++) {
                WinInfo *w = (WinInfo *)floats->pdata[k];
                HitRect hr;
                memset(&hr, 0, sizeof(hr));
                hr.x = cx;
                hr.y = (BAR_H - FLOAT_W) / 2.0;
                hr.w = FLOAT_W;
                hr.h = FLOAT_W;
                hr.win_id = w->id;
                hr.col_idx = -1;
                hr.is_floating = true;
                hr.is_urgent = w->is_urgent;
                hr.is_focused = w->is_focused;
                const char *app = w->app_id[0] ? w->app_id : (w->title[0] ? w->title : "?");
                snprintf(hr.tooltip, sizeof(hr.tooltip), "float: %s", app);
                g_array_append_val(st->hits, hr);
                cx += FLOAT_W + (k + 1 < floats->len ? FLOAT_GAP : 0);
            }
        }
        st->strip_w = (int)lrint(cx - STRIP_X);
    }

    int new_total_w = STRIP_X + st->strip_w;
    if (new_total_w != st->total_w) {
        st->total_w = new_total_w;
        gtk_widget_set_size_request(st->area, st->total_w, BAR_H);
    }

    g_ptr_array_free(tiled, TRUE);
    g_ptr_array_free(floats, TRUE);
    g_array_free(ws_list, TRUE);

    gtk_widget_queue_draw(st->area);
}

static void rounded_rect_path(cairo_t *cr, double x, double y,
                              double w, double h, double r) {
    if (w <= 0.0 || h <= 0.0) return;
    if (r > w / 2.0) r = w / 2.0;
    if (r > h / 2.0) r = h / 2.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2.0, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2.0, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
}

static gboolean on_draw(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)widget;
    State *st = (State *)data;
    cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);

    /* 1. Rail hover backdrop */
    if (st->hover_rail) {
        cairo_set_source_rgb(cr, C_RAIL_HOVER[0], C_RAIL_HOVER[1], C_RAIL_HOVER[2]);
        cairo_rectangle(cr, 0, 0, RAIL_W, BAR_H);
        cairo_fill(cr);
    }

    /* 2. Vertical workspace tick rail */
    const char *out = effective_output(st);
    GArray *ws_list = g_array_new(FALSE, FALSE, sizeof(WsInfo));
    for (guint i = 0; i < st->workspaces->len; i++) {
        WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
        if (out[0] && strcmp(ws->output, out) != 0) continue;
        g_array_append_val(ws_list, *ws);
    }
    g_array_sort(ws_list, cmp_ws);

    int n_ws = (int)ws_list->len;
    if (n_ws > 0) {
        int avail_h = BAR_H - 10;
        int tick_h = 4, tick_g = 2;
        while (n_ws * tick_h + (n_ws - 1) * tick_g > avail_h && tick_h > 2) {
            tick_h--;
            if (n_ws * tick_h + (n_ws - 1) * tick_g > avail_h && tick_g > 1) tick_g--;
        }
        int rail_h = n_ws * tick_h + (n_ws - 1) * tick_g;
        int ry = (BAR_H - rail_h) / 2;
        for (int i = 0; i < n_ws; i++) {
            WsInfo *ws = &g_array_index(ws_list, WsInfo, i);
            bool is_act = (ws->id == st->active_ws_id);
            bool occ = false;
            for (guint j = 0; j < st->windows->len; j++) {
                if (g_array_index(st->windows, WinInfo, j).ws_id == ws->id) {
                    occ = true;
                    break;
                }
            }
            const double *col = ws->is_urgent ? C_URGENT
                : (is_act ? C_LAV : (occ ? C_SUBTEXT : C_MUTED_RAIL));
            int tw = is_act ? 12 : (occ ? 7 : 4);
            cairo_set_source_rgb(cr, col[0], col[1], col[2]);
            cairo_rectangle(cr, RAIL_LEFT, ry, tw, tick_h);
            cairo_fill(cr);
            ry += tick_h + tick_g;
        }
    }
    g_array_free(ws_list, TRUE);

    /* 3. Active-row column frames (drawn directly on the bar background) */
    if (st->is_empty_strip) {
        int cx = STRIP_X + st->strip_w / 2;
        int cy = BAR_H / 2;
        cairo_set_source_rgb(cr, C_EMPTY_DOT[0], C_EMPTY_DOT[1], C_EMPTY_DOT[2]);
        cairo_rectangle(cr, cx - 2, cy - 2, 4, 4);
        cairo_fill(cr);
        return FALSE;
    }

    cairo_set_antialias(cr, CAIRO_ANTIALIAS_DEFAULT);
    for (guint i = 0; i < st->hits->len; i++) {
        HitRect *hr = &g_array_index(st->hits, HitRect, i);
        bool hov = ((int)i == st->hover_hit);
        if (hr->is_floating) {
            const double *col = hr->is_urgent ? C_URGENT
                : (hr->is_focused ? C_LAV : (hov ? C_WHITE : C_FLOAT_IDLE));
            double fx = hr->x + FLOAT_W / 2.0;
            double fy = BAR_H / 2.0;
            cairo_set_source_rgb(cr, col[0], col[1], col[2]);
            cairo_move_to(cr, fx, fy - FLOAT_R);
            cairo_line_to(cr, fx + FLOAT_R, fy);
            cairo_line_to(cr, fx, fy + FLOAT_R);
            cairo_line_to(cr, fx - FLOAT_R, fy);
            cairo_close_path(cr);
            cairo_fill(cr);
        } else if (hr->is_urgent || hr->is_focused) {
            const double *col = hr->is_urgent ? C_URGENT : C_LAV;
            cairo_set_source_rgb(cr, col[0], col[1], col[2]);
            rounded_rect_path(cr, hr->x, hr->y, hr->w, hr->h, COL_RADIUS);
            cairo_fill(cr);
        } else {
            const double *col = hov ? C_SUBTEXT
                : (st->ws_urgent ? C_URGENT : C_IDLE_FRAME);
            cairo_set_source_rgb(cr, col[0], col[1], col[2]);
            if (hr->w <= COL_BORDER || hr->h <= COL_BORDER) {
                cairo_rectangle(cr, hr->x, hr->y, hr->w, hr->h);
                cairo_fill(cr);
            } else {
                cairo_set_line_width(cr, COL_BORDER);
                rounded_rect_path(cr, hr->x + COL_BORDER / 2.0,
                                  hr->y + COL_BORDER / 2.0,
                                  hr->w - COL_BORDER, hr->h - COL_BORDER,
                                  COL_RADIUS - COL_BORDER / 2.0);
                cairo_stroke(cr);
            }
        }
    }
    return FALSE;
}

static int find_hit(State *st, double x, double y) {
    for (guint i = 0; i < st->hits->len; i++) {
        HitRect *hr = &g_array_index(st->hits, HitRect, i);
        /* Expand vertical click/hover zone slightly across the whole column band */
        double x0 = hr->x - 1.5;
        double x1 = hr->x + hr->w + 1.5;
        if (x >= x0 && x <= x1 && y >= 0 && y <= BAR_H) {
            /* If stacked, match exact y band when inside [TOP_Y, BAR_H-TOP_Y] */
            if (y >= hr->y - 1.0 && y <= hr->y + hr->h + 1.0) return (int)i;
        }
    }
    for (guint i = 0; i < st->hits->len; i++) {
        HitRect *hr = &g_array_index(st->hits, HitRect, i);
        if (x >= hr->x - 1.5 && x <= hr->x + hr->w + 1.5) return (int)i;
    }
    return -1;
}

static gboolean on_motion(GtkWidget *w, GdkEventMotion *ev, gpointer data) {
    (void)w;
    State *st = (State *)data;
    bool hr = (ev->x < STRIP_X);
    int hh = hr ? -1 : find_hit(st, ev->x, ev->y);
    if (hr != st->hover_rail || hh != st->hover_hit) {
        st->hover_rail = hr;
        st->hover_hit = hh;
        gtk_widget_queue_draw(st->area);
    }
    return FALSE;
}

static gboolean on_leave(GtkWidget *w, GdkEventCrossing *ev, gpointer data) {
    (void)w;
    (void)ev;
    State *st = (State *)data;
    if (st->hover_rail || st->hover_hit != -1) {
        st->hover_rail = false;
        st->hover_hit = -1;
        gtk_widget_queue_draw(st->area);
    }
    return FALSE;
}

static gboolean on_button(GtkWidget *w, GdkEventButton *ev, gpointer data) {
    (void)w;
    State *st = (State *)data;
    if (ev->button != 1) return FALSE;
    if (ev->x < STRIP_X || st->is_empty_strip) {
        niri_action(st, "{\"Action\":{\"ToggleOverview\":{}}}");
        return TRUE;
    }
    int idx = find_hit(st, ev->x, ev->y);
    if (idx >= 0) {
        HitRect *hr = &g_array_index(st->hits, HitRect, idx);
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "{\"Action\":{\"FocusWindow\":{\"id\":%lld}}}",
                 (long long)hr->win_id);
        niri_action(st, cmd);
    } else {
        niri_action(st, "{\"Action\":{\"ToggleOverview\":{}}}");
    }
    return TRUE;
}

static gboolean on_scroll(GtkWidget *w, GdkEventScroll *ev, gpointer data) {
    (void)w;
    State *st = (State *)data;
    int dir = 0;
    if (ev->direction == GDK_SCROLL_UP) dir = -1;
    else if (ev->direction == GDK_SCROLL_DOWN) dir = 1;
    else if (ev->direction == GDK_SCROLL_SMOOTH) {
        st->scroll_accum_y += ev->delta_y;
        if (st->scroll_accum_y <= -0.5) {
            dir = -1;
            st->scroll_accum_y = 0.0;
        } else if (st->scroll_accum_y >= 0.5) {
            dir = 1;
            st->scroll_accum_y = 0.0;
        }
    }
    if (dir == 0) return TRUE;

    if (ev->x < STRIP_X) {
        niri_action(st, dir < 0
            ? "{\"Action\":{\"FocusWorkspaceUp\":{}}}"
            : "{\"Action\":{\"FocusWorkspaceDown\":{}}}");
    } else {
        niri_action(st, dir < 0
            ? "{\"Action\":{\"FocusColumnLeft\":{}}}"
            : "{\"Action\":{\"FocusColumnRight\":{}}}");
    }
    return TRUE;
}

static gboolean on_tooltip(GtkWidget *w, gint x, gint y, gboolean kb, GtkTooltip *tip, gpointer data) {
    (void)w;
    (void)kb;
    State *st = (State *)data;
    if (x < STRIP_X || st->is_empty_strip) {
        if (!st->rail_tip[0]) return FALSE;
        gtk_tooltip_set_text(tip, st->rail_tip);
        return TRUE;
    }
    int idx = find_hit(st, x, y);
    if (idx >= 0) {
        HitRect *hr = &g_array_index(st->hits, HitRect, idx);
        gtk_tooltip_set_text(tip, hr->tooltip);
        return TRUE;
    }
    if (!st->rail_tip[0]) return FALSE;
    gtk_tooltip_set_text(tip, st->rail_tip);
    return TRUE;
}

static void handle_event_line(State *st, const char *line) {
    json_error_t err;
    json_t *ev = json_loads(line, 0, &err);
    if (!ev) return;

    bool changed = false;
    json_t *val;

    if ((val = json_object_get(ev, "WorkspacesChanged"))) {
        json_t *arr = json_object_get(val, "workspaces");
        if (json_is_array(arr)) {
            g_array_set_size(st->workspaces, 0);
            size_t i;
            json_t *item;
            json_array_foreach(arr, i, item) {
                WsInfo ws;
                parse_ws_item(&ws, item);
                g_array_append_val(st->workspaces, ws);
            }
            fetch_outputs(st);
            changed = true;
        }
    } else if ((val = json_object_get(ev, "WindowsChanged"))) {
        json_t *arr = json_object_get(val, "windows");
        if (json_is_array(arr)) {
            g_array_set_size(st->windows, 0);
            size_t i;
            json_t *item;
            json_array_foreach(arr, i, item) {
                WinInfo w;
                parse_win_item(&w, item);
                g_array_append_val(st->windows, w);
            }
            changed = true;
        }
    } else if ((val = json_object_get(ev, "WindowFocusChanged"))) {
        json_t *idv = json_object_get(val, "id");
        int64_t fid = json_is_integer(idv) ? json_integer_value(idv) : -1;
        for (guint i = 0; i < st->windows->len; i++) {
            WinInfo *w = &g_array_index(st->windows, WinInfo, i);
            w->is_focused = (w->id == fid);
            if (w->is_focused) {
                for (guint j = 0; j < st->workspaces->len; j++) {
                    WsInfo *ws = &g_array_index(st->workspaces, WsInfo, j);
                    if (ws->id == w->ws_id) ws->active_window_id = fid;
                }
            }
        }
        changed = true;
    } else if ((val = json_object_get(ev, "WorkspaceActivated"))) {
        int64_t wid = json_integer_value(json_object_get(val, "id"));
        bool focused = json_is_true(json_object_get(val, "focused"));
        char tout[64] = "";
        for (guint i = 0; i < st->workspaces->len; i++) {
            WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
            if (ws->id == wid) {
                snprintf(tout, sizeof(tout), "%s", ws->output);
                break;
            }
        }
        for (guint i = 0; i < st->workspaces->len; i++) {
            WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
            if (tout[0] && strcmp(ws->output, tout) == 0) ws->is_active = (ws->id == wid);
            if (focused) ws->is_focused = (ws->id == wid);
        }
        changed = true;
    } else if ((val = json_object_get(ev, "WorkspaceActiveWindowChanged"))) {
        int64_t wid = json_integer_value(json_object_get(val, "workspace_id"));
        json_t *aw = json_object_get(val, "active_window_id");
        int64_t awid = json_is_integer(aw) ? json_integer_value(aw) : -1;
        for (guint i = 0; i < st->workspaces->len; i++) {
            WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
            if (ws->id == wid) ws->active_window_id = awid;
        }
        changed = true;
    } else if ((val = json_object_get(ev, "WorkspaceUrgencyChanged"))) {
        int64_t wid = json_integer_value(json_object_get(val, "id"));
        bool urg = json_is_true(json_object_get(val, "urgent"));
        for (guint i = 0; i < st->workspaces->len; i++) {
            WsInfo *ws = &g_array_index(st->workspaces, WsInfo, i);
            if (ws->id == wid) ws->is_urgent = urg;
        }
        changed = true;
    } else if ((val = json_object_get(ev, "WindowUrgencyChanged"))) {
        int64_t wid = json_integer_value(json_object_get(val, "id"));
        bool urg = json_is_true(json_object_get(val, "urgent"));
        for (guint i = 0; i < st->windows->len; i++) {
            WinInfo *w = &g_array_index(st->windows, WinInfo, i);
            if (w->id == wid) w->is_urgent = urg;
        }
        changed = true;
    } else if ((val = json_object_get(ev, "WindowOpenedOrChanged"))) {
        json_t *wobj = json_object_get(val, "window");
        if (json_is_object(wobj)) {
            WinInfo nw;
            parse_win_item(&nw, wobj);
            bool found = false;
            for (guint i = 0; i < st->windows->len; i++) {
                WinInfo *w = &g_array_index(st->windows, WinInfo, i);
                if (w->id == nw.id) {
                    *w = nw;
                    found = true;
                    break;
                }
            }
            if (!found) g_array_append_val(st->windows, nw);
            changed = true;
        }
    } else if ((val = json_object_get(ev, "WindowClosed"))) {
        int64_t cid = json_integer_value(json_object_get(val, "id"));
        for (guint i = 0; i < st->windows->len; i++) {
            if (g_array_index(st->windows, WinInfo, i).id == cid) {
                g_array_remove_index(st->windows, i);
                changed = true;
                break;
            }
        }
    } else if ((val = json_object_get(ev, "WindowLayoutsChanged"))) {
        json_t *changes = json_object_get(val, "changes");
        if (json_is_array(changes)) {
            size_t i;
            json_t *pair;
            json_array_foreach(changes, i, pair) {
                if (!json_is_array(pair) || json_array_size(pair) < 2) continue;
                int64_t wid = json_integer_value(json_array_get(pair, 0));
                json_t *layout = json_array_get(pair, 1);
                for (guint j = 0; j < st->windows->len; j++) {
                    WinInfo *w = &g_array_index(st->windows, WinInfo, j);
                    if (w->id == wid) {
                        parse_layout(w, layout);
                        changed = true;
                        break;
                    }
                }
            }
        }
    }

    json_decref(ev);
    if (changed) recompute_layout(st);
}

static gboolean connect_event_stream(gpointer data);

static gboolean on_event_fd(gint fd, GIOCondition cond, gpointer data) {
    State *st = (State *)data;
    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        close(fd);
        st->event_fd = -1;
        st->event_src = 0;
        if (!st->reconnect_src) st->reconnect_src = g_timeout_add(500, connect_event_stream, st);
        return G_SOURCE_REMOVE;
    }
    char tmp[16384];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            g_string_append_len(st->line_buf, tmp, n);
            char *nl;
            while ((nl = memchr(st->line_buf->str, '\n', st->line_buf->len)) != NULL) {
                size_t len = (size_t)(nl - st->line_buf->str);
                char *line = g_strndup(st->line_buf->str, len);
                g_string_erase(st->line_buf, 0, (gssize)(len + 1));
                if (len > 0) handle_event_line(st, line);
                g_free(line);
            }
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            close(fd);
            st->event_fd = -1;
            st->event_src = 0;
            if (!st->reconnect_src) st->reconnect_src = g_timeout_add(500, connect_event_stream, st);
            return G_SOURCE_REMOVE;
        }
    }
    return G_SOURCE_CONTINUE;
}

static gboolean connect_event_stream(gpointer data) {
    State *st = (State *)data;
    st->reconnect_src = 0;
    find_socket(st);
    fetch_outputs(st);
    int fd = connect_niri(st->sock_path);
    if (fd < 0) {
        st->reconnect_src = g_timeout_add(500, connect_event_stream, st);
        return G_SOURCE_REMOVE;
    }
    send_all(fd, "\"EventStream\"\n", 14);
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    st->event_fd = fd;
    st->event_src = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_event_fd, st);
    return G_SOURCE_REMOVE;
}

void *wbcffi_init(const wbcffi_init_info *info, const wbcffi_config_entry *entries, size_t n) {
    State *st = g_new0(State, 1);
    st->obj = info->obj;
    st->event_fd = -1;
    st->hover_hit = -1;
    st->active_ws_id = -1;
    st->active_out_w = 1920.0;
    st->line_buf = g_string_new(NULL);
    st->workspaces = g_array_new(FALSE, FALSE, sizeof(WsInfo));
    st->windows = g_array_new(FALSE, FALSE, sizeof(WinInfo));
    st->outputs = g_array_new(FALSE, FALSE, sizeof(OutInfo));
    st->hits = g_array_new(FALSE, FALSE, sizeof(HitRect));

    for (size_t i = 0; i < n; i++) {
        if (strcmp(entries[i].key, "output") == 0 && entries[i].value) {
            /* CFFI v2 passes JSON-formatted strings (quoted) */
            json_t *v = json_loads(entries[i].value, JSON_DECODE_ANY, NULL);
            if (json_is_string(v)) {
                snprintf(st->target_output, sizeof(st->target_output), "%s", json_string_value(v));
            } else {
                snprintf(st->target_output, sizeof(st->target_output), "%s", entries[i].value);
            }
            if (v) json_decref(v);
        }
    }

    st->area = gtk_drawing_area_new();
    st->total_w = STRIP_X + EMPTY_W;
    st->strip_w = EMPTY_W;
    st->is_empty_strip = true;
    gtk_widget_set_size_request(st->area, st->total_w, BAR_H);
    gtk_widget_add_events(st->area,
        GDK_BUTTON_PRESS_MASK | GDK_POINTER_MOTION_MASK |
        GDK_LEAVE_NOTIFY_MASK | GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK);
    gtk_widget_set_has_tooltip(st->area, TRUE);

    g_signal_connect(st->area, "draw", G_CALLBACK(on_draw), st);
    g_signal_connect(st->area, "motion-notify-event", G_CALLBACK(on_motion), st);
    g_signal_connect(st->area, "leave-notify-event", G_CALLBACK(on_leave), st);
    g_signal_connect(st->area, "button-press-event", G_CALLBACK(on_button), st);
    g_signal_connect(st->area, "scroll-event", G_CALLBACK(on_scroll), st);
    g_signal_connect(st->area, "query-tooltip", G_CALLBACK(on_tooltip), st);

    GtkContainer *root = info->get_root_widget(info->obj);
    gtk_container_add(root, st->area);
    gtk_widget_show(st->area);

    connect_event_stream(st);
    return st;
}

void wbcffi_deinit(void *instance) {
    State *st = (State *)instance;
    if (st->event_src) g_source_remove(st->event_src);
    if (st->reconnect_src) g_source_remove(st->reconnect_src);
    if (st->event_fd >= 0) close(st->event_fd);
    g_string_free(st->line_buf, TRUE);
    g_array_free(st->workspaces, TRUE);
    g_array_free(st->windows, TRUE);
    g_array_free(st->outputs, TRUE);
    g_array_free(st->hits, TRUE);
    g_free(st);
}
